/*
 * rt.cpp: the renderer behind include/rt.h: the graphics state, the rt*
 * entry points and the pixel loop.
 *
 * The implementation follows the Suggested Workflow: camera and pixel
 * loop, geometry, lights and shadows, Whitted reflection and refraction,
 * shader binding, BVH acceleration and threaded rendering. The comments
 * on the rt* entry points describe the scene data they record.
 *
 * What is given complete, and not here: the transforms (transform.cpp,
 * the CTM behind rtTranslate and friends, which you read with ctm()),
 * writeImage and readImage (image.cpp), perlinNoise (noise.cpp), the
 * command line and the scene tables (cmdline.cpp, options.h: the options
 * land in `options`, which you read at rtWorldEnd), the timer and the time
 * budget (timer.h), the trace log and the AOV encoders (debug.h), the
 * texture table and its lookup (texture.cpp, behind rtMakeTexture and
 * rtTexture below) and the four shaders (shaders.cpp; you wrote their like
 * in HW1). Everything the scene files include is in include/ and must
 * not change: rt.h and shaders.h are the interface; scenes.h, obj.h,
 * sceneutil.h and vec.h are helpers for the scene files (vec.h is yours
 * to use too, or any vector library you like).
 *
 * The calls marked [HW3] exist now so that no header changes later:
 * store what they say; nothing reads it until HW3.
 */
#include "rt.h"
#include "final.h"

#include "debug.h"
#include "bsdf.h"
#include "image.h"
#include "options.h"
#include "sampler.h"
#include "tangents.h"
#include "texture.h"
#include "timer.h"
#include "transform.h"
#include "warp.h"
#include "ggx_albedo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

/* Everything inside this unnamed namespace is private to this file; only
 * the rt* functions below are visible to the scenes. */
namespace {

/* A bound shader: the function and its own copy of the parameter block,
 * made at bind time (HW2 handout: shaders). The copy is shallow: what the
 * block points to stays the scene's. */
template <typename Fn> struct Binding {
    Fn fn = nullptr;
    std::vector<unsigned char> params;

    void bind(Fn f, const void *p, size_t nbytes)
    {
        fn = f;
        params.assign((const unsigned char *)p, (const unsigned char *)p + (f && p ? nbytes : 0));
    }
};

struct Bounds {
    Vec3 lo, hi;
    Bounds() : lo(std::numeric_limits<float>::infinity()), hi(-std::numeric_limits<float>::infinity()) {}
    void add(const Vec3 &p) { lo = vmin(lo, p); hi = vmax(hi, p); }
    void add(const Bounds &b) { add(b.lo); add(b.hi); }
    Vec3 centroid() const { return (lo + hi) * 0.5f; }
    Vec3 extent() const { return hi - lo; }
    float area() const
    {
        Vec3 e = extent();
        return 2.0f * std::max(0.0f, e.x * e.y + e.y * e.z + e.z * e.x);
    }
};

Bounds transformedBounds(const Bounds &b, const Mat4 &m)
{
    Bounds result;
    for (int corner = 0; corner < 8; ++corner)
        result.add(m.point(Vec3(corner & 1 ? b.hi.x : b.lo.x,
                                corner & 2 ? b.hi.y : b.lo.y,
                                corner & 4 ? b.hi.z : b.lo.z)));
    return result;
}

struct DrawCall {
    Mat4 objectToWorld = Mat4::identity();
    Mat4 worldToObject = Mat4::identity();
    Mat4 normalToWorld = Mat4::identity();
    std::vector<MotionKey> motionKeys;
    RtMaterial material{};
    Binding<RtShaderFn> surface;
    Binding<RtCutoutFn> cutout;
    int normalMap = -1;
    float normalStrength = 1.0f;
    bool sphere = false;
    bool roundedEmitter = false;
    Vec3 lightCenter;
    Vec3 lightNormal;
    float lightArea = 0;
};

struct Sphere {
    float radius = 1;
    int draw = -1;
    Bounds bounds;
};

struct Mesh {
    int draw = -1;
    int firstTriangle = 0, triangleCount = 0;
    bool instanced = false;
    std::vector<Vec3> p, n, color;
    std::vector<std::array<float, 2>> st;
    bool hasNormals = false, hasST = false, hasColors = false;
};

struct Triangle {
    int mesh = -1;
    int i0 = 0, i1 = 0, i2 = 0;
    Vec3 p0, e1, e2, normal, tangentU, tangentV;
    Bounds bounds;
};

struct PrimitiveRef {
    int kind = 0; /* 0 sphere, 1 triangle */
    int index = -1;
    Bounds bounds;
};

struct BvhNode {
    Bounds bounds;
    int left = -1, right = -1;
    int first = 0, count = 0;
};

/* Final project, extension sheet 21: a node of the 4-wide BVH, collapsed
 * from the binary one (collapseBvh4). Its children's boxes are stored as
 * four minima and four maxima per axis, so one ray tests all four at once
 * with SIMD (box4Hit). Slot i < n is an inner node (child[i] >= 0) or a
 * leaf, the primitives order[first[i] .. first[i] + count[i]) of the
 * binary tree's leaf. */
struct Bvh4Node {
    alignas(16) float lo[3][4];
    alignas(16) float hi[3][4];
    int child[4];
    int first[4];
    int count[4];
    int n = 0;
};

struct Instance {
    int mesh = -1, draw = -1;
    Mat4 toBase = Mat4::identity();
    Mat4 toWorld = Mat4::identity();
    Mat4 normalToWorld = Mat4::identity();
    Bounds bounds;
};

struct MeshBlas {
    std::vector<PrimitiveRef> refs;
    std::vector<int> order;
    std::vector<BvhNode> nodes;
    std::vector<Bvh4Node> wide; /* the 4-wide BVH, for --bvh-width 4 */
};

struct SourceMesh {
    int nverts, ntris, mesh;
    const void *normals, *uvs, *colors;
    Vec3 first, middle, last;
    int firstIndex, middleIndex, lastIndex;
};

struct Light {
    enum Type { Point, Directional, Spot } type = Point;
    Vec3 position, direction, intensity;
    int draw = -1;
    float cosOuter = -1, cosInner = -1, maxDistance = 0;
    bool areaStandin = false;
    bool emitter = false, sphereEmitter = false;
    Vec3 emission, center;
    float area = 0, radius = 0, extent = 0;
    int mesh = -1, instance = -1;
    std::vector<int> triangles;
    std::vector<float> areaCdf;
};

struct CameraKey {
    float time = 0;
    Vec3 eye, lookat, up;
    float fovy = 45;
};

struct Ray {
    Vec3 origin, direction;
    float time;
    Ray() : origin(), direction(0, 0, -1), time(0.0f) {}
    Ray(const Vec3 &o, const Vec3 &d, float t = 0.0f) : origin(o), direction(d), time(t) {}
};

struct Hit {
    float t = std::numeric_limits<float>::infinity();
    Vec3 p, po, ng, n, dpdu, dpdv, color = Vec3(1.0f);
    float u = 0, v = 0;
    int draw = -1, primitive = -1;
    bool frontFace = true;
};

/* The graphics state. rtBegin resets it to the defaults listed at
 * rtBegin. Options and attributes persist across rtWorldBegin/End pairs;
 * the world's contents (lights, primitives) are cleared at rtWorldBegin, so a
 * scene that renders several images builds each world afresh. The
 * finished renderer keeps more here: the lights, the primitives, the
 * textures, the BVH. */
struct State {
    int xres = 640, yres = 480;
    int spp = 1;
    int maxDepth = 8;
    float ambient[3] = {0, 0, 0};
    float background[3] = {0, 0, 0};
    int environment = -1; /* rtEnvironment's map, a texture handle (-1: none, the background shows) */
    float environmentScale = 1, environmentRotateY = 0;
    float eye[3] = {0, 0, 0}, lookat[3] = {0, 0, -1}, up[3] = {0, 1, 0};
    float fovy = 45;
    std::vector<CameraKey> cameraKeys;
    bool tintedShadows = false;
    std::string display = "out"; /* rtDisplay's name, without extension */
    std::string tonemap = "none"; /* rtTonemap: the PNG's tone map and exposure (stops) */
    float exposure = 0;
    float colorTint[3] = {1, 1, 1};
    float vignette = 0;

    /* The [HW3] calls, stored now and read by cook (HW3): whitted
     * renders through a pinhole, one ray per pixel center, with plain
     * ambient. */
    float lensRadius = 0, focusDistance = 1;
    std::string sampler = "independent";
    float aoDistance = 0;
    /* rtEnvironmentPortal's quad, world space: sampling the environment through
     * it is HW3 extra credit, and nothing reads it until then. */
    bool hasPortal = false;
    float portal[4][3];
    /* finalFog (final.h, extension sheet 11): a homogeneous medium that
     * fills the scene; sigmaT = sigmaA + sigmaS = 0 is no fog. */
    float fogSigmaA = 0, fogSigmaS = 0, fogG = 0;

    RtMaterial material;
    Binding<RtShaderFn> surface;
    Binding<RtCutoutFn> cutout;
    int normalMap = -1;
    float normalStrength = 1.0f;

    std::vector<DrawCall> draws;
    std::vector<Sphere> spheres;
    std::vector<Mesh> meshes;
    std::vector<Triangle> triangles;
    std::vector<Light> lights;
    std::vector<PrimitiveRef> primitives;
    std::vector<int> primitiveOrder;
    std::vector<BvhNode> bvh;
    std::vector<Bvh4Node> bvh4; /* the 4-wide BVH over primitives, for --bvh-width 4 */
    std::vector<Instance> instances;
    std::vector<MeshBlas> meshBvhs;
    std::unordered_map<const void *, std::vector<SourceMesh>> meshSources;
    int envWidth = 0, envHeight = 0;
    double envWeightSum = 0;
    std::vector<double> envRowCdf, envColumnCdf, envTexelMass;
};

State state;

namespace {

struct Quaternion { float w, x, y, z; };

Quaternion normalized(Quaternion q)
{
    const float n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (n <= 1.0e-20f) return {1, 0, 0, 0};
    return {q.w / n, q.x / n, q.y / n, q.z / n};
}

Quaternion rotationQuaternion(const Mat4 &m, const float scale[3])
{
    /* Mat4 uses row vectors; quaternion conversion uses the corresponding
     * column-vector rotation, which is the transpose of its 3 x 3 block. */
    float c[3][3];
    for (int r = 0; r < 3; ++r)
        for (int col = 0; col < 3; ++col)
            c[r][col] = m.m[col][r] / scale[col];
    Quaternion q{};
    const float trace = c[0][0] + c[1][1] + c[2][2];
    if (trace > 0) {
        const float s = 2.0f * std::sqrt(std::max(0.0f, trace + 1.0f));
        q = {0.25f * s, (c[2][1] - c[1][2]) / s,
             (c[0][2] - c[2][0]) / s, (c[1][0] - c[0][1]) / s};
    } else if (c[0][0] > c[1][1] && c[0][0] > c[2][2]) {
        const float s = 2.0f * std::sqrt(std::max(0.0f, 1.0f + c[0][0] - c[1][1] - c[2][2]));
        q = {(c[2][1] - c[1][2]) / s, 0.25f * s,
             (c[0][1] + c[1][0]) / s, (c[0][2] + c[2][0]) / s};
    } else if (c[1][1] > c[2][2]) {
        const float s = 2.0f * std::sqrt(std::max(0.0f, 1.0f + c[1][1] - c[0][0] - c[2][2]));
        q = {(c[0][2] - c[2][0]) / s, (c[0][1] + c[1][0]) / s,
             0.25f * s, (c[1][2] + c[2][1]) / s};
    } else {
        const float s = 2.0f * std::sqrt(std::max(0.0f, 1.0f + c[2][2] - c[0][0] - c[1][1]));
        q = {(c[1][0] - c[0][1]) / s, (c[0][2] + c[2][0]) / s,
             (c[1][2] + c[2][1]) / s, 0.25f * s};
    }
    return normalized(q);
}

Quaternion slerp(Quaternion a, Quaternion b, float t)
{
    float cosine = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    if (cosine < 0) {
        b = {-b.w, -b.x, -b.y, -b.z};
        cosine = -cosine;
    }
    if (cosine > 0.9995f)
        return normalized({a.w + t * (b.w - a.w), a.x + t * (b.x - a.x),
                           a.y + t * (b.y - a.y), a.z + t * (b.z - a.z)});
    const float angle = std::acos(std::max(-1.0f, std::min(1.0f, cosine)));
    const float sine = std::sin(angle);
    const float wa = std::sin((1.0f - t) * angle) / sine;
    const float wb = std::sin(t * angle) / sine;
    return normalized({wa * a.w + wb * b.w, wa * a.x + wb * b.x,
                       wa * a.y + wb * b.y, wa * a.z + wb * b.z});
}

Mat4 interpolateTransform(const Mat4 &a, const Mat4 &b, float t)
{
    if (t <= 0) return a;
    if (t >= 1) return b;
    float sa[3], sb[3];
    for (int i = 0; i < 3; ++i) {
        sa[i] = std::sqrt(a.m[i][0] * a.m[i][0] + a.m[i][1] * a.m[i][1] + a.m[i][2] * a.m[i][2]);
        sb[i] = std::sqrt(b.m[i][0] * b.m[i][0] + b.m[i][1] * b.m[i][1] + b.m[i][2] * b.m[i][2]);
    }
    if (a.determinant3() < 0) sa[0] = -sa[0];
    if (b.determinant3() < 0) sb[0] = -sb[0];
    for (float &s : sa) if (std::fabs(s) < 1.0e-12f) s = 1.0f;
    for (float &s : sb) if (std::fabs(s) < 1.0e-12f) s = 1.0f;
    const Quaternion q = slerp(rotationQuaternion(a, sa), rotationQuaternion(b, sb), t);
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    const float col[3][3] = {
        {1 - 2 * (yy + zz), 2 * (xy - wz), 2 * (xz + wy)},
        {2 * (xy + wz), 1 - 2 * (xx + zz), 2 * (yz - wx)},
        {2 * (xz - wy), 2 * (yz + wx), 1 - 2 * (xx + yy)}};
    Mat4 out = Mat4::identity();
    for (int r = 0; r < 3; ++r) {
        const float scale = sa[r] + t * (sb[r] - sa[r]);
        for (int c = 0; c < 3; ++c) out.m[r][c] = col[c][r] * scale;
    }
    for (int c = 0; c < 3; ++c) out.m[3][c] = a.m[3][c] + t * (b.m[3][c] - a.m[3][c]);
    return out;
}

template <typename Key, typename MatrixOf>
Mat4 keyedTransformAt(const std::vector<Key> &keys, float time, MatrixOf matrixOf)
{
    if (keys.empty()) return Mat4::identity();
    const Key *first = &keys[0], *last = &keys[0];
    for (const Key &key : keys) {
        if (key.time < first->time) first = &key;
        if (key.time > last->time) last = &key;
    }
    if (keys.size() == 1 || time <= first->time) return matrixOf(*first);
    if (time >= last->time) return matrixOf(*last);
    const Key *lo = first, *hi = last;
    for (const Key &key : keys) {
        if (key.time <= time && key.time > lo->time) lo = &key;
        if (key.time > time && key.time < hi->time) hi = &key;
    }
    const float span = hi->time - lo->time;
    return interpolateTransform(matrixOf(*lo), matrixOf(*hi), span > 0 ? (time - lo->time) / span : 0.0f);
}

Mat4 drawTransformAt(const DrawCall &draw, float time)
{
    if (draw.motionKeys.empty()) return draw.objectToWorld;
    return keyedTransformAt(draw.motionKeys, time, [](const MotionKey &key) { return key.m; });
}

Mat4 drawMotionDeltaAt(const DrawCall &draw, float time)
{
    return draw.objectToWorld.inverse() * drawTransformAt(draw, time);
}

CameraKey cameraAt(float time)
{
    if (state.cameraKeys.empty())
        return {time, Vec3(state.eye), Vec3(state.lookat), Vec3(state.up), state.fovy};
    const std::vector<CameraKey> &keys = state.cameraKeys;
    const CameraKey *first = &keys[0], *last = &keys[0];
    for (const CameraKey &key : keys) {
        if (key.time < first->time) first = &key;
        if (key.time > last->time) last = &key;
    }
    if (keys.size() == 1 || time <= first->time) return *first;
    if (time >= last->time) return *last;
    const CameraKey *lo = first, *hi = last;
    for (const CameraKey &key : keys) {
        if (key.time <= time && key.time > lo->time) lo = &key;
        if (key.time > time && key.time < hi->time) hi = &key;
    }
    const float span = hi->time - lo->time;
    const float t = span > 0 ? (time - lo->time) / span : 0.0f;
    const Vec3 up = normalize(lo->up * (1.0f - t) + hi->up * t);
    return {time, lo->eye * (1.0f - t) + hi->eye * t,
            lo->lookat * (1.0f - t) + hi->lookat * t,
            lengthSquared(up) > 0.5f ? up : lo->up, lo->fovy + t * (hi->fovy - lo->fovy)};
}

bool sceneHasMotion()
{
    if (state.cameraKeys.size() > 1) return true;
    for (const DrawCall &draw : state.draws)
        if (draw.motionKeys.size() > 1) return true;
    return false;
}

} // namespace

/* The world's contents gone (rtWorldBegin, and rtWorldEnd when it is done). */
void clearWorld()
{
    state.draws.clear();
    state.spheres.clear();
    state.meshes.clear();
    state.triangles.clear();
    state.lights.clear();
    state.primitives.clear();
    state.primitiveOrder.clear();
    state.bvh.clear();
    state.bvh4.clear();
    state.instances.clear();
    state.meshBvhs.clear();
    state.meshSources.clear();
    state.envWidth = state.envHeight = 0;
    state.envWeightSum = 0;
    state.envRowCdf.clear();
    state.envColumnCdf.clear();
    state.envTexelMass.clear();
}

RtMaterial defaultMaterial()
{
    RtMaterial m;
    m.albedo[0] = m.albedo[1] = m.albedo[2] = 0.8f;
    m.specular[0] = m.specular[1] = m.specular[2] = 0;
    m.roughness = 0.5f;
    m.metallic = 0;
    m.transmission = 0;
    m.ior = 1.5f;
    m.emission[0] = m.emission[1] = m.emission[2] = 0;
    return m;
}

/* The worker count: --threads, or every core. */
int threadCount()
{
    if (options.threads > 0)
        return options.threads;
    return std::max(1u, std::thread::hardware_concurrency());
}

RtShadeContext shadeContext(const Ray &ray, const Hit &h, int depth)
{
    RtShadeContext c{};
    h.p.store(c.P);
    h.po.store(c.Po);
    h.ng.store(c.Ng);
    h.n.store(c.N);
    h.dpdu.store(c.dPdu);
    h.dpdv.store(c.dPdv);
    c.u = h.u;
    c.v = h.v;
    normalize(ray.direction).store(c.I);
    c.time = ray.time;
    c.depth = depth;
    c.params = nullptr;
    c.m = state.draws[(size_t)h.draw].material;
    if (h.primitive >= 0 && (size_t)h.primitive < state.triangles.size()) {
        const Mesh &mesh = state.meshes[(size_t)state.triangles[(size_t)h.primitive].mesh];
        if (mesh.hasColors) {
            c.m.albedo[0] = h.color.x;
            c.m.albedo[1] = h.color.y;
            c.m.albedo[2] = h.color.z;
        }
    }
    return c;
}

void applyNormalMap(RtShadeContext &c, const DrawCall &draw)
{
    if (draw.normalMap < 0 || draw.normalStrength <= 0)
        return;
    const Vec3 n = normalize(Vec3(c.N));
    const Vec3 du(c.dPdu), dv(c.dPdv);
    const Vec3 t = normalize(du - n * dot(du, n));
    if (lengthSquared(t) < 1.0e-12f || lengthSquared(dv) < 1.0e-12f)
        return;
    Vec3 b = normalize(cross(n, t));
    if (dot(b, dv) < 0)
        b = -b; /* preserve the UV chart's handedness */
    float rgba[4];
    textureLookup(draw.normalMap, c.u, c.v, rgba);
    const Vec3 mapped(2 * rgba[0] - 1, 2 * rgba[1] - 1, 2 * rgba[2] - 1);
    if (lengthSquared(mapped) < 1.0e-12f)
        return;
    const Vec3 local = normalize(Vec3(mapped.x * draw.normalStrength,
                                      mapped.y * draw.normalStrength, mapped.z));
    const Vec3 perturbed = normalize(t * local.x + b * local.y + n * local.z);
    if (dot(perturbed, Vec3(c.Ng)) > 0)
        perturbed.store(c.N);
}

/* A traversal stack that lives on the call stack, and spills to the heap
 * only past N entries: a std::vector per ray costs a malloc per ray, which
 * the threads then wait on. Last in, first out, as the vector was. */
template <typename T, int N>
struct SmallStack {
    T fixed[N];
    int n = 0;
    std::vector<T> more;
    bool empty() const { return n == 0 && more.empty(); }
    void push_back(const T &e)
    {
        if (more.empty() && n < N)
            fixed[n++] = e;
        else
            more.push_back(e);
    }
    const T &back() const { return more.empty() ? fixed[n - 1] : more.back(); }
    void pop_back()
    {
        if (more.empty())
            --n;
        else
            more.pop_back();
    }
};

bool boxHit(const Bounds &b, const Ray &ray, float tMin, float tMax, float *nearOut = nullptr)
{
    float nearT = tMin;
    float farT = tMax;
    for (int axis = 0; axis < 3; ++axis) {
        const float d = ray.direction[axis];
        const float o = ray.origin[axis];
        if (std::fabs(d) < 1.0e-30f) {
            if (o < b.lo[axis] || o > b.hi[axis])
                return false;
            continue;
        }
        const float inv = 1.0f / d;
        float a = (b.lo[axis] - o) * inv;
        float z = (b.hi[axis] - o) * inv;
        if (a > z)
            std::swap(a, z);
        nearT = std::max(nearT, a);
        farT = std::min(farT, z);
        if (farT < nearT)
            return false;
    }
    if (nearOut)
        *nearOut = nearT;
    return farT >= nearT;
}

/* A ray as the 4-wide traversal needs it: the origin and the inverse of
 * the direction, computed once per ray rather than once per box. A
 * direction component under 1e-30 is taken as 1e-30 of its sign, so that
 * its slab, as in boxHit, admits the ray when the origin lies inside the
 * slab and turns it away otherwise, with no 0 * inf to make a NaN. */
struct WideRay {
    float o[3], inv[3];
};

inline WideRay makeWideRay(const Ray &ray)
{
    WideRay w;
    for (int a = 0; a < 3; ++a) {
        float d = ray.direction[a];
        if (std::fabs(d) < 1.0e-30f)
            d = std::copysign(1.0e-30f, d);
        w.o[a] = ray.origin[a];
        w.inv[a] = 1.0f / d;
    }
    return w;
}

/* The slab test of a ray against a node's four boxes at once: lane i of
 * the result is set when the ray meets box i within [tMin, tMax], and
 * nearOut[i] is where it enters. NEON on Arm, SSE on x86, and otherwise a
 * loop of four that the compiler vectorizes. The arithmetic is boxHit's,
 * lane by lane, so the two BVHs accept the same boxes. */
inline int box4Hit(const Bvh4Node &node, const WideRay &r, float tMin, float tMax, float nearOut[4])
{
#if defined(__ARM_NEON)
    float32x4_t tn = vdupq_n_f32(tMin), tf = vdupq_n_f32(tMax);
    for (int a = 0; a < 3; ++a) {
        const float32x4_t o = vdupq_n_f32(r.o[a]), inv = vdupq_n_f32(r.inv[a]);
        const float32x4_t t0 = vmulq_f32(vsubq_f32(vld1q_f32(node.lo[a]), o), inv);
        const float32x4_t t1 = vmulq_f32(vsubq_f32(vld1q_f32(node.hi[a]), o), inv);
        tn = vmaxq_f32(tn, vminq_f32(t0, t1));
        tf = vminq_f32(tf, vmaxq_f32(t0, t1));
    }
    vst1q_f32(nearOut, tn);
    const uint32x4_t hit = vcleq_f32(tn, tf);
    const uint32x4_t bits = {1, 2, 4, 8};
    return (int)vaddvq_u32(vandq_u32(hit, bits));
#elif defined(__SSE__) || defined(_M_X64)
    __m128 tn = _mm_set1_ps(tMin), tf = _mm_set1_ps(tMax);
    for (int a = 0; a < 3; ++a) {
        const __m128 o = _mm_set1_ps(r.o[a]), inv = _mm_set1_ps(r.inv[a]);
        const __m128 t0 = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(node.lo[a]), o), inv);
        const __m128 t1 = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(node.hi[a]), o), inv);
        tn = _mm_max_ps(tn, _mm_min_ps(t0, t1));
        tf = _mm_min_ps(tf, _mm_max_ps(t0, t1));
    }
    _mm_storeu_ps(nearOut, tn);
    return _mm_movemask_ps(_mm_cmple_ps(tn, tf));
#else
    float tn[4], tf[4];
    for (int i = 0; i < 4; ++i) {
        tn[i] = tMin;
        tf[i] = tMax;
    }
    for (int a = 0; a < 3; ++a)
        for (int i = 0; i < 4; ++i) {
            const float t0 = (node.lo[a][i] - r.o[a]) * r.inv[a];
            const float t1 = (node.hi[a][i] - r.o[a]) * r.inv[a];
            tn[i] = std::max(tn[i], std::min(t0, t1));
            tf[i] = std::min(tf[i], std::max(t0, t1));
        }
    int mask = 0;
    for (int i = 0; i < 4; ++i) {
        nearOut[i] = tn[i];
        mask |= (tn[i] <= tf[i]) << i;
    }
    return mask;
#endif
}

/* The traversal of a 4-wide BVH: pop a node, test its four boxes at once,
 * and push the children the ray meets, farthest first, so the nearest is
 * visited next. A leaf is pushed as its range of primitives and tested
 * when it is popped, so that, as in the binary traversal, a leaf behind a
 * hit already found is skipped. leaf(first, count) tests the primitives
 * and returns true to stop (an any-hit query that found one). bestT is
 * the nearest hit so far, read again at every pop. */
template <typename LeafFn>
void traverseWide(const std::vector<Bvh4Node> &nodes, const Ray &ray, float tMin, float tMax, const float &bestT,
                  int *nodeCount, LeafFn &&leaf)
{
    const WideRay wr = makeWideRay(ray);
    struct Entry { int node, first, count; float nearT; };
    SmallStack<Entry, 64> stack;
    stack.push_back({0, 0, 0, tMin});
    while (!stack.empty()) {
        const Entry e = stack.back();
        stack.pop_back();
        const float limit = std::min(tMax, bestT);
        if (e.nearT > limit)
            continue;
        if (e.node < 0) {
            if (leaf(e.first, e.count))
                return;
            continue;
        }
        const Bvh4Node &node = nodes[(size_t)e.node];
        if (nodeCount)
            ++*nodeCount;
        float nearT[4];
        const int mask = box4Hit(node, wr, tMin, limit, nearT);
        Entry hits[4];
        int k = 0;
        for (int i = 0; i < node.n; ++i) {
            if (!((mask >> i) & 1))
                continue;
            const Entry h{node.child[i], node.first[i], node.count[i], nearT[i]};
            int j = k++;
            while (j > 0 && hits[j - 1].nearT < h.nearT) { /* farthest first */
                hits[j] = hits[j - 1];
                --j;
            }
            hits[j] = h;
        }
        for (int i = 0; i < k; ++i)
            stack.push_back(hits[i]);
    }
}

bool candidateSolid(const Ray &ray, Hit &h, int depth)
{
    const DrawCall &d = state.draws[(size_t)h.draw];
    if (!d.cutout.fn)
        return true;
    RtShadeContext c = shadeContext(ray, h, depth);
    c.params = d.cutout.params.empty() ? nullptr : d.cutout.params.data();
    return d.cutout.fn(&c) != 0;
}

bool intersectSphere(int sphereIndex, const Ray &ray, float tMin, float tMax, int depth, Hit &best)
{
    const Sphere &s = state.spheres[(size_t)sphereIndex];
    const DrawCall &d = state.draws[(size_t)s.draw];
    const Mat4 objectToWorld = drawTransformAt(d, ray.time);
    const Mat4 worldToObject = objectToWorld.inverse();
    const Mat4 normalToWorld = worldToObject.transposed();
    const Ray obj{worldToObject.point(ray.origin), worldToObject.vector(ray.direction), ray.time};
    const float a = dot(obj.direction, obj.direction);
    const float b = 2.0f * dot(obj.origin, obj.direction);
    const float c = dot(obj.origin, obj.origin) - s.radius * s.radius;
    const float disc = b * b - 4 * a * c;
    if (disc < 0 || a <= 0)
        return false;
    const float root = std::sqrt(std::max(0.0f, disc));
    float roots[2] = {(-b - root) / (2 * a), (-b + root) / (2 * a)};
    bool found = false;
    for (float t : roots) {
        if (t < tMin || t > tMax || t >= best.t)
            continue;
        const Vec3 po = obj.origin + obj.direction * t;
        const Vec3 outward = normalize(normalToWorld.vector(po / s.radius));
        Hit h;
        h.t = t;
        h.p = ray.origin + ray.direction * t;
        h.po = po;
        h.frontFace = dot(ray.direction, outward) < 0;
        h.ng = h.frontFace ? outward : -outward;
        h.n = h.ng;
        h.draw = s.draw;
        h.primitive = -1;
        const float y = std::max(-1.0f, std::min(1.0f, po.y / s.radius));
        h.u = std::atan2(po.x, po.z) / (2.0f * 3.14159265358979323846f);
        if (h.u < 0)
            h.u += 1.0f;
        h.v = std::acos(y) / 3.14159265358979323846f;
        const float phi = h.u * 2.0f * 3.14159265358979323846f;
        const float theta = std::acos(y);
        Vec3 du(std::cos(phi) * std::sin(theta), 0, -std::sin(phi) * std::sin(theta));
        Vec3 dv(std::sin(phi) * std::cos(theta), -std::sin(theta), std::cos(phi) * std::cos(theta));
        h.dpdu = objectToWorld.vector(du * (2.0f * 3.14159265358979323846f * s.radius));
        h.dpdv = objectToWorld.vector(dv * (3.14159265358979323846f * s.radius));
        if (!candidateSolid(ray, h, depth))
            continue; /* a hole at the near root must expose the far root */
        best = h;
        found = true;
        break;
    }
    return found;
}

bool intersectTriangle(int triIndex, const Ray &ray, float tMin, float tMax, int depth, Hit &best,
                       const Instance *instance = nullptr, const Ray *world = nullptr)
{
    const Triangle &t = state.triangles[(size_t)triIndex];
    const Mesh &mesh = state.meshes[(size_t)t.mesh];
    const DrawCall &d = state.draws[(size_t)(instance ? instance->draw : mesh.draw)];
    const Ray &worldRay = world ? *world : ray;
    const Mat4 motionDelta = drawMotionDeltaAt(d, worldRay.time);
    const Mat4 motionNormal = motionDelta.inverse().transposed();
    const Vec3 pvec = cross(ray.direction, t.e2);
    const float det = dot(t.e1, pvec);
    if (std::fabs(det) < 1.0e-10f)
        return false;
    const float invDet = 1.0f / det;
    const Vec3 tvec = ray.origin - t.p0;
    const float b1 = dot(tvec, pvec) * invDet;
    if (b1 < 0 || b1 > 1)
        return false;
    const Vec3 qvec = cross(tvec, t.e1);
    const float b2 = dot(ray.direction, qvec) * invDet;
    if (b2 < 0 || b1 + b2 > 1)
        return false;
    const float distance = dot(t.e2, qvec) * invDet;
    if (distance < tMin || distance > tMax || distance >= best.t)
        return false;

    Hit h;
    h.t = distance;
    h.p = worldRay.origin + worldRay.direction * distance;
    h.po = drawTransformAt(d, worldRay.time).inverse().point(h.p);
    Vec3 baseOutward = instance ? normalize(instance->normalToWorld.vector(t.normal)) : t.normal;
    Vec3 outward = normalize(motionNormal.vector(baseOutward));
    const float b0 = 1.0f - b1 - b2;
    Vec3 vertexNormal;
    if (mesh.hasNormals) {
        vertexNormal = normalize(mesh.n[(size_t)t.i0] * b0 + mesh.n[(size_t)t.i1] * b1 + mesh.n[(size_t)t.i2] * b2);
        if (instance) vertexNormal = normalize(instance->normalToWorld.vector(vertexNormal));
        vertexNormal = normalize(motionNormal.vector(vertexNormal));
        if (dot(vertexNormal, outward) < 0) outward = -outward;
    }
    h.frontFace = dot(worldRay.direction, outward) < 0;
    h.ng = h.frontFace ? outward : -outward;
    h.n = h.ng;
    if (mesh.hasNormals) {
        Vec3 n = vertexNormal;
        if (dot(n, h.ng) < 0)
            n = -n;
        if (dot(n, worldRay.direction) > 0)
            n = -n;
        h.n = n;
    }
    if (mesh.hasST) {
        const auto uv0 = mesh.st[(size_t)t.i0];
        const auto uv1 = mesh.st[(size_t)t.i1];
        const auto uv2 = mesh.st[(size_t)t.i2];
        h.u = b0 * uv0[0] + b1 * uv1[0] + b2 * uv2[0];
        h.v = b0 * uv0[1] + b1 * uv1[1] + b2 * uv2[1];
    }
    const Vec3 tangentP0 = motionDelta.point(instance ? instance->toWorld.point(t.p0) : t.p0);
    const Vec3 tangentP1 = motionDelta.point(instance ? instance->toWorld.point(t.p0 + t.e1) : t.p0 + t.e1);
    const Vec3 tangentP2 = motionDelta.point(instance ? instance->toWorld.point(t.p0 + t.e2) : t.p0 + t.e2);
    const float *st0 = mesh.hasST ? mesh.st[(size_t)t.i0].data() : nullptr;
    const float *st1 = mesh.hasST ? mesh.st[(size_t)t.i1].data() : nullptr;
    const float *st2 = mesh.hasST ? mesh.st[(size_t)t.i2].data() : nullptr;
    triangleTangents(tangentP0, tangentP1, tangentP2, st0, st1, st2, h.dpdu, h.dpdv);    if (mesh.hasColors)
        h.color = mesh.color[(size_t)t.i0] * b0 + mesh.color[(size_t)t.i1] * b1 + mesh.color[(size_t)t.i2] * b2;
    h.draw = instance ? instance->draw : mesh.draw;
    h.primitive = triIndex;
    if (!candidateSolid(worldRay, h, depth))
        return false;
    best = h;
    return true;
}

bool intersectPrimitive(int primitiveIndex, const Ray &ray, float tMin, float tMax, int depth, Hit &best)
{
    const PrimitiveRef &p = state.primitives[(size_t)primitiveIndex];
    if (p.kind == 0) return intersectSphere(p.index, ray, tMin, tMax, depth, best);
    const Mesh &mesh = state.meshes[(size_t)state.triangles[(size_t)p.index].mesh];
    const DrawCall &draw = state.draws[(size_t)mesh.draw];
    const Mat4 worldToBase = drawMotionDeltaAt(draw, ray.time).inverse();
    const Ray baseRay{worldToBase.point(ray.origin), worldToBase.vector(ray.direction), ray.time};
    return intersectTriangle(p.index, baseRay, tMin, tMax, depth, best, nullptr, &ray);
}

struct QueryStats { int nodes = 0, primitives = 0; };

bool intersectInstance(const Instance &instance, const Ray &worldRay, float tMin, float tMax,
                       int depth, Hit &best, QueryStats *stats, bool anyHit)
{
    const MeshBlas &blas = state.meshBvhs[(size_t)instance.mesh];
    const DrawCall &draw = state.draws[(size_t)instance.draw];
    const Mat4 worldToBase = drawMotionDeltaAt(draw, worldRay.time).inverse();
    const Ray baseRay{worldToBase.point(worldRay.origin), worldToBase.vector(worldRay.direction), worldRay.time};
    const Ray local{instance.toBase.point(baseRay.origin), instance.toBase.vector(baseRay.direction), worldRay.time};
    auto test = [&](int ref) {
        if (stats)
            ++stats->primitives;
        return intersectTriangle(blas.refs[(size_t)ref].index, local, tMin, tMax, depth,
                                 best, &instance, &worldRay);
    };
    bool found = false;
    if (options.noAccel || blas.nodes.empty()) {
        for (size_t i = 0; i < blas.refs.size(); ++i) {
            const bool got = test((int)i);
            found |= got;
            if (got && anyHit)
                return true;
        }
        return found;
    }
    if (options.bvhWidth == 4 && !blas.wide.empty()) {
        traverseWide(blas.wide, local, tMin, tMax, best.t, stats ? &stats->nodes : nullptr, [&](int first, int count) {
            for (int i = 0; i < count; ++i) {
                const bool got = test(blas.order[(size_t)(first + i)]);
                found |= got;
                if (got && anyHit)
                    return true;
            }
            return false;
        });
        return found;
    }
    float nearRoot;
    if (!boxHit(blas.nodes[0].bounds, local, tMin, std::min(tMax, best.t), &nearRoot))
        return false;
    struct Entry { int node; float nearT; };
    SmallStack<Entry, 64> stack;
    stack.push_back({0, nearRoot});
    while (!stack.empty()) {
        const Entry entry = stack.back();
        stack.pop_back();
        if (entry.nearT > std::min(tMax, best.t))
            continue;
        const BvhNode &node = blas.nodes[(size_t)entry.node];
        if (stats)
            ++stats->nodes;
        if (node.count > 0) {
            for (int i = 0; i < node.count; ++i) {
                const bool got = test(blas.order[(size_t)(node.first + i)]);
                found |= got;
                if (got && anyHit)
                    return true;
            }
            continue;
        }
        float ln, rn;
        const float limit = std::min(tMax, best.t);
        const bool lh = boxHit(blas.nodes[(size_t)node.left].bounds, local, tMin, limit, &ln);
        const bool rh = boxHit(blas.nodes[(size_t)node.right].bounds, local, tMin, limit, &rn);
        if (lh && rh) {
            if (ln < rn) {
                stack.push_back({node.right, rn});
                stack.push_back({node.left, ln});
            } else {
                stack.push_back({node.left, ln});
                stack.push_back({node.right, rn});
            }
        } else if (lh) {
            stack.push_back({node.left, ln});
        } else if (rh) {
            stack.push_back({node.right, rn});
        }
    }
    return found;
}

bool intersectScene(const Ray &ray, float tMin, float tMax, int depth, Hit &hit, QueryStats *stats = nullptr,
                    bool anyHit = false, int ignoreDraw = -1)
{
    if (RenderBudget::timeUp())
        return false;
    bool found = false;
    auto testPrimitive = [&](int pi) {
        if (stats)
            ++stats->primitives;
        const PrimitiveRef &primitive = state.primitives[(size_t)pi];
        const int draw = primitive.kind == 0 ? state.spheres[(size_t)primitive.index].draw
                         : primitive.kind == 1 ? state.meshes[(size_t)state.triangles[(size_t)primitive.index].mesh].draw
                                               : state.instances[(size_t)primitive.index].draw;
        if (draw == ignoreDraw)
            return false;
        const bool got = primitive.kind == 2 ? intersectInstance(state.instances[(size_t)primitive.index], ray,
                                                                 tMin, tMax, depth, hit, stats, anyHit)
                                              : intersectPrimitive(pi, ray, tMin, tMax, depth, hit);
        if (got)
            found = true;
        return got;
    };
    if (options.noAccel || state.bvh.empty()) {
        for (size_t i = 0; i < state.primitives.size(); ++i)
            if (testPrimitive((int)i) && anyHit)
                return true;
        return found;
    }
    if (options.bvhWidth == 4 && !state.bvh4.empty()) {
        traverseWide(state.bvh4, ray, tMin, tMax, hit.t, stats ? &stats->nodes : nullptr, [&](int first, int count) {
            for (int i = 0; i < count; ++i)
                if (testPrimitive(state.primitiveOrder[(size_t)(first + i)]) && anyHit)
                    return true;
            return false;
        });
        return found;
    }
    struct Entry { int node; float nearT; };
    SmallStack<Entry, 64> stack;
    float rootNear;
    if (!boxHit(state.bvh[0].bounds, ray, tMin, std::min(tMax, hit.t), &rootNear))
        return false;
    stack.push_back({0, rootNear});
    while (!stack.empty()) {
        const Entry entry = stack.back();
        stack.pop_back();
        if (entry.nearT > std::min(tMax, hit.t))
            continue;
        const BvhNode &node = state.bvh[(size_t)entry.node];
        if (stats)
            ++stats->nodes;
        if (node.count > 0) {
            for (int i = 0; i < node.count; ++i)
                if (testPrimitive(state.primitiveOrder[(size_t)(node.first + i)]) && anyHit)
                    return true;
            continue;
        }
        float ln, rn;
        const float limit = std::min(tMax, hit.t);
        const bool lh = boxHit(state.bvh[(size_t)node.left].bounds, ray, tMin, limit, &ln);
        const bool rh = boxHit(state.bvh[(size_t)node.right].bounds, ray, tMin, limit, &rn);
        if (lh && rh) {
            if (ln < rn) {
                stack.push_back({node.right, rn});
                stack.push_back({node.left, ln});
            } else {
                stack.push_back({node.left, ln});
                stack.push_back({node.right, rn});
            }
        } else if (lh) {
            stack.push_back({node.left, ln});
        } else if (rh) {
            stack.push_back({node.right, rn});
        }
    }
    return found;
}

int buildNode(const std::vector<PrimitiveRef> &refs, std::vector<int> &order,
              std::vector<BvhNode> &nodes, int first, int count)
{
    const int nodeIndex = (int)nodes.size();
    nodes.emplace_back();
    Bounds bounds, centroids;
    for (int i = first; i < first + count; ++i) {
        const PrimitiveRef &p = refs[(size_t)order[(size_t)i]];
        bounds.add(p.bounds);
        centroids.add(p.bounds.centroid());
    }
    nodes[(size_t)nodeIndex].bounds = bounds;
    if (count <= 8) {
        nodes[(size_t)nodeIndex].first = first;
        nodes[(size_t)nodeIndex].count = count;
        return nodeIndex;
    }

    int mid = first;
    bool split = false;
    if (options.bvh == "midpoint") {
        const int axis = maxAxis(centroids.extent());
        const float plane = centroids.centroid()[axis];
        auto begin = order.begin() + first;
        auto end = begin + count;
        auto it = std::partition(begin, end, [&](int i) { return refs[(size_t)i].bounds.centroid()[axis] < plane; });
        mid = (int)(it - order.begin());
        if (mid > first && mid < first + count)
            split = true;
    } else {
        constexpr int bins = 16;
        const Vec3 cmin = centroids.lo, cmax = centroids.hi;
        float bestCost = std::numeric_limits<float>::infinity();
        int bestAxis = -1, bestBin = -1;
        const float parentArea = std::max(bounds.area(), 1.0e-30f);
        for (int axis = 0; axis < 3; ++axis) {
            const float span = cmax[axis] - cmin[axis];
            if (span <= 1.0e-12f)
                continue;
            struct Bin { Bounds b; int n = 0; } bucket[bins];
            for (int i = first; i < first + count; ++i) {
                const int pi = order[(size_t)i];
                const Bounds &pb = refs[(size_t)pi].bounds;
                const int bi = std::min(bins - 1, (int)((pb.centroid()[axis] - cmin[axis]) / span * bins));
                bucket[bi].b.add(pb);
                ++bucket[bi].n;
            }
            Bounds leftB[bins - 1], rightB[bins - 1];
            int leftN[bins - 1], rightN[bins - 1];
            Bounds acc;
            int n = 0;
            for (int i = 0; i < bins - 1; ++i) {
                if (bucket[i].n)
                    acc.add(bucket[i].b);
                n += bucket[i].n;
                leftB[i] = acc;
                leftN[i] = n;
            }
            acc = Bounds();
            n = 0;
            for (int i = bins - 1; i > 0; --i) {
                if (bucket[i].n)
                    acc.add(bucket[i].b);
                n += bucket[i].n;
                rightB[i - 1] = acc;
                rightN[i - 1] = n;
            }
            for (int i = 0; i < bins - 1; ++i) {
                if (!leftN[i] || !rightN[i])
                    continue;
                const float cost = 1.0f + (leftB[i].area() * leftN[i] + rightB[i].area() * rightN[i]) / parentArea;
                if (cost < bestCost) {
                    bestCost = cost;
                    bestAxis = axis;
                    bestBin = i;
                }
            }
        }
        if (bestAxis >= 0 && (bestCost < (float)count || count > 64)) {
            const float span = cmax[bestAxis] - cmin[bestAxis];
            auto begin = order.begin() + first;
            auto end = begin + count;
            auto it = std::partition(begin, end, [&](int i) {
                int bi = std::min(bins - 1, (int)((refs[(size_t)i].bounds.centroid()[bestAxis] - cmin[bestAxis]) / span * bins));
                return bi <= bestBin;
            });
            mid = (int)(it - order.begin());
            if (mid > first && mid < first + count)
                split = true;
        }
    }
    if (!split && count > 8) {
        const int axis = maxAxis(centroids.extent());
        auto begin = order.begin() + first;
        auto middle = begin + count / 2;
        auto end = begin + count;
        std::nth_element(begin, middle, end, [&](int a, int b) {
            return refs[(size_t)a].bounds.centroid()[axis] < refs[(size_t)b].bounds.centroid()[axis];
        });
        mid = first + count / 2;
        split = true;
    }
    if (!split) {
        nodes[(size_t)nodeIndex].first = first;
        nodes[(size_t)nodeIndex].count = count;
        return nodeIndex;
    }

    {
        const int left = buildNode(refs, order, nodes, first, mid - first);
        const int right = buildNode(refs, order, nodes, mid, first + count - mid);
        nodes[(size_t)nodeIndex].left = left;
        nodes[(size_t)nodeIndex].right = right;
    }
    return nodeIndex;
}

float halfArea(const Bounds &b)
{
    const Vec3 e = b.hi - b.lo;
    return e.x * e.y + e.y * e.z + e.z * e.x;
}

/* Collapse the binary BVH below node b into 4-wide nodes appended to out
 * (Dammertz et al. 2008): start from b's two children and, while there
 * are fewer than four, open the inner child with the largest surface
 * area, putting its two children in its place so the binary tree's order
 * is kept. Each of the (up to) four becomes a slot of the new node: a
 * leaf as it is, an inner node collapsed in turn. A binary tree that is a
 * single leaf becomes a node with one slot. Returns the node's index. */
int collapseBvh4(const std::vector<BvhNode> &bin, int b, std::vector<Bvh4Node> &out)
{
    const int index = (int)out.size();
    out.emplace_back();
    int kids[4], n = 0;
    if (bin[(size_t)b].count > 0) {
        kids[n++] = b;
    } else {
        kids[n++] = bin[(size_t)b].left;
        kids[n++] = bin[(size_t)b].right;
    }
    while (n < 4) {
        int open = -1;
        float largest = -1.0f;
        for (int i = 0; i < n; ++i) {
            const BvhNode &k = bin[(size_t)kids[i]];
            if (k.count > 0)
                continue;
            const float a = halfArea(k.bounds);
            if (a > largest) {
                largest = a;
                open = i;
            }
        }
        if (open < 0)
            break;
        const BvhNode &k = bin[(size_t)kids[open]];
        for (int j = n; j > open + 1; --j)
            kids[j] = kids[j - 1];
        kids[open] = k.left;
        kids[open + 1] = k.right;
        ++n;
    }
    Bvh4Node node{};
    node.n = n;
    for (int i = 0; i < 4; ++i) {
        node.child[i] = -1;
        node.first[i] = node.count[i] = 0;
        for (int a = 0; a < 3; ++a)
            node.lo[a][i] = node.hi[a][i] = 0.0f; /* an empty slot; the traversal looks at slots below n only */
    }
    for (int i = 0; i < n; ++i) {
        const BvhNode &k = bin[(size_t)kids[i]];
        for (int a = 0; a < 3; ++a) {
            node.lo[a][i] = k.bounds.lo[a];
            node.hi[a][i] = k.bounds.hi[a];
        }
        if (k.count > 0) {
            node.first[i] = k.first;
            node.count[i] = k.count;
        } else {
            node.child[i] = collapseBvh4(bin, kids[i], out); /* appends: out may move, so node is copied in last */
        }
    }
    out[(size_t)index] = node;
    return index;
}

void buildAcceleration()
{
    state.primitives.clear();
    state.primitiveOrder.clear();
    state.bvh.clear();
    state.bvh4.clear();
    state.meshBvhs.clear();
    state.meshBvhs.resize(state.meshes.size());
    for (size_t i = 0; i < state.spheres.size(); ++i)
        state.primitives.push_back({0, (int)i, state.spheres[i].bounds});
    for (size_t meshIndex = 0; meshIndex < state.meshes.size(); ++meshIndex) {
        const Mesh &mesh = state.meshes[meshIndex];
        if (!mesh.instanced) {
            for (int i = mesh.firstTriangle; i < mesh.firstTriangle + mesh.triangleCount; ++i)
                state.primitives.push_back({1, i, state.triangles[(size_t)i].bounds});
            continue;
        }
        MeshBlas &blas = state.meshBvhs[meshIndex];
        Bounds meshBounds;
        blas.refs.reserve((size_t)mesh.triangleCount);
        for (int i = mesh.firstTriangle; i < mesh.firstTriangle + mesh.triangleCount; ++i) {
            blas.refs.push_back({1, i, state.triangles[(size_t)i].bounds});
            meshBounds.add(state.triangles[(size_t)i].bounds);
        }
        blas.order.resize(blas.refs.size());
        for (size_t i = 0; i < blas.order.size(); ++i)
            blas.order[i] = (int)i;
        if (!options.noAccel && !blas.refs.empty()) {
            buildNode(blas.refs, blas.order, blas.nodes, 0, (int)blas.order.size());
            if (options.bvhWidth == 4)
                collapseBvh4(blas.nodes, 0, blas.wide);
        }
        state.instances.push_back({(int)meshIndex, mesh.draw, Mat4::identity(),
                                   Mat4::identity(), Mat4::identity(), meshBounds});
    }
    for (size_t i = 0; i < state.instances.size(); ++i) {
        Instance &instance = state.instances[i];
        if (!std::isfinite(instance.bounds.lo.x)) {
            const MeshBlas &blas = state.meshBvhs[(size_t)instance.mesh];
            Bounds base;
            if (blas.nodes.empty()) {
                for (const PrimitiveRef &ref : blas.refs)
                    base.add(ref.bounds);
            } else {
                base = blas.nodes[0].bounds;
            }
            instance.bounds = transformedBounds(base, instance.toWorld);
        }
        state.primitives.push_back({2, (int)i, instance.bounds});
    }
    state.primitiveOrder.resize(state.primitives.size());
    for (size_t i = 0; i < state.primitiveOrder.size(); ++i)
        state.primitiveOrder[i] = (int)i;
    if (!options.noAccel && !state.primitives.empty()) {
        buildNode(state.primitives, state.primitiveOrder, state.bvh, 0, (int)state.primitiveOrder.size());
        int leaves = 0;
        int maxDepth = 0;
        auto countNodes = [&](auto &&self, int nodeIndex, int depth) -> void {
            const BvhNode &node = state.bvh[(size_t)nodeIndex];
            maxDepth = std::max(maxDepth, depth);
            if (node.count > 0) {
                ++leaves;
                return;
            }
            self(self, node.left, depth + 1);
            self(self, node.right, depth + 1);
        };
        countNodes(countNodes, 0, 1);
        std::printf("BVH %s: %zu primitives, %zu nodes, %d leaves, depth %d\n",
                    options.bvh.c_str(), state.primitives.size(), state.bvh.size(), leaves, maxDepth);
        if (options.bvhWidth == 4) {
            collapseBvh4(state.bvh, 0, state.bvh4);
            std::printf("BVH4: %zu nodes, collapsed from the binary BVH\n", state.bvh4.size());
        }
    } else if (options.noAccel) {
        std::printf("BVH disabled: %zu primitives (brute force)\n", state.primitives.size());
    }
    if (!state.instances.empty()) {
        size_t uniqueTriangles = 0, blasNodes = 0;
        for (const MeshBlas &blas : state.meshBvhs) {
            uniqueTriangles += blas.refs.size();
            blasNodes += blas.nodes.size();
        }
        std::printf("INSTANCES %zu draws, %zu shared triangles, %zu BLAS nodes\n",
                    state.instances.size(), uniqueTriangles, blasNodes);
    }
}

/* The emitting draws become lights after the scene's own lights, in two
 * passes: the spheres first, then the meshes, each pass in the order of
 * the draws. The order is the reference renderer's: a light sample picks
 * a light by its index, so the order decides which light each sample
 * reaches, and the images depend on it (Agent327Pinned and JunkShop draw
 * their sphere lamps among their quads). */
void addEmitterLights()
{
    for (int pass = 0; pass < 2; ++pass)
    for (size_t drawIndex = 0; drawIndex < state.draws.size(); ++drawIndex) {
        const DrawCall &d = state.draws[drawIndex];
        const Vec3 emission(d.material.emission);
        if (maxComponent(emission) <= 0 || d.lightArea <= 0)
            continue;
        if (d.sphere != (pass == 0))
            continue; /* spheres in the first pass, meshes in the second */
        Light l;
        l.type = Light::Point;
        l.position = d.lightCenter;
        const bool rounded = d.sphere || d.roundedEmitter;
        l.intensity = emission * (rounded ? 0.25f : 1.0f) * d.lightArea;
        l.direction = d.lightNormal;
        l.draw = (int)drawIndex;
        l.areaStandin = !rounded;
        l.emitter = true;
        l.emission = emission;
        l.center = d.lightCenter;
        if (d.sphere) {
            l.sphereEmitter = true;
            for (const Sphere &sphere : state.spheres) {
                if (sphere.draw != (int)drawIndex) continue;
                const float sx = length(d.objectToWorld.vector(Vec3(1, 0, 0)));
                const float sy = length(d.objectToWorld.vector(Vec3(0, 1, 0)));
                const float sz = length(d.objectToWorld.vector(Vec3(0, 0, 1)));
                l.radius = sphere.radius * (sx + sy + sz) / 3.0f;
                l.extent = l.radius;
                break;
            }
            l.area = d.lightArea;
        } else {
            for (size_t ii = 0; ii < state.instances.size(); ++ii) {
                if (state.instances[ii].draw == (int)drawIndex) {
                    l.instance = (int)ii;
                    l.mesh = state.instances[ii].mesh;
                    break;
                }
            }
            if (l.mesh < 0) {
                for (size_t mi = 0; mi < state.meshes.size(); ++mi)
                    if (state.meshes[mi].draw == (int)drawIndex) { l.mesh = (int)mi; break; }
            }
            if (l.mesh >= 0) {
                const Mesh &mesh = state.meshes[(size_t)l.mesh];
                const Instance *instance = l.instance >= 0 ? &state.instances[(size_t)l.instance] : nullptr;
                for (int j = 0; j < mesh.triangleCount; ++j) {
                    const int ti = mesh.firstTriangle + j;
                    const Triangle &tri = state.triangles[(size_t)ti];
                    const Vec3 p0 = instance ? instance->toWorld.point(tri.p0) : tri.p0;
                    const Vec3 e1 = instance ? instance->toWorld.vector(tri.e1) : tri.e1;
                    const Vec3 e2 = instance ? instance->toWorld.vector(tri.e2) : tri.e2;
                    const float area = 0.5f * length(cross(e1, e2));
                    if (!(area > 0)) continue;
                    l.area += area;
                    l.areaCdf.push_back(l.area);
                    l.triangles.push_back(ti);
                    const Vec3 v0 = p0 - l.center;
                    const Vec3 v1 = p0 + e1 - l.center;
                    const Vec3 v2 = p0 + e2 - l.center;
                    l.extent = std::max(l.extent, std::max(length(v0), std::max(length(v1), length(v2))));
                }
            }
        }
        state.lights.push_back(l);
    }
}

Vec3 environmentRadiance(const Vec3 &worldDirection)
{
    if (state.environment < 0)
        return Vec3(state.background);
    const float a = -state.environmentRotateY * 3.14159265358979323846f / 180.0f;
    const float c = std::cos(a), s = std::sin(a);
    const Vec3 d = normalize(Vec3(c * worldDirection.x + s * worldDirection.z, worldDirection.y,
                                  -s * worldDirection.x + c * worldDirection.z));
    float u = std::atan2(d.x, d.z) / (2.0f * 3.14159265358979323846f);
    if (u < 0)
        u += 1.0f;
    const float v = std::acos(std::max(-1.0f, std::min(1.0f, d.y))) / 3.14159265358979323846f;
    float rgba[4];
    textureLookupLatLong(state.environment, u, v, rgba);
    return Vec3(rgba) * state.environmentScale;
}

void buildEnvironmentDistribution()
{
    state.envWidth = state.envHeight = 0;
    state.envRowCdf.clear(); state.envColumnCdf.clear(); state.envTexelMass.clear();
    state.envWeightSum = 0;
    if (state.environment < 0 || !textureSize(state.environment, state.envWidth, state.envHeight) ||
        state.envWidth <= 0 || state.envHeight <= 0) return;
    const int w = state.envWidth, h = state.envHeight;
    std::vector<double> weights((size_t)w * h, 0.0);
    double rawSum = 0;
    auto luminance = [](int x, int y) {
        x = (x % state.envWidth + state.envWidth) % state.envWidth;
        y = std::max(0, std::min(state.envHeight - 1, y));
        float rgba[4]; textureTexel(state.environment, x, y, rgba);
        return (double)std::max(0.0f, 0.2126f * rgba[0] + 0.7152f * rgba[1] + 0.0722f * rgba[2]);
    };
    for (int y = 0; y < h; ++y) {
        const double sinTheta = std::sin(3.14159265358979323846 * ((double)y + 0.5) / h);
        for (int x = 0; x < w; ++x) {
            double bright = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    bright = std::max(bright, luminance(x + dx, y + dy));
            const double q = bright * sinTheta;
            weights[(size_t)y * w + x] = q;
            rawSum += q;
        }
    }
    const double floor = rawSum / (double)(w * h) * 1.0e-6;
    state.envWeightSum = rawSum + (floor + 1.0e-20) * (double)(w * h);
    state.envRowCdf.resize((size_t)h);
    state.envColumnCdf.resize((size_t)w * h);
    state.envTexelMass.resize((size_t)w * h);
    double run = 0;
    for (int y = 0; y < h; ++y) {
        double row = 0;
        for (int x = 0; x < w; ++x) row += weights[(size_t)y * w + x] + floor + 1.0e-20;
        run += row;
        state.envRowCdf[(size_t)y] = run / state.envWeightSum;
        double colRun = 0;
        for (int x = 0; x < w; ++x) {
            const size_t k = (size_t)y * w + x;
            const double q = weights[k] + floor + 1.0e-20;
            colRun += q;
            state.envColumnCdf[k] = colRun / row;
            state.envTexelMass[k] = q / state.envWeightSum;
        }
    }
    state.envRowCdf.back() = 1.0;
    for (int y = 0; y < h; ++y) state.envColumnCdf[(size_t)y * w + w - 1] = 1.0;
}

struct EnvironmentSample { Vec3 wi; Vec3 Le; float pdf = 0; };

float environmentPdf(const Vec3 &worldDirection)
{
    if (state.environment < 0 || state.envWeightSum <= 0) return 0;
    const double a = -(double)state.environmentRotateY * 3.14159265358979323846 / 180.0;
    const double c = std::cos(a), s = std::sin(a);
    const double mx = c * worldDirection.x + s * worldDirection.z;
    const double my = worldDirection.y;
    const double mz = -s * worldDirection.x + c * worldDirection.z;
    const double rho = std::sqrt(mx * mx + mz * mz);
    const double sinTheta = rho / std::sqrt(rho * rho + my * my);
    if (sinTheta == 0.0) return 0;
    double u = std::atan2(mx, mz) / (2.0 * 3.14159265358979323846);
    if (u < 0) u += 1.0;
    const double v = std::atan2(rho, my) / 3.14159265358979323846;
    const int x = std::min(state.envWidth - 1, (int)(u * state.envWidth));
    const int y = std::min(state.envHeight - 1, (int)(v * state.envHeight));
    const size_t index = (size_t)y * state.envWidth + x;
    const double rowLo = y ? state.envRowCdf[(size_t)y - 1] : 0.0;
    const double colLo = x ? state.envColumnCdf[index - 1] : 0.0;
    const double rowP = state.envRowCdf[(size_t)y] - rowLo;
    const double colP = state.envColumnCdf[index] - colLo;
    const double p = (double)state.envWidth * state.envHeight * rowP * colP;
    const double pst = 1.0 / 64.0 + (63.0 / 64.0) * p;
    return (float)(pst / (2.0 * 3.14159265358979323846 * 3.14159265358979323846 * sinTheta));
}

EnvironmentSample sampleEnvironment(Sample2 u)
{
    EnvironmentSample e;
    if (state.environment < 0) return e;
    double s, t;
    if (u.u < 1.0f / 64.0f) {
        s = u.v;
        t = 64.0 * (double)u.u;
    } else {
        const double q = ((double)u.u - 1.0 / 64.0) / (63.0 / 64.0);
        auto it = std::lower_bound(state.envRowCdf.begin(), state.envRowCdf.end(), q);
        const int y = std::min(state.envHeight - 1, (int)(it - state.envRowCdf.begin()));
        const double rowLo = y ? state.envRowCdf[(size_t)y - 1] : 0.0;
        const double rowHi = state.envRowCdf[(size_t)y];
        t = ((double)y + (q - rowLo) / std::max(1.0e-300, rowHi - rowLo)) / state.envHeight;
        const size_t base = (size_t)y * state.envWidth;
        auto cb = state.envColumnCdf.begin() + (ptrdiff_t)base;
        auto ce = cb + state.envWidth;
        auto ci = std::lower_bound(cb, ce, (double)u.v);
        const int x = std::min(state.envWidth - 1, (int)(ci - cb));
        const double colLo = x ? state.envColumnCdf[base + (size_t)x - 1] : 0.0;
        const double colHi = state.envColumnCdf[base + (size_t)x];
        s = ((double)x + ((double)u.v - colLo) / std::max(1.0e-300, colHi - colLo)) / state.envWidth;
    }
    const double theta = 3.14159265358979323846 * t;
    const double phi = 2.0 * 3.14159265358979323846 * s;
    const double st = std::sin(theta);
    const double mx = st * std::sin(phi), my = std::cos(theta), mz = st * std::cos(phi);
    /* environmentRadiance maps world directions by the inverse of the
     * scene rotation, so sampling the map must apply the inverse mapping. */
    const double a = -(double)state.environmentRotateY * 3.14159265358979323846 / 180.0;
    const double c = std::cos(a), sn = std::sin(a);
    e.wi = Vec3((float)(c * mx - sn * mz), (float)my, (float)(sn * mx + c * mz));
    e.Le = environmentRadiance(e.wi);
    e.pdf = environmentPdf(e.wi);
    return e;
}

bool hasSkyLight()
{
    return state.environment >= 0 || maxComponent(Vec3(state.background)) > 0.0f;
}

float skyPdf(const Vec3 &direction)
{
    if (state.environment < 0 || options.envSampling == "uniform")
        return uniformSpherePdf();
    return environmentPdf(direction);
}

bool shadowed(const Vec3 &point, const Vec3 &normal, const Vec3 &direction, float maxT,
              int ignoreDraw = -1, float time = 0.0f)
{
    const float side = dot(normal, direction) >= 0 ? 1.0f : -1.0f;
    Ray shadowRay{point + normal * (side * 1.0e-4f), direction, time};
    Hit blocker;
    return intersectScene(shadowRay, 1.0e-4f, maxT, -1, blocker, nullptr, true, ignoreDraw);
}

bool shadowedToTarget(const Vec3 &point, const Vec3 &normal, const Vec3 &target, float time = 0.0f,
                      int ignoreDraw = -1)
{
    constexpr float epsilon = 1.0e-4f;
    const Vec3 offset = normal * (dot(normal, target - point) >= 0.0f ? epsilon : -epsilon);
    const Vec3 origin = point + offset;
    const Vec3 toTarget = target - origin;
    const float distance = length(toTarget);
    if (!(distance > 2.0f * epsilon))
        return false;
    const Ray shadowRay{origin, toTarget / distance, time};
    Hit blocker;
    return intersectScene(shadowRay, epsilon, distance - epsilon, -1, blocker, nullptr, true, ignoreDraw);
}

Vec3 shadowTransmission(const Vec3 &point, const Vec3 &normal, const Vec3 &direction, float maxT,
                        int ignoreDraw, float time = 0.0f)
{
    if (!state.tintedShadows)
        return shadowed(point, normal, direction, maxT, ignoreDraw, time) ? Vec3(0.0f) : Vec3(1.0f);

    const float side = dot(normal, direction) >= 0 ? 1.0f : -1.0f;
    const Ray ray{point + normal * (side * 1.0e-4f), direction, time};
    Vec3 throughput(1.0f);
    float nextT = 1.0e-4f;
    for (int crossings = 0; crossings < 64; ++crossings) {
        Hit blocker;
        if (!intersectScene(ray, nextT, maxT, -1, blocker, nullptr, false, ignoreDraw))
            return throughput;
        RtShadeContext c = shadeContext(ray, blocker, -1);
        const DrawCall &draw = state.draws[(size_t)blocker.draw];
        if (draw.surface.fn) {
            c.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
            draw.surface.fn(&c);
        }
        const float transmission = std::max(0.0f, std::min(1.0f, c.m.transmission));
        if (transmission <= 0)
            return Vec3(0.0f);
        const Vec3 albedo(c.m.albedo);
        const Vec3 tint = maxComponent(albedo) > 0 ? clamp01(albedo) : Vec3(1.0f);
        throughput *= tint * transmission;
        if (maxComponent(throughput) < 1.0e-4f)
            return Vec3(0.0f);
        nextT = blocker.t + 1.0e-4f;
        if (nextT >= maxT)
            return throughput;
    }
    return Vec3(0.0f); /* fail closed on degenerate overlapping surfaces */
}

constexpr float Pi = 3.14159265358979323846f;
constexpr float RayEpsilon = 1.0e-4f;

void orthonormalBasis(const Vec3 &axis, Vec3 &tangent, Vec3 &bitangent)
{
    const Vec3 helper = std::fabs(axis.x) < 0.9f ? Vec3(1, 0, 0) : Vec3(0, 1, 0);
    tangent = normalize(cross(helper, axis));
    bitangent = cross(axis, tangent);
}

Vec3 toWorld(const Vec3 &local, const Vec3 &axis)
{
    Vec3 t, b;
    orthonormalBasis(axis, t, b);
    return normalize(t * local.x + b * local.y + axis * local.z);
}

struct LightSample {
    Vec3 wi, Le, target;
    float pdf = 0, tmax = std::numeric_limits<float>::infinity();
    bool delta = false;
};

bool shadeEmitterPoint(const Light &light, const Ray &ray, Hit &hit, int depth, Vec3 &Le)
{
    if (!candidateSolid(ray, hit, depth + 1)) return false;
    const DrawCall &draw = state.draws[(size_t)light.draw];
    RtShadeContext c = shadeContext(ray, hit, depth + 1);
    if (draw.surface.fn) {
        c.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
        draw.surface.fn(&c);
    }
    Le = Vec3(c.m.emission);
    return maxComponent(Le) > 0;
}

bool sampleLight(const Light &light, const Vec3 &P, Sample2 u, int depth, LightSample &ls)
{
    if (!light.emitter) {
        ls.delta = true; ls.pdf = 1; ls.Le = light.intensity;
        if (light.type == Light::Directional) {
            ls.wi = normalize(-light.direction);
            ls.target = P + ls.wi * 1.0e6f;
            ls.tmax = std::numeric_limits<float>::infinity();
            return true;
        }
        Vec3 toLight = light.position - P;
        const float dist2 = lengthSquared(toLight), dist = std::sqrt(dist2);
        if (dist <= 1.0e-6f) return false;
        ls.wi = toLight / dist;
        ls.target = light.position;
        ls.tmax = dist - RayEpsilon;
        ls.Le /= std::max(dist2, 1.0e-12f);
        if (light.type == Light::Spot) {
            const float cosAngle = dot(-ls.wi, light.direction);
            if (cosAngle <= light.cosOuter) return false;
            if (cosAngle < light.cosInner && light.cosInner > light.cosOuter)
                ls.Le *= (cosAngle - light.cosOuter) / (light.cosInner - light.cosOuter);
            if (light.maxDistance > 0) {
                if (dist >= light.maxDistance) return false;
                ls.Le *= std::max(0.0f, 1.0f - dist / light.maxDistance);
            }
        }
        return true;
    }

    ls.delta = false;
    if (light.sphereEmitter) {
        const double dx = (double)light.center.x - P.x;
        const double dy = (double)light.center.y - P.y;
        const double dz = (double)light.center.z - P.z;
        const double d2 = dx * dx + dy * dy + dz * dz;
        const double r2 = (double)light.radius * light.radius;
        if (!(d2 > 1.0e-20) || !(r2 > 0)) return false;
        const double d = std::sqrt(d2);
        if (d <= light.radius) {
            const Vec3 axis((float)(-dx / d), (float)(-dy / d), (float)(-dz / d)); /* from center toward P */
            Vec3 t, b; orthonormalBasis(axis, t, b);
            const float rho = light.radius * std::sqrt(u.u);
            const float phi = 2.0f * Pi * u.v;
            ls.target = light.center + t * (rho * std::cos(phi)) + b * (rho * std::sin(phi));
            const Vec3 v = ls.target - P;
            const float dist = length(v);
            if (dist <= 1.0e-8f) return false;
            ls.wi = v / dist;
            const float cosY = (float)(d / dist);
            ls.Le = light.emission * (Pi * light.radius * light.radius * cosY / (dist * dist) *
                                      ((float)(d2 + r2) / (light.radius * light.radius)));
            ls.pdf = 1.0f; ls.delta = true; ls.tmax = dist - RayEpsilon;
            return true;
        }
        const double oneMinusCosMax = (r2 / d2) / (1.0 + std::sqrt(1.0 - r2 / d2));
        const Vec3 axis((float)(dx / d), (float)(dy / d), (float)(dz / d));
        const float cosThetaMax = (float)std::sqrt(1.0 - r2 / d2);
        ls.wi = toWorld(sampleUniformCone(u, cosThetaMax), axis);
        const double wx = ls.wi.x, wy = ls.wi.y, wz = ls.wi.z;
        const double aq = wx * wx + wy * wy + wz * wz;
        const double bq = -(wx * dx + wy * dy + wz * dz);
        const double cq = d2 - r2;
        const double disc = std::max(0.0, bq * bq - aq * cq);
        const float dist = (float)((-bq - std::sqrt(disc)) / aq);
        ls.pdf = (float)(1.0 / (2.0 * Pi * oneMinusCosMax));
        ls.tmax = dist - RayEpsilon;
        ls.target = P + ls.wi * dist;
        ls.Le = light.emission;
        const DrawCall &draw = state.draws[(size_t)light.draw];
        Hit h;
        h.t = dist; h.p = ls.target; h.po = draw.worldToObject.point(h.p);
        const Vec3 po = h.po;
        Vec3 outward = normalize(draw.normalToWorld.vector(po / std::max(light.radius, 1.0e-8f)));
        h.frontFace = true; h.ng = outward; h.n = outward; h.draw = light.draw; h.primitive = -1;
        const float py = std::max(-1.0f, std::min(1.0f, po.y / std::max(light.radius, 1.0e-8f)));
        h.u = std::atan2(po.x, po.z) / (2.0f * Pi); if (h.u < 0) h.u += 1;
        h.v = std::acos(py) / Pi;
        if (!shadeEmitterPoint(light, {P, ls.wi}, h, depth, ls.Le)) return false;
        return true;
    }

    if (light.mesh < 0 || light.triangles.empty() || !(light.area > 0)) return false;
    const float a = u.u * light.area;
    size_t k = (size_t)(std::upper_bound(light.areaCdf.begin(), light.areaCdf.end(), a) - light.areaCdf.begin());
    k = std::min(k, light.areaCdf.size() - 1);
    const float lo = k ? light.areaCdf[k - 1] : 0.0f;
    const float share = light.areaCdf[k] - lo;
    Sample2 v{share > 0 ? std::min((a - lo) / share, 0x1.fffffep-1f) : 0.0f, u.v};
    const Vec3 bary = sampleUniformTriangle(v);
    const int triIndex = light.triangles[k];
    const Triangle &tri = state.triangles[(size_t)triIndex];
    const Mesh &mesh = state.meshes[(size_t)light.mesh];
    const Instance *instance = light.instance >= 0 ? &state.instances[(size_t)light.instance] : nullptr;
    const DrawCall &draw = state.draws[(size_t)light.draw];
    const Vec3 p0 = instance ? instance->toWorld.point(tri.p0) : tri.p0;
    const Vec3 e1 = instance ? instance->toWorld.vector(tri.e1) : tri.e1;
    const Vec3 e2 = instance ? instance->toWorld.vector(tri.e2) : tri.e2;
    const Vec3 y = p0 + e1 * bary.y + e2 * bary.z;
    Vec3 nGeom = normalize(cross(e1, e2));
    Vec3 nShade = nGeom;
    if (mesh.hasNormals) {
        nShade = normalize(mesh.n[(size_t)tri.i0] * bary.x + mesh.n[(size_t)tri.i1] * bary.y +
                           mesh.n[(size_t)tri.i2] * bary.z);
        if (instance) nShade = normalize(instance->normalToWorld.vector(nShade));
        if (dot(nShade, nGeom) < 0) nGeom = -nGeom;
    }
    const Vec3 toY = y - P;
    const float d2 = lengthSquared(toY), dist = std::sqrt(d2);
    if (dist <= 1.0e-8f) return false;
    ls.wi = toY / dist;
    const float cosY = dot(nGeom, -ls.wi);
    if (cosY <= 0) return false;
    ls.pdf = d2 / (light.area * cosY);
    ls.target = y; ls.tmax = dist - RayEpsilon; ls.Le = light.emission;

    Hit h;
    h.t = dist; h.p = y; h.po = draw.worldToObject.point(y); h.ng = nGeom; h.n = nShade;
    h.frontFace = true; h.draw = light.draw; h.primitive = triIndex;
    h.u = h.v = 0;
    const float *unused = nullptr; (void)unused;
    if (mesh.hasST) {
        const auto uv0 = mesh.st[(size_t)tri.i0], uv1 = mesh.st[(size_t)tri.i1], uv2 = mesh.st[(size_t)tri.i2];
        h.u = bary.x * uv0[0] + bary.y * uv1[0] + bary.z * uv2[0];
        h.v = bary.x * uv0[1] + bary.y * uv1[1] + bary.z * uv2[1];
        h.dpdu = instance ? instance->toWorld.vector(tri.tangentU) : tri.tangentU;
        h.dpdv = instance ? instance->toWorld.vector(tri.tangentV) : tri.tangentV;
    }
    if (mesh.hasColors)
        h.color = mesh.color[(size_t)tri.i0] * bary.x + mesh.color[(size_t)tri.i1] * bary.y +
                  mesh.color[(size_t)tri.i2] * bary.z;
    if (!shadeEmitterPoint(light, {P, ls.wi}, h, depth, ls.Le)) return false;
    return true;
}

float lightPdf(const Light &light, const Vec3 &P, const Vec3 &wi, const Hit &hit)
{
    if (!light.emitter || hit.draw != light.draw)
        return 0.0f;
    if (light.sphereEmitter) {
        const double dx = (double)light.center.x - P.x;
        const double dy = (double)light.center.y - P.y;
        const double dz = (double)light.center.z - P.z;
        const double d2 = dx * dx + dy * dy + dz * dz;
        const double r2 = (double)light.radius * light.radius;
        if (!(d2 > r2) || !(r2 > 0.0))
            return 0.0f;
        const double oneMinusCosMax = (r2 / d2) / (1.0 + std::sqrt(std::max(0.0, 1.0 - r2 / d2)));
        return oneMinusCosMax > 0.0 ? (float)(1.0 / (2.0 * Pi * oneMinusCosMax)) : 0.0f;
    }
    if (!(light.area > 0.0f))
        return 0.0f;
    const float distance2 = lengthSquared(hit.p - P);
    const float cosY = std::fabs(dot(hit.ng, -wi));
    return cosY > 0.0f ? distance2 / (light.area * cosY) : 0.0f;
}

float lightCosAngularRadius(const Light &light, const Vec3 &P)
{
    if (!light.emitter) return 1.0f;
    const float d2 = lengthSquared(light.center - P);
    if (d2 <= light.extent * light.extent) return -1.0f;
    return 1.0f - light.extent * light.extent / d2;
}

struct LobeOrigin {
    Vec3 P, Pw;
    float cosHalf = 2.0f, cosHalfW = 2.0f;
    bool bounced = false;
};

LobeOrigin newLobeOrigin(const LobeOrigin *before, const Vec3 &P, float cosHalf)
{
    LobeOrigin o;
    o.P = o.Pw = P; o.cosHalf = cosHalf; o.cosHalfW = 2.0f; o.bounced = false;
    if (before) {
        o.Pw = before->Pw; o.cosHalfW = before->cosHalfW;
        if (before->cosHalf < o.cosHalfW) { o.Pw = before->P; o.cosHalfW = before->cosHalf; }
    }
    return o;
}

float causticWeight(const Light &light, const Vec3 &P, float cosHalf)
{
    const float lobe = std::acos(std::min(1.0f, cosHalf));
    if (lobe <= 0) return 1.0f;
    const float radius = std::acos(std::min(1.0f, lightCosAngularRadius(light, P)));
    const float t = std::min(1.0f, std::max(0.0f, 2.0f * radius / lobe - 1.0f));
    return t * t * (3.0f - 2.0f * t);
}

float causticFactor(const Light &light, const LobeOrigin *o)
{
    if (!o) return 1.0f;
    Vec3 p = o->Pw; float width = o->cosHalfW;
    if (o->cosHalf < width) { p = o->P; width = o->cosHalf; }
    return width <= 1.0f ? causticWeight(light, p, width) : 1.0f;
}

float emissionWeight(const Light &light, const LobeOrigin *o)
{
    if (!o) return 1.0f;
    if (!o->bounced && lightCosAngularRadius(light, o->P) >= o->cosHalf) return 0.0f;
    Vec3 p = o->Pw; float width = o->cosHalfW;
    if (o->bounced && o->cosHalf < width) { p = o->P; width = o->cosHalf; }
    return width <= 1.0f ? causticWeight(light, p, width) : 1.0f;
}

Vec3 fresnelSchlick(const Vec3 &f0, float cosine)
{
    const float m = std::pow(std::max(0.0f, 1.0f - cosine), 5.0f);
    return f0 + (Vec3(1.0f) - f0) * m;
}

float dielectricFresnel(float ior, float cosTheta, bool inside, bool tir)
{
    if (tir) return 1.0f;
    const float etaI = inside ? ior : 1.0f;
    const float etaT = inside ? 1.0f : ior;
    const float cosI = std::max(0.0f, std::min(1.0f, cosTheta));
    const float eta = etaI / etaT;
    const float sin2T = eta * eta * std::max(0.0f, 1.0f - cosI * cosI);
    if (sin2T >= 1.0f) return 1.0f;
    const float cosT = std::sqrt(std::max(0.0f, 1.0f - sin2T));
    const float rs = (etaI * cosI - etaT * cosT) / (etaI * cosI + etaT * cosT);
    const float rp = (etaT * cosI - etaI * cosT) / (etaT * cosI + etaI * cosT);
    return 0.5f * (rs * rs + rp * rp);
}

float dielectricAverage(float ior, bool inside)
{
    const float r0 = (ior - 1.0f) / (ior + 1.0f);
    const float f0 = r0 * r0;
    return inside ? 1.0f - (20.0f / 21.0f) * (1.0f - f0) / (ior * ior)
                  : f0 + (1.0f - f0) / 21.0f;
}

Vec3 dielectricBodyTint(const Vec3 &kd)
{
    const float maximum = maxComponent(kd);
    return Vec3(1.0f) - (Vec3(maximum) - kd);
}

Vec3 pigmentFactor(const Vec3 &ks, float roughness, float muO, float muI,
                   bool dielectric, float ior, bool inside)
{
    Vec3 factor(1.0f);
    if (dielectric) {
        const float eo = dielectricFresnel(ior, muO, inside, false);
        const float ei = dielectricFresnel(ior, muI, inside, false);
        const float eb = dielectricAverage(ior, inside);
        const float denom = 1.0f - eb;
        const float f = denom > 0 ? ((1.0f - eo) * (1.0f - ei)) / denom : 0.0f;
        return Vec3(f);
    }
    if (maxComponent(ks) <= 0.0f) return factor;
    const float alpha = roughness * roughness;
    for (int ch = 0; ch < 3; ++ch) {
        float eo, ei, eb;
        if (alpha < 0.001f) {
            eo = ks[ch] + (1.0f - ks[ch]) * std::pow(1.0f - muO, 5.0f);
            ei = ks[ch] + (1.0f - ks[ch]) * std::pow(1.0f - muI, 5.0f);
            eb = ks[ch] + (1.0f - ks[ch]) / 21.0f;
        } else {
            eo = ggxAlbedo(roughness, muO, ks[ch]);
            ei = ggxAlbedo(roughness, muI, ks[ch]);
            eb = ggxAlbedoAverage(roughness, ks[ch]);
        }
        const float denom = 1.0f - eb;
        factor[ch] = denom > 0 ? ((1.0f - eo) * (1.0f - ei)) / denom : 0.0f;
    }
    return factor;
}

Vec3 pigmentAmbientFactor(const Vec3 &ks, float roughness, float muO,
                         bool dielectric, float ior, bool inside)
{
    if (dielectric) return Vec3(1.0f - dielectricFresnel(ior, muO, inside, false));
    Vec3 f(1.0f);
    if (maxComponent(ks) <= 0.0f) return f;
    for (int ch = 0; ch < 3; ++ch) {
        float e;
        if (roughness * roughness < 0.001f)
            e = ks[ch] + (1.0f - ks[ch]) * std::pow(1.0f - muO, 5.0f);
        else
            e = ggxAlbedo(roughness, muO, ks[ch]);
        f[ch] = 1.0f - e;
    }
    return f;
}

Vec3 traceCook(const Ray &ray, int depth, Sampler &sampler, const LobeOrigin *origin,
               QueryStats *cameraStats = nullptr)
{
    Hit h;
    QueryStats localStats;
    const bool didHit = intersectScene(ray, RayEpsilon, std::numeric_limits<float>::infinity(), depth, h,
                                       cameraStats ? cameraStats : &localStats);
    if (!didHit) return environmentRadiance(ray.direction);

    const DrawCall &draw = state.draws[(size_t)h.draw];
    RtShadeContext c = shadeContext(ray, h, depth);
    if (draw.surface.fn) {
        c.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
        draw.surface.fn(&c);
    }
    applyNormalMap(c, draw);
    c.Ng[0] = h.ng.x; c.Ng[1] = h.ng.y; c.Ng[2] = h.ng.z;
    Vec3 n = normalize(Vec3(c.N));
    if (lengthSquared(n) < 0.5f) n = h.ng;
    if (dot(n, h.ng) < 0) n = -n;
    if (dot(n, ray.direction) > 0) n = -n;
    n.store(c.N);

    const Vec3 kd(c.m.albedo), ks(c.m.specular), emission(c.m.emission);
    const float kt = std::max(0.0f, std::min(1.0f, c.m.transmission));
    const float metal = std::max(0.0f, std::min(1.0f, c.m.metallic));
    const float rough = std::max(0.0f, std::min(1.0f, c.m.roughness));
    const float ior = std::max(1.0001f, c.m.ior);
    const Vec3 V = normalize(-ray.direction);
    const float muO = std::max(0.0f, std::min(1.0f, dot(n, V)));
    const bool dielectric = kt > 0.0f;
    const bool inside = !h.frontFace;
    const float etaI = h.frontFace ? 1.0f : ior;
    const float etaT = h.frontFace ? ior : 1.0f;
    const float eta = etaI / etaT;
    const float sin2T = eta * eta * std::max(0.0f, 1.0f - muO * muO);
    const bool tir = sin2T >= 1.0f;
    const float Fd = dielectricFresnel(ior, muO, inside, tir);
    const int nLightSamples = std::max(1, options.lightSamples);
    const std::string samplerName = options.sampler.empty() ? state.sampler : options.sampler;
    const bool independent = samplerName == "independent";
    std::vector<Sample2> envSamples;
    if (state.environment >= 0) {
        envSamples.resize((size_t)nLightSamples);
        for (Sample2 &u : envSamples) u = sampler.next2D();
    }
    std::vector<Sample2> lightSamples(state.lights.size() * (size_t)nLightSamples);
    for (Sample2 &u : lightSamples) u = sampler.next2D();
    const Sample2 lobeSample = sampler.next2D();
    const Sample2 aoSample = sampler.next2D();

    Vec3 result(0.0f);
    const Vec3 pigment = kd * (1.0f - metal);
    const float phongN = std::max(1.0f, 2.0f / std::max(1.0e-12f, std::pow(rough * rough, 2.0f)) - 2.0f);
    const float cosHalf = std::pow(0.5f, 1.0f / phongN);
    const Vec3 R = normalize(reflect(ray.direction, n));

    auto remapGrid = [&](Sample2 u, int k) {
        if (nLightSamples > 1 && !independent) {
            int m, ng; gridOfCells(nLightSamples, m, ng);
            u.u = std::min(((float)(k % m) + u.u) / (float)m, 0x1.fffffep-1f);
            u.v = std::min(((float)(k / m) + u.v) / (float)ng, 0x1.fffffep-1f);
        }
        return u;
    };

    if (state.environment >= 0 && maxComponent(pigment) > 0.0f) {
        for (int k = 0; k < nLightSamples; ++k) {
            const EnvironmentSample es = sampleEnvironment(remapGrid(envSamples[(size_t)k], k));
            const float muI = dot(n, es.wi);
            RT_TRACE("  env wi=(%.8g %.8g %.8g) Le=(%.8g %.8g %.8g) pdf=%.8g N.L=%.8g\n",
                     es.wi.x, es.wi.y, es.wi.z, es.Le.x, es.Le.y, es.Le.z, es.pdf, muI);
            if (es.pdf <= 0 || dot(h.ng, es.wi) <= 0 || muI <= 0) continue;
            const Vec3 vis = shadowTransmission(h.p, h.ng, es.wi,
                                                std::numeric_limits<float>::infinity(), -1, ray.time);
            if (maxComponent(vis) <= 0) continue;
            const Vec3 coat = pigmentFactor(ks, rough, muO, muI, dielectric, ior, inside);
            result += (pigment * coat) * (es.Le * vis) *
                      (muI * (1.0f - kt) / (Pi * es.pdf * (float)nLightSamples));
        }
    }

    for (size_t li = 0; li < state.lights.size(); ++li) {
        const Light &light = state.lights[li];
        for (int k = 0; k < nLightSamples; ++k) {
            if (!light.emitter && k > 0) continue; /* dimensions were still drawn above */
            const Sample2 u = remapGrid(lightSamples[li * (size_t)nLightSamples + (size_t)k], k);
            LightSample ls;
            if (!sampleLight(light, h.p, u, depth, ls)) continue;
            const float muI = dot(n, ls.wi);
            if (dot(h.ng, ls.wi) <= 0 || muI <= 0) continue;
            Vec3 shadowDir = ls.wi;
            float reach = ls.tmax;
            if (std::isfinite(ls.tmax)) {
                const Vec3 shadowOrigin = h.p + h.ng * RayEpsilon;
                const Vec3 toTarget = ls.target - shadowOrigin;
                reach = length(toTarget) - RayEpsilon;
                if (reach <= 0) continue;
                shadowDir = toTarget / length(toTarget);
            }
            const Vec3 visibility = shadowTransmission(h.p, h.ng, shadowDir, reach, -1, ray.time);
            if (maxComponent(visibility) <= 0) continue;
            float weight = light.emitter ? 1.0f / (float)nLightSamples : 1.0f;
            if (light.emitter && !ls.delta) {
                if (ls.pdf <= 0) continue;
                weight /= ls.pdf;
            }
            const Vec3 coat = pigmentFactor(ks, rough, muO, muI, dielectric, ior, inside);
            result += (pigment * coat) * (ls.Le * visibility) *
                      (muI * (1.0f - kt) * weight / Pi);

            if (rough > 0 && maxComponent(ks) > 0 && lightCosAngularRadius(light, h.p) >= cosHalf) {
                const float cosR = std::max(0.0f, dot(R, ls.wi));
                const float D = phongLobePdf(cosR, phongN);
                if (D > 0) {
                    Vec3 F;
                    if (dielectric) {
                        F = ks * Fd;
                    } else {
                        const Vec3 H = normalize(V + ls.wi);
                        F = fresnelSchlick(ks, std::max(0.0f, dot(V, H)));
                    }
                    result += F * ls.Le * visibility *
                              (D * causticFactor(light, origin) * weight);
                }
            }
        }
    }

    Vec3 ambientVisibility(1.0f);
    const Vec3 ambientBase = pigment * pigmentAmbientFactor(ks, rough, muO, dielectric, ior, inside) *
                             Vec3(state.ambient) * (1.0f - kt);
    if (state.aoDistance > 0 && maxComponent(ambientBase) > 0) {
        const Vec3 local = sampleCosineHemisphere(aoSample);
        const Vec3 aoDir = toWorld(local, n);
        Hit blocker;
        const Ray aoRay{h.p + h.ng * RayEpsilon, aoDir, ray.time};
        if (intersectScene(aoRay, RayEpsilon, state.aoDistance, -1, blocker, nullptr, true))
            ambientVisibility = Vec3(0.0f);
    }
    result += ambientBase * ambientVisibility;

    if (depth < state.maxDepth) {
        if (dielectric) {
            if (rough <= 0.0f) {
                const Vec3 rd = normalize(reflect(ray.direction, n));
                LobeOrigin passed;
                const LobeOrigin *p = origin;
                if (origin) { passed = *origin; passed.bounced = true; p = &passed; }
                const Vec3 reflected = traceCook({h.p + h.ng * (dot(rd, h.ng) >= 0 ? RayEpsilon : -RayEpsilon), rd, ray.time},
                                                 depth + 1, sampler, p);
                result += (ks * Fd) * reflected;
                if (!tir) {
                    const Vec3 td = normalize(ray.direction * eta + n *
                        (eta * muO - std::sqrt(std::max(0.0f, 1.0f - sin2T))));
                    const Vec3 tint = dielectricBodyTint(kd);
                    const Vec3 transmitted = traceCook({h.p + h.ng * (dot(td, h.ng) >= 0 ? RayEpsilon : -RayEpsilon), td, ray.time},
                                                       depth + 1, sampler, p);
                    result += transmitted * tint * (kt * (1.0f - Fd) * eta * eta);
                }
            } else {
                const Vec3 rd = toWorld(samplePhongLobe(lobeSample, phongN), R);
                if (dot(n, rd) > 0) {
                    const LobeOrigin next = newLobeOrigin(origin, h.p, cosHalf);
                    result += (ks * Fd) * traceCook({h.p + h.ng * RayEpsilon, rd, ray.time}, depth + 1, sampler, &next);
                }
                if (!tir) {
                    const Vec3 td = normalize(ray.direction * eta + n *
                        (eta * muO - std::sqrt(std::max(0.0f, 1.0f - sin2T))));
                    const Vec3 wt = toWorld(samplePhongLobe(lobeSample, phongN), td);
                    if (dot(n, wt) < 0) {
                        LobeOrigin passed;
                        const LobeOrigin *p = origin;
                        if (origin) { passed = *origin; passed.bounced = true; p = &passed; }
                        const Vec3 transmitted = traceCook({h.p - h.ng * RayEpsilon, wt, ray.time}, depth + 1, sampler, p);
                        result += transmitted * dielectricBodyTint(kd) * (kt * (1.0f - Fd) * eta * eta);
                    }
                }
            }
        } else if (maxComponent(ks) > 0.0f) {
            if (rough <= 0.0f) {
                const Vec3 rd = normalize(reflect(ray.direction, n));
                const Vec3 F = fresnelSchlick(ks, muO);
                LobeOrigin passed;
                const LobeOrigin *p = origin;
                if (origin) { passed = *origin; passed.bounced = true; p = &passed; }
                result += F * traceCook({h.p + h.ng * (dot(rd, h.ng) >= 0 ? RayEpsilon : -RayEpsilon), rd, ray.time},
                                        depth + 1, sampler, p);
            } else {
                const Vec3 rd = toWorld(samplePhongLobe(lobeSample, phongN), R);
                if (dot(n, rd) > 0) {
                    const Vec3 H = normalize(V + rd);
                    const Vec3 F = fresnelSchlick(ks, std::max(0.0f, dot(V, H)));
                    const LobeOrigin next = newLobeOrigin(origin, h.p, cosHalf);
                    result += F * traceCook({h.p + h.ng * RayEpsilon, rd, ray.time}, depth + 1, sampler, &next);
                }
            }
        }
    }

    if (maxComponent(emission) > 0) {
        float weight = 1.0f;
        for (const Light &light : state.lights)
            if (light.emitter && light.draw == h.draw) { weight = emissionWeight(light, origin); break; }
        if (!h.frontFace && !draw.surface.fn) weight = 0;
        result += emission * weight;
    }
    return result;
}

float powerHeuristic(float pA, float pB)
{
    const double a = (double)pA * pA;
    const double b = (double)pB * pB;
    const double sum = a + b;
    return sum > 0.0 ? (float)(a / sum) : 0.0f;
}

int emitterForDraw(int draw)
{
    for (size_t i = 0; i < state.lights.size(); ++i)
        if (state.lights[i].emitter && state.lights[i].draw == draw)
            return (int)i;
    return -1;
}

struct PhotonCell {
    int x, y, z;
    bool operator==(const PhotonCell &b) const { return x == b.x && y == b.y && z == b.z; }
};

struct PhotonCellHash {
    size_t operator()(const PhotonCell &c) const
    {
        const size_t x = (size_t)(uint32_t)c.x * 73856093u;
        const size_t y = (size_t)(uint32_t)c.y * 19349663u;
        const size_t z = (size_t)(uint32_t)c.z * 83492791u;
        return x ^ y ^ z;
    }
};

struct CausticPhoton {
    Vec3 p, n, direction, power;
    int draw;
};

struct PhotonRng {
    uint64_t state;
    explicit PhotonRng(uint64_t seed) : state(seed ? seed : 1) {}
    uint32_t next()
    {
        state ^= state >> 12; state ^= state << 25; state ^= state >> 27;
        return (uint32_t)((state * 2685821657736338717ULL) >> 32);
    }
    float uniform() { return (float)(next() >> 8) * (1.0f / 16777216.0f); }
    Sample2 next2D() { return {uniform(), uniform()}; }
};

struct CausticPhotonMap {
    static constexpr float radius = 0.22f;
    std::unordered_map<PhotonCell, std::vector<CausticPhoton>, PhotonCellHash> cells;
    size_t count = 0;

    PhotonCell cell(const Vec3 &p) const
    {
        return {(int)std::floor(p.x / radius), (int)std::floor(p.y / radius),
                (int)std::floor(p.z / radius)};
    }

    void add(const CausticPhoton &p)
    {
        cells[cell(p.p)].push_back(p);
        ++count;
    }

    Vec3 gather(const Vec3 &p, const Vec3 &n, int draw, const Vec3 &wo, const Bsdf &bsdf) const
    {
        const PhotonCell c = cell(p);
        Vec3 result(0.0f);
        const float r2 = radius * radius;
        for (int z = -1; z <= 1; ++z) for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
            const auto it = cells.find({c.x + x, c.y + y, c.z + z});
            if (it == cells.end()) continue;
            for (const CausticPhoton &photon : it->second) {
                if (photon.draw != draw || lengthSquared(photon.p - p) > r2 || dot(n, photon.n) < 0.5f)
                    continue;
                const Vec3 wi = -photon.direction;
                const float cosine = dot(n, wi);
                if (cosine <= 0.0f) continue;
                const Vec3 f = bsdf.eval(wo, wi);
                result += f * photon.power * (cosine / (Pi * r2));
            }
        }
        return result;
    }
};

CausticPhotonMap causticPhotons;

Vec3 cosineDirection(const Vec3 &n, Sample2 u)
{
    const Vec3 local = sampleCosineHemisphere(u);
    Vec3 tangent, bitangent;
    orthonormalBasis(n, tangent, bitangent);
    return normalize(tangent * local.x + bitangent * local.y + n * local.z);
}

bool sampleEmitterPoint(const Light &light, PhotonRng &rng, Vec3 &p, Vec3 &n)
{
    if (light.sphereEmitter && light.radius > 0.0f) {
        const Vec3 local = sampleUniformSphere(rng.next2D());
        n = normalize(local);
        p = light.center + n * light.radius;
        return true;
    }
    if (light.mesh < 0 || light.triangles.empty() || !(light.area > 0.0f))
        return false;
    const float a = rng.uniform() * light.area;
    size_t k = (size_t)(std::upper_bound(light.areaCdf.begin(), light.areaCdf.end(), a) - light.areaCdf.begin());
    k = std::min(k, light.areaCdf.size() - 1);
    const float lo = k ? light.areaCdf[k - 1] : 0.0f;
    const float share = light.areaCdf[k] - lo;
    const Sample2 su{share > 0.0f ? std::min((a - lo) / share, 0x1.fffffep-1f) : 0.0f, rng.uniform()};
    const Vec3 bary = sampleUniformTriangle(su);
    const Triangle &tri = state.triangles[(size_t)light.triangles[k]];
    const Instance *instance = light.instance >= 0 ? &state.instances[(size_t)light.instance] : nullptr;
    const Vec3 p0 = instance ? instance->toWorld.point(tri.p0) : tri.p0;
    const Vec3 e1 = instance ? instance->toWorld.vector(tri.e1) : tri.e1;
    const Vec3 e2 = instance ? instance->toWorld.vector(tri.e2) : tri.e2;
    p = p0 + e1 * bary.y + e2 * bary.z;
    n = normalize(cross(e1, e2));
    return lengthSquared(n) > 0.5f;
}

void buildCausticPhotonMap()
{
    causticPhotons.cells.clear();
    causticPhotons.count = 0;
    constexpr int photonsPerLight = 120000;
    Bounds sceneBounds;
    for (const PrimitiveRef &primitive : state.primitives)
        sceneBounds.add(primitive.bounds);
    const Vec3 sourceCenter = sceneBounds.centroid();
    const float sourceRadius = std::max(1.0f, 0.5f * length(sceneBounds.extent()));
    const size_t sourceCount = state.lights.size() + (hasSkyLight() ? 1u : 0u);
    for (size_t lightIndex = 0; lightIndex < sourceCount; ++lightIndex) {
        const bool environmentSource = lightIndex == state.lights.size();
        const Light *light = environmentSource ? nullptr : &state.lights[lightIndex];
        if (light && light->emitter && !light->sphereEmitter && (light->mesh < 0 || light->triangles.empty()))
            continue;
        for (int i = 0; i < photonsPerLight; ++i) {
            PhotonRng rng(0x9e3779b97f4a7c15ULL ^ ((uint64_t)lightIndex << 48) ^ (uint64_t)(i + 1));
            Vec3 origin, direction, power;
            float sourceWeight = 1.0f;
            if (environmentSource) {
                EnvironmentSample es;
                if (state.environment >= 0) {
                    es = sampleEnvironment(rng.next2D());
                } else {
                    es.wi = sampleUniformSphere(rng.next2D());
                    es.Le = environmentRadiance(es.wi);
                    es.pdf = uniformSpherePdf();
                }
                if (!(es.pdf > 0.0f) || maxComponent(es.Le) <= 0.0f) continue;
                direction = -es.wi;
                Vec3 tangent, bitangent;
                orthonormalBasis(direction, tangent, bitangent);
                const Vec3 disk = sampleConcentricDisk(rng.next2D());
                origin = sourceCenter - direction * (sourceRadius + RayEpsilon) +
                         (tangent * disk.x + bitangent * disk.y) * sourceRadius;
                power = es.Le * (Pi * sourceRadius * sourceRadius /
                                 ((float)photonsPerLight * es.pdf));
            } else if (light->emitter) {
                Vec3 normal;
                if (!sampleEmitterPoint(*light, rng, origin, normal)) continue;
                direction = cosineDirection(normal, rng.next2D());
                origin += normal * RayEpsilon;
                power = light->emission * (Pi * light->area / (float)photonsPerLight);
            } else if (light->type == Light::Directional) {
                direction = normalize(light->direction);
                if (lengthSquared(direction) < 0.5f) continue;
                Vec3 tangent, bitangent;
                orthonormalBasis(direction, tangent, bitangent);
                const Vec3 disk = sampleConcentricDisk(rng.next2D());
                origin = sourceCenter - direction * (sourceRadius + RayEpsilon) +
                         (tangent * disk.x + bitangent * disk.y) * sourceRadius;
                power = light->intensity * (Pi * sourceRadius * sourceRadius / (float)photonsPerLight);
            } else {
                direction = sampleUniformSphere(rng.next2D());
                origin = light->position;
                power = light->intensity * (4.0f * Pi / (float)photonsPerLight);
                if (light->type == Light::Spot) {
                    const float cosAngle = dot(direction, normalize(light->direction));
                    if (cosAngle <= light->cosOuter) continue;
                    if (cosAngle < light->cosInner && light->cosInner > light->cosOuter)
                        sourceWeight = (cosAngle - light->cosOuter) / (light->cosInner - light->cosOuter);
                }
            }

            Vec3 beta = power * sourceWeight;
            Ray ray{origin, direction, 0.0f};
            bool hadDelta = false;
            for (int depth = 0; depth < state.maxDepth; ++depth) {
                Hit h;
                if (!intersectScene(ray, RayEpsilon, std::numeric_limits<float>::infinity(), depth, h))
                    break;
                if (depth == 0 && light && !light->emitter && light->type == Light::Spot && light->maxDistance > 0.0f) {
                    const float distance = length(h.p - light->position);
                    if (distance >= light->maxDistance) break;
                    beta *= std::max(0.0f, 1.0f - distance / light->maxDistance);
                }
                const DrawCall &draw = state.draws[(size_t)h.draw];
                RtShadeContext sc = shadeContext(ray, h, depth);
                if (draw.surface.fn) {
                    sc.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
                    draw.surface.fn(&sc);
                }
                applyNormalMap(sc, draw);
                sc.Ng[0] = h.ng.x; sc.Ng[1] = h.ng.y; sc.Ng[2] = h.ng.z;
                Vec3 n = normalize(Vec3(sc.N));
                if (lengthSquared(n) < 0.5f) n = h.ng;
                if (dot(n, h.ng) < 0.0f) n = -n;
                if (dot(n, ray.direction) > 0.0f) n = -n;
                n.store(sc.N);

                if (maxComponent(Vec3(sc.m.emission)) > 0.0f)
                    break;
                const Bsdf bsdf(sc.m, n, h.ng, Vec3(sc.dPdu), h.frontFace);
                const Vec3 albedo(sc.m.albedo);
                const bool hasPigment = maxComponent(albedo) > 0.0f && sc.m.metallic < 1.0f &&
                                        sc.m.transmission < 1.0f;
                if (bsdf.hasNonDelta()) {
                    if (hadDelta && hasPigment)
                        causticPhotons.add({h.p, n, ray.direction, beta, h.draw});
                    break;
                }
                const Vec3 wo = normalize(-ray.direction);
                BsdfSample bs;
                if (!bsdf.sample(wo, rng.uniform(), rng.next2D(), bs) || !bs.delta || !(bs.pdf > 0.0f))
                    break;
                const float cosine = std::fabs(dot(n, bs.wi));
                if (!(cosine > 0.0f)) break;
                beta *= bs.f * (cosine / bs.pdf);
                if (maxComponent(beta) <= 0.0f) break;
                hadDelta = true;
                if (depth >= 2) {
                    const float survive = std::min(1.0f, maxComponent(beta));
                    if (!(survive > 0.0f) || rng.uniform() >= survive) break;
                    beta /= survive;
                }
                const float side = dot(h.ng, bs.wi) >= 0.0f ? 1.0f : -1.0f;
                ray = {h.p + h.ng * (side * RayEpsilon), normalize(bs.wi), 0.0f};
            }
        }
    }
    std::printf("Jensen caustic map: %zu photons, radius=%.3f\n", causticPhotons.count,
                CausticPhotonMap::radius);
}

/* The denoiser's guides (Final Project, step 3): the albedo and shading
 * normal of the camera ray's hit, after its surface shader. */
struct FirstHit {
    bool hit = false;
    float albedo[3] = {0, 0, 0};
    float normal[3] = {0, 0, 0};
};

/* Fog (finalFog, extension sheet 11) ----------------------------------- */

/* The Henyey-Greenstein phase function, per steradian, of the angle
 * between the direction the light travels before (the camera ray's) and
 * after (toward the eye, so here: from the point toward the light, wi,
 * against the ray's direction d). cosTheta = d . wi: with g > 0 the fog
 * scatters forward, brightest when the camera looks toward the light. */
float henyeyGreenstein(float cosTheta, float g)
{
    const float denom = 1.0f + g * g - 2.0f * g * cosTheta;
    return (1.0f - g * g) / (4.0f * Pi * denom * std::sqrt(denom));
}

/* exp(-sigmaT d) along a light sample's shadow ray from P: 0 toward a
 * light at no finite distance (the sky, a directional light), whose ray
 * crosses fog without end. */
float fogTransmittance(const Vec3 &P, const LightSample &ls, float sigmaT)
{
    if (!std::isfinite(ls.tmax))
        return 0.0f;
    return std::exp(-sigmaT * length(ls.target - P));
}

/* The light that the camera ray scatters toward the camera at the distance
 * t, by one light sample there: the phase function in place of the BSDF,
 * times the albedo sigmaS / sigmaT of the fog (the chance of scattering
 * cancels the transmittance up to t and sigmaT). The path ends here; light
 * that scatters more than once is left out. The point has no BSDF sample,
 * so the light sample takes the whole weight. */
Vec3 fogSingleScatter(const Ray &ray, float t, Sampler &sampler, int depth, size_t lightCount, float pickPdf,
                      float sigmaT)
{
    /* the first vertex's numbers, in their usual order */
    const float uLight = sampler.next1D();
    const Sample2 uLightPoint = sampler.next2D();
    if (lightCount == 0 || state.fogSigmaS <= 0.0f)
        return Vec3(0.0f);
    const size_t selected = std::min((size_t)(uLight * (float)lightCount), lightCount - 1);
    if (selected >= state.lights.size())
        return Vec3(0.0f); /* the sky: no finite distance, no light through the fog */
    const Light &light = state.lights[selected];
    const Vec3 P = ray.origin + ray.direction * t;
    LightSample ls;
    if (!sampleLight(light, P, uLightPoint, depth, ls) || !(ls.pdf > 0.0f))
        return Vec3(0.0f);
    const float fogT = fogTransmittance(P, ls, sigmaT);
    if (!(fogT > 0.0f))
        return Vec3(0.0f);
    const int targetDraw = light.sphereEmitter ? light.draw : -1;
    if (shadowedToTarget(P, Vec3(0.0f), ls.target, ray.time, targetDraw))
        return Vec3(0.0f);
    const float phase = henyeyGreenstein(dot(normalize(ray.direction), ls.wi), state.fogG);
    return ls.Le * (phase * (state.fogSigmaS / sigmaT) * fogT / (pickPdf * ls.pdf));
}

Vec3 traceKajiya(const Ray &cameraRay, Sampler &sampler, QueryStats *cameraStats = nullptr,
                 FirstHit *firstHit = nullptr)
{
    Vec3 radiance(0.0f), beta(1.0f);
    Ray ray = cameraRay;
    bool previousDelta = true;
    bool havePreviousVertex = false;
    bool hadNonDeltaVertex = false;
    Vec3 previousPoint;
    float previousPdf = 0.0f;

    const bool skyLight = hasSkyLight();
    const size_t lightCount = state.lights.size() + (skyLight ? 1u : 0u);
    const float pickPdf = lightCount ? 1.0f / (float)lightCount : 0.0f;
    const std::string &strategy = options.isStrategy;

    /* Fog (finalFog, extension sheet 11): single scattering on the camera
     * ray. Its free-flight distance takes one number of its own, drawn
     * before the first vertex and only in fog, so that the seven numbers
     * of each vertex keep their meaning and a scene without fog renders
     * as before. */
    const float sigmaT = state.fogSigmaA + state.fogSigmaS;
    const bool fog = sigmaT > 0.0f;
    const float uFog = fog ? sampler.next1D() : 0.0f;

    for (int depth = 0;; ++depth) {
        Hit h;
        QueryStats localStats;
        QueryStats *stats = depth == 0 && cameraStats ? cameraStats : &localStats;
        const bool hitSurface =
            intersectScene(ray, RayEpsilon, std::numeric_limits<float>::infinity(), depth, h, stats);
        if (fog && depth == 0) {
            /* t = -ln(1 - xi) / sigmaT: nearer than the surface (or with no
             * surface at all), the camera ray scatters in the fog there. */
            const float tScatter = -std::log(1.0f - uFog) / sigmaT;
            if (!hitSurface || tScatter < h.t) {
                radiance += beta * fogSingleScatter(ray, tScatter, sampler, depth, lightCount, pickPdf, sigmaT);
                break;
            }
            /* Otherwise the ray reaches the surface; the chance of that,
             * exp(-sigmaT t), cancels the transmittance of the segment. */
        } else if (fog) {
            /* A ray after the first surface does not scatter: it is dimmed
             * by the fog it crosses, all of its light when it leaves the
             * scene (fog without end). */
            if (!hitSurface)
                break;
            beta *= std::exp(-sigmaT * h.t);
        }
        if (!hitSurface) {
            const Vec3 Le = environmentRadiance(ray.direction);
            float weight = 1.0f;
            if (options.integrator == "jensen" && skyLight && hadNonDeltaVertex &&
                havePreviousVertex && previousDelta)
                weight = 0.0f;
            if (skyLight && havePreviousVertex && !previousDelta) {
                if (strategy == "light") {
                    weight = 0.0f;
                } else if (strategy == "mis") {
                    weight = powerHeuristic(previousPdf, pickPdf * skyPdf(ray.direction));
                }
            }
            radiance += beta * Le * weight;
            break;
        }

        const DrawCall &draw = state.draws[(size_t)h.draw];
        RtShadeContext c = shadeContext(ray, h, depth);
        if (draw.surface.fn) {
            c.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
            draw.surface.fn(&c);
        }
        applyNormalMap(c, draw);
        c.Ng[0] = h.ng.x; c.Ng[1] = h.ng.y; c.Ng[2] = h.ng.z;
        Vec3 n = normalize(Vec3(c.N));
        if (lengthSquared(n) < 0.5f) n = h.ng;
        if (dot(n, h.ng) < 0.0f) n = -n;
        if (dot(n, ray.direction) > 0.0f) n = -n;
        n.store(c.N);
        if (depth == 0 && firstHit) {
            firstHit->hit = true;
            std::memcpy(firstHit->albedo, c.m.albedo, sizeof firstHit->albedo);
            std::memcpy(firstHit->normal, c.N, sizeof firstHit->normal);
        }

        Vec3 Le(c.m.emission);
        if (!h.frontFace && !draw.surface.fn)
            Le = Vec3(0.0f);
        const int emitterIndex = emitterForDraw(h.draw);
        float emissionWeight = 1.0f;
        if (options.integrator == "jensen" && emitterIndex >= 0 && hadNonDeltaVertex &&
            havePreviousVertex && previousDelta)
            emissionWeight = 0.0f; /* those caustic paths are represented by the photon map */
        if (emitterIndex >= 0 && havePreviousVertex && !previousDelta) {
            if (strategy == "light") {
                emissionWeight = 0.0f;
            } else if (strategy == "mis") {
                const float pLight = pickPdf * lightPdf(state.lights[(size_t)emitterIndex], previousPoint,
                                                        normalize(ray.direction), h);
                emissionWeight = powerHeuristic(previousPdf, pLight);
            }
        }
        radiance += beta * Le * emissionWeight;

        if (depth >= state.maxDepth)
            break;

        /* Every nonterminal vertex consumes seven dimensions in this order,
         * regardless of which strategy or BSDF lobes use them. */
        const float uLight = sampler.next1D();
        const Sample2 uLightPoint = sampler.next2D();
        const float uLobe = sampler.next1D();
        const Sample2 uDirection = sampler.next2D();
        const float uRoulette = sampler.next1D();

        const Vec3 wo = normalize(-ray.direction);
        const Bsdf bsdf(c.m, n, h.ng, Vec3(c.dPdu), h.frontFace);

        if (options.integrator == "jensen")
            radiance += beta * causticPhotons.gather(h.p, n, h.draw, wo, bsdf);

        if (strategy != "bsdf" && bsdf.hasNonDelta() && lightCount > 0) {
            const size_t selected = std::min((size_t)(uLight * (float)lightCount), lightCount - 1);
            LightSample ls;
            bool sampled = false;
            float sampledPdf = 0.0f;
            if (selected < state.lights.size()) {
                sampled = sampleLight(state.lights[selected], h.p, uLightPoint, depth, ls);
                sampledPdf = ls.pdf;
            } else {
                EnvironmentSample es;
                if (state.environment >= 0 && options.envSampling != "uniform") {
                    es = sampleEnvironment(uLightPoint);
                } else {
                    es.wi = sampleUniformSphere(uLightPoint);
                    es.Le = environmentRadiance(es.wi);
                    es.pdf = uniformSpherePdf();
                }
                ls.wi = es.wi;
                ls.Le = es.Le;
                ls.pdf = es.pdf;
                ls.tmax = std::numeric_limits<float>::infinity();
                ls.delta = false;
                sampled = es.pdf > 0.0f;
                sampledPdf = es.pdf;
            }

            if (sampled && sampledPdf > 0.0f) {
                const Vec3 f = bsdf.eval(wo, ls.wi);
                const float cosine = std::fabs(dot(n, ls.wi));
                if (maxComponent(f) > 0.0f && cosine > 0.0f) {
                    const int targetDraw = selected < state.lights.size() &&
                                                   state.lights[selected].sphereEmitter
                        ? state.lights[selected].draw : -1;
                    const bool blocked = std::isfinite(ls.tmax)
                        ? shadowedToTarget(h.p, h.ng, ls.target, ray.time, targetDraw)
                        : shadowed(h.p, h.ng, ls.wi, ls.tmax, -1, ray.time);
                    if (!blocked) {
                        float weight = 1.0f;
                        if (strategy == "mis" && !ls.delta) {
                            const float pBsdf = bsdf.pdf(wo, ls.wi);
                            weight = powerHeuristic(pickPdf * sampledPdf, pBsdf);
                        }
                        /* the fog's transmittance along the shadow ray */
                        const float fogT = fog ? fogTransmittance(h.p, ls, sigmaT) : 1.0f;
                        radiance += beta * f * ls.Le * (cosine * weight * fogT / (pickPdf * sampledPdf));
                    }
                }
            }
        }

        BsdfSample bs;
        if (!bsdf.sample(wo, uLobe, uDirection, bs) || !(bs.pdf > 0.0f))
            break;
        const float cosine = std::fabs(dot(n, bs.wi));
        if (!(cosine > 0.0f))
            break;
        beta *= bs.f * (cosine / bs.pdf);
        if (!(maxComponent(beta) > 0.0f))
            break;

        if (depth >= 2) {
            const float q = std::min(1.0f, std::max(0.0f, maxComponent(beta)));
            if (!(q > 0.0f) || uRoulette >= q)
                break;
            beta /= q;
        }

        previousPoint = h.p;
        previousPdf = bs.pdf;
        havePreviousVertex = true;
        previousDelta = bs.delta;
        hadNonDeltaVertex = hadNonDeltaVertex || !bs.delta;
        const float side = dot(h.ng, bs.wi) > 0.0f ? 1.0f : -1.0f;
        ray = {h.p + h.ng * (side * RayEpsilon), normalize(bs.wi), ray.time};
    }
    return radiance;
}

Vec3 traceRadiance(const Ray &ray, int depth, QueryStats *cameraStats = nullptr)
{
    Hit h;
    QueryStats localStats;
    QueryStats *stats = cameraStats ? cameraStats : &localStats;
    const bool hit = intersectScene(ray, 1.0e-4f, std::numeric_limits<float>::infinity(), depth, h, stats);
    if (!hit) {
        const Vec3 miss = environmentRadiance(ray.direction);
        RT_TRACE("  miss\n");
        return miss;
    }

    RtShadeContext c = shadeContext(ray, h, depth);
    const DrawCall &draw = state.draws[(size_t)h.draw];
    if (draw.surface.fn) {
        c.params = draw.surface.params.empty() ? nullptr : draw.surface.params.data();
        draw.surface.fn(&c);
    }
    applyNormalMap(c, draw);
    c.Ng[0] = h.ng.x;
    c.Ng[1] = h.ng.y;
    c.Ng[2] = h.ng.z;
    Vec3 n = normalize(Vec3(c.N));
    if (lengthSquared(n) < 0.5f)
        n = h.ng;
    if (dot(n, h.ng) < 0)
        n = -n;
    if (dot(n, ray.direction) > 0)
        n = -n;
    n.store(c.N);

    const Vec3 albedo(c.m.albedo), specular(c.m.specular);
    const Vec3 emission(c.m.emission);
    RT_TRACE("  hit t=%.8g P=(%.8g %.8g %.8g) Ng=(%.8g %.8g %.8g) N=(%.8g %.8g %.8g) uv=(%.8g %.8g)\n",
             h.t, h.p.x, h.p.y, h.p.z, h.ng.x, h.ng.y, h.ng.z, n.x, n.y, n.z, h.u, h.v);
    RT_TRACE("  material kd=(%.8g %.8g %.8g) ks=(%.8g %.8g %.8g) roughness=%.8g transmission=%.8g ior=%.8g\n",
             albedo.x, albedo.y, albedo.z, specular.x, specular.y, specular.z, c.m.roughness, c.m.transmission, c.m.ior);

    /* A drawn emitter is one-sided; a shader may also supply radiance at
     * the hit (such as the water's glow), including on an interior face. */
    Vec3 result = (!h.frontFace && !draw.surface.fn) ? Vec3(0.0f) : emission;
    const Vec3 view = normalize(-ray.direction);
    const float ambient[3] = {state.ambient[0], state.ambient[1], state.ambient[2]};
    const float trans = std::max(0.0f, std::min(1.0f, c.m.transmission));
    result += albedo * Vec3(ambient) * (1.0f - trans);
    int visibleLights = 0;
    for (size_t li = 0; li < state.lights.size(); ++li) {
        const Light &light = state.lights[li];
        Vec3 L;
        Vec3 irradiance = light.intensity;
        float maxT = std::numeric_limits<float>::infinity();
        float attenuation = 1.0f;
        if (light.type == Light::Directional) {
            L = normalize(-light.direction);
        } else {
            Vec3 toLight = light.position - h.p;
            const float dist2 = lengthSquared(toLight);
            const float dist = std::sqrt(dist2);
            if (dist <= 1.0e-6f)
                continue;
            L = toLight / dist;
            maxT = dist - 2.0e-4f;
            irradiance /= std::max(dist2, 1.0e-12f);
            if (light.type == Light::Spot) {
                const float cosAngle = dot(-L, light.direction);
                if (cosAngle <= light.cosOuter)
                    continue;
                if (cosAngle < light.cosInner && light.cosInner > light.cosOuter)
                    attenuation *= (cosAngle - light.cosOuter) / (light.cosInner - light.cosOuter);
                if (light.maxDistance > 0) {
                    if (dist >= light.maxDistance)
                        continue;
                    attenuation *= std::max(0.0f, 1.0f - dist / light.maxDistance);
                }
            }
            if (light.areaStandin) {
                const float emitCos = dot(light.direction, -L);
                if (emitCos <= 0)
                    continue;
                attenuation *= emitCos;
            }
        }
        const Vec3 visibility = shadowTransmission(h.p, h.ng, L, maxT, light.draw);
        const bool blocked = maxComponent(visibility) <= 0;
        if (!blocked)
            ++visibleLights;
        RT_TRACE("  light %zu %s visible=%d\n", li, light.type == Light::Directional ? "directional" :
                 light.type == Light::Spot ? "spot" : "point", blocked ? 0 : 1);
        if (blocked)
            continue;
        const float nl = std::max(0.0f, dot(n, L));
        if (nl <= 0)
            continue;
        irradiance *= visibility * attenuation;
        RT_TRACE("    L=(%.8g %.8g %.8g) E=(%.8g %.8g %.8g) N.L=%.8g\n", L.x, L.y, L.z,
                 irradiance.x, irradiance.y, irradiance.z, nl);
        result += albedo * irradiance * (nl * (1.0f - trans) / 3.14159265358979323846f);
        const float rough = std::max(0.0f, std::min(1.0f, c.m.roughness));
        const float alpha = std::max(0.05f, rough * rough);
        const float phongExponent = std::max(0.0f, 2.0f / (alpha * alpha) - 2.0f);
        const Vec3 reflectedLight = normalize(reflect(-L, n));
        const float rv = std::max(0.0f, dot(reflectedLight, view));
        if (rv > 0 && maxComponent(specular) > 0) {
            result += specular * irradiance * std::pow(rv, phongExponent);
        }
    }

    if (depth < state.maxDepth) {
        const float trans = std::max(0.0f, std::min(1.0f, c.m.transmission));
        const float ior = std::max(1.0001f, c.m.ior);
        const float cosTheta = std::max(0.0f, std::min(1.0f, -dot(ray.direction, n)));
        const float f0Scalar = (ior - 1.0f) / (ior + 1.0f);
        const float f0 = f0Scalar * f0Scalar;
        const float fresnel = f0 + (1.0f - f0) * std::pow(1.0f - cosTheta, 5.0f);
        const float etaI = h.frontFace ? 1.0f : ior;
        const float etaT = h.frontFace ? ior : 1.0f;
        const float eta = etaI / etaT;
        const float sin2T = eta * eta * std::max(0.0f, 1.0f - cosTheta * cosTheta);
        const bool tir = sin2T >= 1.0f;

        const float rough = std::max(0.0f, std::min(1.0f, c.m.roughness));
        const float alpha = rough * rough;
        const float mirrorSurvival = alpha < 0.15f ? 1.0f - alpha / 0.15f : 0.0f;
        /* For glass, Fresnel splits the specular reflection from the
         * transmitted ray; transmission does not add a second mirror term. */
        const Vec3 reflectionWeight = trans > 0 ? specular * (tir ? 1.0f : fresnel)
                                                 : specular * mirrorSurvival;
        if (maxComponent(reflectionWeight) > 0) {
            const Vec3 rd = normalize(reflect(ray.direction, n));
            const float side = dot(rd, h.ng) >= 0 ? 1.0f : -1.0f;
            const Vec3 reflected = traceRadiance({h.p + h.ng * (side * 1.0e-4f), rd}, depth + 1);
            result += reflectionWeight * reflected;
            RT_TRACE("  reflect d=%d dir=(%.8g %.8g %.8g)\n", depth + 1, rd.x, rd.y, rd.z);
        }
        if (trans > 0 && !tir) {
            const Vec3 td = normalize(ray.direction * eta + n * (eta * cosTheta - std::sqrt(std::max(0.0f, 1.0f - sin2T))));
            const float side = dot(td, h.ng) >= 0 ? 1.0f : -1.0f;
            const Vec3 refracted = traceRadiance({h.p + h.ng * (side * 1.0e-4f), td}, depth + 1);
            result += refracted * (trans * (1.0f - fresnel));
            RT_TRACE("  refract d=%d dir=(%.8g %.8g %.8g)\n", depth + 1, td.x, td.y, td.z);
        }
    }
    RT_TRACE("  value=(%.8g %.8g %.8g)\n", result.x, result.y, result.z);
    (void)visibleLights;
    return result;
}

Ray cameraRay(float rasterX, float rasterY, int width, int height, float time = 0.0f)
{
    const CameraKey camera = cameraAt(time);
    const Vec3 eye = camera.eye, look = camera.lookat, upHint = camera.up;
    const Vec3 forward = normalize(look - eye);
    Vec3 right = normalize(cross(forward, upHint));
    if (lengthSquared(right) < 1.0e-20f)
        right = Vec3(1, 0, 0);
    const Vec3 up = normalize(cross(right, forward));
    const float aspect = (float)width / (float)height;
    const float halfHeight = std::tan(camera.fovy * 0.5f * 3.14159265358979323846f / 180.0f);
    const float sx = (2.0f * rasterX / width - 1.0f) * aspect * halfHeight;
    const float sy = (1.0f - 2.0f * rasterY / height) * halfHeight;
    return {eye, normalize(forward + right * sx + up * sy), time};
}

Ray cameraRayLens(float rasterX, float rasterY, int width, int height, Sample2 lens, float radius, float time = 0.0f)
{
    const Ray pinhole = cameraRay(rasterX, rasterY, width, height, time);
    if (!(radius > 0.0f)) return pinhole;
    const CameraKey camera = cameraAt(time);
    const Vec3 eye = camera.eye, forward = normalize(camera.lookat - eye);
    Vec3 right = normalize(cross(forward, camera.up));
    if (lengthSquared(right) < 1.0e-20f) right = Vec3(1, 0, 0);
    const Vec3 up = normalize(cross(right, forward));
    const float denom = dot(pinhole.direction, forward);
    if (std::fabs(denom) < 1.0e-8f) return pinhole;
    const Vec3 focus = eye + pinhole.direction * (state.focusDistance / denom);
    const Vec3 disk = sampleConcentricDisk(lens);
    const Vec3 origin = eye + (right * disk.x + up * disk.y) * radius;
    return {origin, normalize(focus - origin)};
}

void writeAov(const std::string &name, const Ray &ray, const Hit &h, const RtShadeContext *context,
              int cost, int unblocked, int lights, float rgb[3])
{
    if (name == "raydir") {
        const Vec3 d = normalize(ray.direction);
        rgb[0] = 0.5f * d.x + 0.5f;
        rgb[1] = 0.5f * d.y + 0.5f;
        rgb[2] = 0.5f * d.z + 0.5f;
    } else if (name == "cost") {
        aovCostColor(cost, rgb);
    } else if (name == "shadow") {
        aovShadowColor(unblocked, lights, rgb);
    } else if (h.draw < 0) {
        rgb[0] = rgb[1] = rgb[2] = 0;
    } else if (name == "depth") {
        aovDepthColor(h.t, rgb);
    } else if (name == "uv") {
        aovUvColor(h.u, h.v, rgb);
    } else if (name == "ng") {
        const float n[3] = {h.ng.x, h.ng.y, h.ng.z};
        aovNormalColor(n, rgb);
    } else if (name == "normal") {
        const float n[3] = {context ? context->N[0] : h.n.x, context ? context->N[1] : h.n.y,
                            context ? context->N[2] : h.n.z};
        aovNormalColor(n, rgb);
    } else if (name == "albedo") {
        const float *a = context ? context->m.albedo : state.draws[(size_t)h.draw].material.albedo;
        rgb[0] = a[0]; rgb[1] = a[1]; rgb[2] = a[2];
    }
}

int shadowVisibility(const Hit &h, float time = 0.0f)
{
    if (h.draw < 0)
        return 0;
    int visible = 0;
    for (const Light &light : state.lights) {
        Vec3 L;
        float maxT = std::numeric_limits<float>::infinity();
        if (light.type == Light::Directional) {
            L = normalize(-light.direction);
        } else {
            const Vec3 toLight = light.position - h.p;
            const float dist = length(toLight);
            if (dist <= 1.0e-6f)
                continue;
            L = toLight / dist;
            maxT = dist - 2.0e-4f;
            if (light.type == Light::Spot) {
                const float cone = dot(-L, light.direction);
                if (cone <= light.cosOuter || (light.maxDistance > 0 && dist >= light.maxDistance))
                    continue;
            }
            if (light.areaStandin && dot(light.direction, -L) <= 0)
                continue;
        }
        if (!shadowed(h.p, h.ng, L, maxT, light.draw, time))
            ++visible;
    }
    return visible;
}

} // namespace

/* session, options ------------------------------------------------------ */

/* Start a session and reset everything to these defaults:
 * 640 x 480, 1 spp, max depth 8, no ambient, a black background and no
 * environment, the camera at the origin looking down -z with +y up and
 * fovy 45, a pinhole, the independent sampler, no ambient occlusion, the
 * default material, no shaders, the CTM the identity with an empty stack.
 * rtEnd frees the textures and the geometry. */
RtVoid rtBegin(void)
{
    state = State();
    state.material = defaultMaterial();
    ctmReset();
    texturesClear();
}

RtVoid rtEnd(void)
{
    state = State();
    state.material = defaultMaterial();
    texturesClear();
}

/* The image size in pixels (--width and --height override it). */
RtVoid rtFormat(RtInt xres, RtInt yres)
{
    state.xres = std::max(1, xres);
    state.yres = std::max(1, yres);
}

/* The output name without extension: rtWorldEnd writes
 * renders/<integrator>/<name>.png, plus the .pfm with --pfm (imagePath in
 * cmdline.cpp; --out replaces the whole path). */
RtVoid rtDisplay(const char *name) { state.display = name ? name : "out"; }

/* The scene's own arguments: the numbers after its name on the command
 * line (cmdline.cpp), or the default where none was given. */
RtFloat rtSceneArg(RtInt index, RtFloat defaultValue)
{
    return index >= 0 && (size_t)index < options.sceneArgs.size() ? options.sceneArgs[(size_t)index] : defaultValue;
}

/* The PNG's look: stored here, applied by writeImage (image.cpp, given
 * complete); --tonemap and --exposure override it. */
RtVoid rtTonemap(const char *op, RtFloat exposure)
{
    state.tonemap = op ? op : "none";
    state.exposure = exposure;
}

RtVoid rtColorGrade(RtColor tint, RtFloat vignette)
{
    if (tint)
        std::memcpy(state.colorTint, tint, sizeof state.colorTint);
    else
        state.colorTint[0] = state.colorTint[1] = state.colorTint[2] = 1.0f;
    state.vignette = vignette;
}

/* Samples per pixel. whitted renders one whatever it says; cook and
 * kajiya (HW3, HW4) use it. */
RtVoid rtPixelSamples(RtInt spp) { state.spp = std::max(1, spp); }

/* The deepest secondary ray: a ray at depth d spawns children only if
 * d < maxDepth (Whitted Illumination handout). */
RtVoid rtMaxDepth(RtInt depth) { state.maxDepth = std::max(0, depth); }

/* The ambient term: ka * albedo at every lit point (Whitted Illumination
 * handout); cook scales it by occlusion, kajiya ignores it. */
RtVoid rtAmbient(RtColor ka) { std::memcpy(state.ambient, ka, sizeof state.ambient); }

/* The radiance a ray that leaves the scene returns, at any depth, when no
 * environment map is set. */
RtVoid rtBackground(RtColor radiance) { std::memcpy(state.background, radiance, sizeof state.background); }

/* A latitude-longitude map in place of the background (Workflow, step 13):
 * loaded now as a texture (PFM or HDR, linear; an 8-bit image is decoded
 * from sRGB), looked up at render time by the direction turned by -rotateY
 * about +y (the map turns by +rotateY, as rtRotate turns a textured
 * sphere), at the sphere's u and v of that direction. NULL removes it; a
 * file that does not load leaves the background showing. */
RtVoid rtEnvironment(const char *file, RtFloat scale, RtFloat rotateY)
{
    state.environment = file && *file ? rtMakeTexture(file, 1) : -1;
    state.environmentScale = scale;
    state.environmentRotateY = rotateY;
}

/* The camera in the world: eye, look-at, up and the full vertical field of
 * view in degrees (Viewing Geometry handout); the CTM does not apply. Stored
 * here; rtWorldEnd builds the camera's frame from it (Workflow, step 5).
 * ([HW3, extra credit]: inside a motion block the call keys the camera at the block's
 * time, ctmMotionTime(); store that too. A renderer with motion blur
 * reads it; nothing does until then.) */
RtVoid rtCamera(RtPoint eye, RtPoint lookat, RtVector up, RtFloat fovy)
{
    std::memcpy(state.eye, eye, sizeof state.eye);
    std::memcpy(state.lookat, lookat, sizeof state.lookat);
    std::memcpy(state.up, up, sizeof state.up);
    state.fovy = fovy;
    const float time = ctmMotionTime();
    if (time < 0) {
        state.cameraKeys.clear();
    } else {
        CameraKey key{time, Vec3(eye), Vec3(lookat), Vec3(up), fovy};
        bool replaced = false;
        for (CameraKey &old : state.cameraKeys) {
            if (old.time == time) { old = key; replaced = true; break; }
        }
        if (!replaced) state.cameraKeys.push_back(key);
    }
}

/* lights ----------------------------------------------------------------- */

/* All three lights go through the CTM at the time of the call: the position
 * as a point, the direction as a vector (ctm().point and ctm().vector).
 * Intensities are radiometric (HW2 handout: the interface). Each adds a
 * light to the list in State (Workflow, step 9); the emissive draw calls
 * join them as stand-in point lights at rtWorldEnd (Whitted Illumination
 * handout). */
RtVoid rtPointLight(RtPoint position, RtColor intensity)
{
    Light l;
    l.type = Light::Point;
    l.position = ctm().point(Vec3(position));
    l.intensity = Vec3(intensity);
    state.lights.push_back(l);
}

RtVoid rtDirectionalLight(RtVector direction, RtColor irradiance)
{
    Light l;
    l.type = Light::Directional;
    l.direction = normalize(ctm().vector(Vec3(direction)));
    l.intensity = Vec3(irradiance);
    state.lights.push_back(l);
}

/* The cone is stored as cosines; the penumbra is clamped into the cone. */
RtVoid rtSpotLight(RtPoint position, RtVector direction, RtColor intensity, RtFloat coneAngle, RtFloat penumbraAngle,
                   RtFloat maxDistance)
{
    Light l;
    l.type = Light::Spot;
    l.position = ctm().point(Vec3(position));
    l.direction = normalize(ctm().vector(Vec3(direction)));
    l.intensity = Vec3(intensity);
    const float outer = std::max(0.0f, std::min(179.0f, coneAngle));
    const float inner = std::max(0.0f, outer - std::max(0.0f, penumbraAngle));
    l.cosOuter = std::cos(outer * 3.14159265358979323846f / 180.0f);
    l.cosInner = std::cos(inner * 3.14159265358979323846f / 180.0f);
    l.maxDistance = std::max(0.0f, maxDistance);
    state.lights.push_back(l);
}

/* attributes ------------------------------------------------------------- */

/* Attributes stay set until changed (rtTransformEnd does not restore them).
 * The material is copied now and becomes c->m at every hit on the
 * primitives drawn after it. */
RtVoid rtMaterial(const RtMaterial *m)
{
    if (m)
        state.material = *m;
}

/* Bind a shader to the primitives that follow, copying nbytes of params
 * now: the scene's struct may be gone by the time the shader runs. A
 * binding stays until the next call, so rtSurface(NULL, NULL, 0) unbinds:
 * the bound material then reaches a hit unchanged; rtCutout(NULL, NULL, 0)
 * unbinds too, and the surface is solid everywhere. */
RtVoid rtSurface(RtShaderFn fn, const void *params, size_t nbytes) { state.surface.bind(fn, params, nbytes); }

RtVoid rtCutout(RtCutoutFn fn, const void *params, size_t nbytes) { state.cutout.bind(fn, params, nbytes); }

RtVoid rtTintedShadows(RtInt enabled) { state.tintedShadows = enabled != 0; }

RtVoid rtNormalMap(RtInt handle, RtFloat strength)
{
    state.normalMap = handle;
    state.normalStrength = std::max(0.0f, strength);
}

/* primitives ------------------------------------------------------------- */

/* The CTM is a value: ctm() is the transformation as it stands at this
 * call, and a primitive keeps its own copy, so later transform calls
 * change the CTM but not what was already drawn. A sphere keeps the copy
 * (object to world), its inverse (world to object) and its radius: a ray
 * is carried into the sphere's object space through the inverse, where
 * the sphere is the one of that radius at the origin (so an ellipsoid or
 * a sheared sphere works), and its normal comes back through the inverse
 * transpose. A mesh is baked instead: its vertices go through the CTM
 * now, its normals through the inverse transpose, and only the inverse is
 * kept, for Po (the hit point in object space, which solid shaders read)
 * and the tangents. What the primitives of one call share (the copy, its
 * inverse, the material and the shaders bound at the call) is one
 * draw-call record they name by index (Intersection handout). */

/* A sphere of the given radius at the CTM's origin. */
RtVoid rtSphere(RtFloat radius)
{
    if (!(radius > 0)) {
        std::fprintf(stderr, "%s: rtSphere with radius %g, skipped\n", options.scene, radius);
        return;
    }
    DrawCall d;
    d.objectToWorld = ctm();
    d.motionKeys = ctmKeys();
    d.worldToObject = d.objectToWorld.inverse();
    d.normalToWorld = d.worldToObject.transposed();
    d.material = state.material;
    d.surface = state.surface;
    d.cutout = state.cutout;
    d.normalMap = state.normalMap;
    d.normalStrength = state.normalStrength;
    d.sphere = true;
    d.lightCenter = d.objectToWorld.point(Vec3(0.0f));
    const float sx = length(d.objectToWorld.vector(Vec3(1, 0, 0)));
    const float sy = length(d.objectToWorld.vector(Vec3(0, 1, 0)));
    const float sz = length(d.objectToWorld.vector(Vec3(0, 0, 1)));
    d.lightArea = 4.0f * 3.14159265358979323846f * radius * radius * (sx * sy + sy * sz + sz * sx) / 3.0f;
    const int draw = (int)state.draws.size();
    state.draws.push_back(d);

    Sphere s;
    s.radius = radius;
    s.draw = draw;
    /* Exact world-space bounds for an affine transform of a sphere. */
    auto addBoundsAt = [&](const Mat4 &m) {
        const Vec3 center = m.point(Vec3(0.0f));
        Vec3 e;
        for (int axis = 0; axis < 3; ++axis) {
            const float a = m.m[0][axis], b = m.m[1][axis], c = m.m[2][axis];
            e[axis] = radius * std::sqrt(a * a + b * b + c * c);
        }
        s.bounds.add(center - e);
        s.bounds.add(center + e);
    };
    if (d.motionKeys.empty()) addBoundsAt(d.objectToWorld);
    else if (d.motionKeys.size() == 1) addBoundsAt(d.motionKeys[0].m);
    else {
        float conservativeRadius = 0.0f;
        for (const MotionKey &key : d.motionKeys) {
            float frobenius2 = 0.0f;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    frobenius2 += key.m.m[r][c] * key.m.m[r][c];
            conservativeRadius = std::max(conservativeRadius, radius * std::sqrt(frobenius2));
        }
        for (const MotionKey &key : d.motionKeys) {
            const Vec3 center = key.m.point(Vec3(0.0f));
            const Vec3 e(conservativeRadius);
            s.bounds.add(center - e);
            s.bounds.add(center + e);
        }
    }
    state.spheres.push_back(s);
}

/* ntris triangles over nverts vertices, counterclockwise from outside; N,
 * st and Cs may be NULL. Vertices go through the CTM, normals through its
 * inverse transpose; each triangle keeps its first vertex, two edges and
 * constant tangents (Intersection handout). A mirroring CTM (a negative
 * determinant, ctm().determinant3()) swaps the winding so the outside
 * stays outside; a bad index skips the triangle. */
RtVoid rtTriangleMesh(RtInt nverts, const RtPoint P[], const RtNormal N[], const RtFloat st[], const RtColor Cs[],
                       RtInt ntris, const RtInt indices[])
{
    if (nverts <= 0 || ntris <= 0 || !P || !indices)
        return;
    const Vec3 first(P[0]), middle(P[nverts / 2]), last(P[nverts - 1]);
    auto &sources = state.meshSources[P];
    for (const SourceMesh &source : sources) {
        if (ctmKeys().size() > 1) break; /* moving meshes keep their own time-varying draw transform */
        if (source.nverts != nverts || source.ntris != ntris || source.normals != N ||
            source.uvs != st || source.colors != Cs || source.first != first ||
            source.middle != middle || source.last != last ||
            source.firstIndex != indices[0] || source.middleIndex != indices[3 * (ntris / 2)] ||
            source.lastIndex != indices[3 * ntris - 1])
            continue;
        DrawCall d;
        d.objectToWorld = ctm();
        d.motionKeys = ctmKeys();
        d.worldToObject = d.objectToWorld.inverse();
        d.normalToWorld = d.worldToObject.transposed();
        d.material = state.material;
        d.surface = state.surface;
        d.cutout = state.cutout;
        d.normalMap = state.normalMap;
        d.normalStrength = state.normalStrength;
        const int baseDraw = state.meshes[(size_t)source.mesh].draw;
        const DrawCall &base = state.draws[(size_t)baseDraw];
        d.lightCenter = d.objectToWorld.point(base.worldToObject.point(base.lightCenter));
        d.lightNormal = normalize(d.normalToWorld.vector(base.objectToWorld.transposed().vector(base.lightNormal)));
        d.lightArea = base.lightArea;
        d.roundedEmitter = base.roundedEmitter;
        const int draw = (int)state.draws.size();
        state.draws.push_back(d);
        state.meshes[(size_t)source.mesh].instanced = true;
        const Mat4 toBase = d.worldToObject * base.objectToWorld;
        const Mat4 toWorld = base.worldToObject * d.objectToWorld;
        state.instances.push_back({source.mesh, draw, toBase, toWorld, toBase.transposed(), Bounds()});
        return;
    }
    DrawCall d;
    d.objectToWorld = ctm();
    d.motionKeys = ctmKeys();
    d.worldToObject = d.objectToWorld.inverse();
    d.normalToWorld = d.worldToObject.transposed();
    d.material = state.material;
    d.surface = state.surface;
    d.cutout = state.cutout;
    d.normalMap = state.normalMap;
    d.normalStrength = state.normalStrength;
    const int draw = (int)state.draws.size();
    state.draws.push_back(d);

    Mesh mesh;
    mesh.draw = draw;
    mesh.hasNormals = N != NULL;
    mesh.hasST = st != NULL;
    mesh.hasColors = Cs != NULL;
    mesh.p.resize((size_t)nverts);
    if (N)
        mesh.n.resize((size_t)nverts);
    if (st)
        mesh.st.resize((size_t)nverts);
    if (Cs)
        mesh.color.resize((size_t)nverts);
    const Mat4 normalToWorld = d.normalToWorld;
    Bounds meshBounds;
    Vec3 colorCenter(0.0f);
    for (RtInt i = 0; i < nverts; ++i) {
        mesh.p[(size_t)i] = d.objectToWorld.point(Vec3(P[i]));
        meshBounds.add(mesh.p[(size_t)i]);
        if (N)
            mesh.n[(size_t)i] = normalize(normalToWorld.vector(Vec3(N[i])));
        if (st) {
            mesh.st[(size_t)i] = {{st[2 * i], st[2 * i + 1]}};
        }
        if (Cs) {
            mesh.color[(size_t)i] = Vec3(Cs[i]);
            colorCenter += mesh.color[(size_t)i];
        }
    }
    if (Cs && nverts > 0)
        colorCenter /= (float)nverts;

    const int meshIndex = (int)state.meshes.size();
    mesh.firstTriangle = (int)state.triangles.size();
    state.meshes.push_back(std::move(mesh));
    Mesh &stored = state.meshes.back();
    const bool mirrored = d.objectToWorld.determinant3() < 0;
    double totalArea = 0;
    Vec3 weightedCenter(0.0f);
    Vec3 weightedNormal(0.0f);
    for (RtInt tri = 0; tri < ntris; ++tri) {
        int a = indices[3 * tri + 0], b = indices[3 * tri + 1], c = indices[3 * tri + 2];
        if (a < 0 || b < 0 || c < 0 || a >= nverts || b >= nverts || c >= nverts) {
            std::fprintf(stderr, "%s: rtTriangleMesh triangle %d has an invalid index, skipped\n", options.scene, tri);
            continue;
        }
        if (mirrored)
            std::swap(b, c);
        Triangle t;
        t.mesh = meshIndex;
        t.i0 = a;
        t.i1 = b;
        t.i2 = c;
        t.p0 = stored.p[(size_t)a];
        const Vec3 p1 = stored.p[(size_t)b], p2 = stored.p[(size_t)c];
        t.e1 = p1 - t.p0;
        t.e2 = p2 - t.p0;
        const Vec3 cp = cross(t.e1, t.e2);
        const float twiceArea = length(cp);
        if (twiceArea <= 1.0e-20f)
            continue;
        t.normal = cp / twiceArea;
        t.bounds.add(t.p0);
        t.bounds.add(p1);
        t.bounds.add(p2);
        if (d.motionKeys.size() > 1) {
            /* The triangle may follow a rotational arc between keys. Bounds
             * from just the keyed poses can miss that arc, so enclose the
             * mesh-space triangle in a sphere around the transform origin,
             * scaled by the largest keyed linear transform. Translation is
             * linear between keys and its endpoint AABBs contain the path. */
            const Mat4 baseInverse = d.objectToWorld.inverse();
            float radius = std::max(length(t.p0), std::max(length(p1), length(p2)));
            for (const MotionKey &key : d.motionKeys) {
                const Mat4 delta = baseInverse * key.m;
                float frobenius2 = 0.0f;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        frobenius2 += delta.m[r][c] * delta.m[r][c];
                const float sweptRadius = radius * std::sqrt(frobenius2);
                const Vec3 center(delta.m[3][0], delta.m[3][1], delta.m[3][2]);
                const Vec3 extent(sweptRadius);
                t.bounds.add(center - extent);
                t.bounds.add(center + extent);
            }
        }
        const float pad = std::max(1.0e-6f, maxComponent(t.bounds.extent()) * 1.0e-6f);
        t.bounds.lo -= Vec3(pad);
        t.bounds.hi += Vec3(pad);
        if (stored.hasST) {
            const auto uv0 = stored.st[(size_t)a];
            const auto uv1 = stored.st[(size_t)b];
            const auto uv2 = stored.st[(size_t)c];
            const float du1 = uv1[0] - uv0[0], dv1 = uv1[1] - uv0[1];
            const float du2 = uv2[0] - uv0[0], dv2 = uv2[1] - uv0[1];
            const float det = du1 * dv2 - dv1 * du2;
            if (std::fabs(det) > 1.0e-12f) {
                t.tangentU = (t.e1 * dv2 - t.e2 * dv1) / det;
                t.tangentV = (t.e2 * du1 - t.e1 * du2) / det;
            }
        }
        const float area = 0.5f * twiceArea;
        totalArea += area;
        weightedCenter += (t.p0 + p1 + p2) * (area / 3.0f);
        weightedNormal += t.normal * area;
        state.triangles.push_back(t);
    }
    d.lightArea = (float)totalArea;
    d.lightCenter = totalArea > 0 ? weightedCenter / (float)totalArea : meshBounds.centroid();
    d.lightNormal = normalize(weightedNormal);
    d.roundedEmitter = totalArea > 0 && length(weightedNormal) < 0.75f * (float)totalArea;
    state.draws[(size_t)draw].lightCenter = d.lightCenter;
    state.draws[(size_t)draw].lightArea = d.lightArea;
    state.draws[(size_t)draw].lightNormal = d.lightNormal;
    state.draws[(size_t)draw].roundedEmitter = d.roundedEmitter;
    stored.triangleCount = (int)state.triangles.size() - stored.firstTriangle;
    if (d.motionKeys.size() <= 1)
        sources.push_back({nverts, ntris, meshIndex, N, st, Cs, first, middle, last,
                           indices[0], indices[3 * (ntris / 2)], indices[3 * ntris - 1]});
}

/* textures --------------------------------------------------------------- */

/* The texture table is given (texture.h): textureLoad reads the file
 * through readImage (image.h: PNG, JPEG, BMP, TGA, HDR and PFM as linear
 * floats, the 8-bit color channels decoded from sRGB when asked), trying
 * the path as given and then under textures/, and returns a handle (-1
 * with a message when it cannot); handles live until rtEnd. */
RtInt rtMakeTexture(const char *file, RtInt srgb) { return textureLoad(file ? file : "", srgb != 0); }

/* Bilinear lookup with repeat wrap; s left to right, t top to bottom (t = 0
 * is the top row); alpha 1 when the image has none. Given (texture.h). */
RtVoid rtTexture(RtInt handle, RtFloat s, RtFloat t, RtFloat rgba[4]) { textureLookup(handle, s, t, rgba); }

/* [HW3] calls ------------------------------------------------------------- */

/* Stored in the graphics state; whitted ignores all four. cook (HW3)
 * reads the lens, the sampler and the AO distance; the portal is HW3 extra
 * credit, read by no integrator yet. */
/* Final Project, extension sheet 11 (final.h). Negative coefficients are
 * no fog; g is kept inside (-1, 1), where the phase function is finite. */
RtVoid finalFog(RtFloat sigmaA, RtFloat sigmaS, RtFloat g)
{
    state.fogSigmaA = std::max(0.0f, sigmaA);
    state.fogSigmaS = std::max(0.0f, sigmaS);
    state.fogG = std::max(-0.99f, std::min(0.99f, g));
}

RtVoid rtLens(RtFloat radius, RtFloat focusDistance)
{
    state.lensRadius = std::max(0.0f, radius);
    state.focusDistance = focusDistance > 0 ? focusDistance : 1;
}

RtVoid rtSampler(const char *name)
{
    const std::string s = name ? name : "";
    if (s == "independent" || s == "stratified" || s == "halton" || s == "sobol")
        state.sampler = s;
    else
        std::fprintf(stderr, "%s: rtSampler(\"%s\"): not a sampler, keeping %s\n", options.scene, s.c_str(),
                     state.sampler.c_str());
}

RtVoid rtAmbientOcclusion(RtFloat maxDistance) { state.aoDistance = std::max(0.0f, maxDistance); }

RtVoid rtEnvironmentPortal(const RtPoint corners[4])
{
    state.hasPortal = corners != NULL;
    for (int i = 0; corners && i < 4; i++) {
        const Vec3 p = ctm().point(Vec3(corners[i]));
        state.portal[i][0] = p.x;
        state.portal[i][1] = p.y;
        state.portal[i][2] = p.z;
    }
}

/* --warptest (HW3) and --bsdftest (HW4): cmdline.cpp calls these instead of
 * rendering. Until those homeworks they only say so. */
int warpTest(const Options &o)
{
    return runWarpTest(o);
}

int bsdfTest(const Options &o)
{
    return runBsdfTest(o);
}

/* world ------------------------------------------------------------------ */

/* rtWorldBegin starts a world: the lights and primitives drawn from here to
 * rtWorldEnd are what the image shows. The options and attributes set so
 * far carry over. Returns whether --frames wants this frame; a movie skips
 * the draw calls of one it does not (rt.h). */
RtInt rtWorldBegin(RtInt frame)
{
    clearWorld();
    return options.frameFirst < 0 || (frame >= options.frameFirst && frame <= options.frameLast);
}

/* Build the acceleration structure, render, write the image and print the
 * TIME line (HW2 handout: timing):
 *     TIME <scene> build=<s> render=<s> total=<s> threads=<n>
 * build is the light list and the BVH, render the pixel loop, total
 * includes writing the image; all three come from timer.h's Timer. The
 * command line overrides the scene's format, samples and depth here
 * (options.width, .height, .spp, .maxDepth, .ambient; options.aov picks
 * a debug image, options.lens the lens).
 *
 * The finished pixel loop (Workflow, steps 5 and 15): 16 x 16 tiles handed out from an atomic
 * counter to a pool of std::thread workers, each writing only its tile,
 * so the image is the same at any thread count; traceBegin(px, py) before
 * a pixel and traceEnd() after it (debug.h); the time budget of timer.h
 * (RenderBudget: its tileOrder, expired() before each tile and row, done()
 * per row, report() after the TIME line). Under whitted one ray through
 * each pixel's center, time 0. */
/* The debug images this renderer writes (--aov; debug.h has the encoders).
 * HW3 adds ao. */
static bool isAov(const std::string &name)
{
    static const char *const names[] = {"raydir", "normal", "ng", "depth", "uv", "albedo", "cost", "shadow"};
    for (const char *n : names)
        if (name == n)
            return true;
    return false;
}

RtVoid rtWorldEnd(void)
{
    Timer total;

    /* --aov albedo,normal: the frame as usual, and the denoiser's two
     * guides beside it, averaged over the frame's own camera samples. */
    const bool guides = options.aov == "albedo,normal" && options.integrator == "kajiya";
    if (guides) {
        /* so the pixel loop renders the frame, not a debug image */
        options.aov.clear();
    }

    const int w = options.width > 0 ? options.width : state.xres;
    const int h = options.height > 0 ? options.height : state.yres;
    const int threads = threadCount();
    if (!options.aov.empty() && !isAov(options.aov)) {
        std::fprintf(stderr, "%s: --aov %s: not an image this renderer writes; it has raydir, normal, ng, depth, uv, albedo, "
                             "cost and shadow\n", options.scene, options.aov.c_str());
        std::exit(1);
    }

    if (options.maxDepth >= 0)
        state.maxDepth = options.maxDepth;
    if (options.ambientSet)
        std::memcpy(state.ambient, options.ambient, sizeof state.ambient);
    state.maxDepth = std::max(0, state.maxDepth);
    addEmitterLights();
    buildEnvironmentDistribution();
    buildAcceleration();
    const bool jensen = options.integrator == "jensen";
    if (jensen)
        buildCausticPhotonMap();
    const double build = total.seconds();

    Timer render;
    std::vector<float> rgb((size_t)w * h * 3, 0.0f);
    std::vector<float> albedoGuide(guides ? (size_t)w * h * 3 : 0, 0.0f);
    std::vector<float> normalGuide(guides ? (size_t)w * h * 3 : 0, 0.0f);
    RenderBudget budget(options.timeLimit); /* --time-limit: the clock starts here (timer.h) */
    if (options.progress)
        budget.progress((long long)w * h); /* --progress: a line every two seconds */
    const int tileSize = budget.tileSize(16);
    const int nx = (w + tileSize - 1) / tileSize;
    const int ny = (h + tileSize - 1) / tileSize;
    const int tileCount = nx * ny;
    const std::vector<int> order = budget.tileOrder(tileCount);
    std::atomic<int> nextTile(0);
    const bool debug = !options.aov.empty();
    const bool cook = options.integrator == "cook";
    const bool kajiya = options.integrator == "kajiya";
    const bool pathIntegrator = cook || kajiya || jensen;
    const int spp = pathIntegrator ? std::max(1, options.spp > 0 ? options.spp : state.spp) : 1;
    const bool motionBlur = pathIntegrator && sceneHasMotion();
    const float lensRadius = options.lens >= 0 ? options.lens : state.lensRadius;
    auto worker = [&]() {
        std::unique_ptr<Sampler> sampler;
        if (pathIntegrator) {
            const std::string samplerName = options.sampler.empty() ? state.sampler : options.sampler;
            sampler = makeSampler(samplerName, spp, options.seed);
        }
        bool stopWorker = false;
        for (;;) {
            if (stopWorker) break;
            const int slot = nextTile.fetch_add(1);
            if (slot >= tileCount || budget.expired())
                break;
            const int tile = order[(size_t)slot];
            const int x0 = (tile % nx) * tileSize;
            const int y0 = (tile / nx) * tileSize;
            const int x1 = std::min(w, x0 + tileSize);
            const int y1 = std::min(h, y0 + tileSize);
            for (int y = y0; y < y1 && !stopWorker; ++y) {
                if (budget.expired())
                    break;
                for (int x = x0; x < x1; ++x) {
                    traceBegin(x, y);
                    float *pixel = &rgb[3 * ((size_t)y * w + x)];
                    if (debug) {
                        const Ray ray = cameraRay((float)x + 0.5f, (float)y + 0.5f, w, h);
                        QueryStats stats;
                        Hit hit;
                        const bool didHit = intersectScene(ray, 1.0e-4f, std::numeric_limits<float>::infinity(), 0,
                                                           hit, &stats);
                        RtShadeContext context{};
                        const RtShadeContext *contextPtr = nullptr;
                        if (didHit) {
                            context = shadeContext(ray, hit, 0);
                            const DrawCall &d = state.draws[(size_t)hit.draw];
                            if (d.surface.fn) {
                                context.params = d.surface.params.empty() ? nullptr : d.surface.params.data();
                                d.surface.fn(&context);
                            }
                            applyNormalMap(context, d);
                            Vec3 n = normalize(Vec3(context.N));
                            if (dot(n, hit.ng) < 0)
                                n = -n;
                            if (dot(n, ray.direction) > 0)
                                n = -n;
                            n.store(context.N);
                            contextPtr = &context;
                        }
                        writeAov(options.aov, ray, hit, contextPtr, stats.nodes + stats.primitives,
                                 didHit ? shadowVisibility(hit, ray.time) : 0, (int)state.lights.size(), pixel);
                        if (budget.expired()) {
                            budget.cut(0);
                            traceEnd();
                            stopWorker = true;
                            break;
                        }
                    } else {
                        Vec3 sum(0.0f), albedoSum(0.0f), normalSum(0.0f);
                        bool cut = false;
                        for (int s = 0; s < spp; ++s) {
                            Sample2 film{0.5f, 0.5f}, lens{0.5f, 0.5f};
                            Ray ray;
                            if (pathIntegrator) {
                                sampler->startPixelSample(x, y, s);
                                film = sampler->next2D();
                                lens = sampler->next2D();
                                const float time = motionBlur ? sampler->next1D() : 0.0f;
                                ray = cameraRayLens((float)x + film.u, (float)y + film.v, w, h,
                                                    lens, lensRadius, time);
                            } else {
                                ray = cameraRay((float)x + 0.5f, (float)y + 0.5f, w, h);
                            }
                            QueryStats cameraStats;
                            if (cook)
                                sum += traceCook(ray, 0, *sampler, nullptr, &cameraStats);
                            else if (guides) {
                                FirstHit first;
                                sum += traceKajiya(ray, *sampler, &cameraStats, &first);
                                if (first.hit) {
                                    float normalColor[3];
                                    aovNormalColor(first.normal, normalColor);
                                    albedoSum += Vec3(first.albedo[0], first.albedo[1], first.albedo[2]);
                                    normalSum += Vec3(normalColor[0], normalColor[1], normalColor[2]);
                                }
                            } else if (kajiya || jensen)
                                sum += traceKajiya(ray, *sampler, &cameraStats);
                            else
                                sum += traceRadiance(ray, 0, &cameraStats);
                            if (budget.expired()) {
                                budget.cut(s);
                                cut = true;
                                stopWorker = true;
                                break;
                            }
                        }
                        if (!cut) {
                            (sum / (float)spp).store(pixel);
                            if (guides) {
                                const size_t at = 3 * ((size_t)y * w + x);
                                (albedoSum / (float)spp).store(&albedoGuide[at]);
                                (normalSum / (float)spp).store(&normalGuide[at]);
                            }
                        }
                    }
                    traceEnd();
                    if (stopWorker) break;
                    budget.done(1);
                }
            }
        }
    };
    std::vector<std::thread> workers;
    workers.reserve((size_t)threads);
    for (int i = 0; i < threads; ++i)
        workers.emplace_back(worker);
    for (std::thread &t : workers)
        t.join();
    budget.finish();
    const double renderTime = render.seconds();

    /* The scene's tone map and exposure, unless the command line says
     * otherwise; a debug image (--aov) is written as it is. */
    const bool aov = !options.aov.empty();
    const std::string tonemap = aov ? "none" : options.tonemap.empty() ? state.tonemap : options.tonemap;
    const float exposure = aov ? 0.0f : options.exposureSet ? options.exposure : state.exposure;
    writeImage(imagePath(state.display), w, h, rgb.data(), options.pfm, tonemap, exposure, options.format,
               aov ? nullptr : state.colorTint, aov ? 0.0f : state.vignette);
    if (guides) {
        const std::string out = options.out;
        const float *guide[2] = {albedoGuide.data(), normalGuide.data()};
        const char *name[2] = {"albedo", "normal"};
        for (int k = 0; k < 2; k++) {
            if (!out.empty())
                options.out = out + "_" + name[k];
            const std::string image = state.display + "_" + name[k];
            writeImage(imagePath(image), w, h, guide[k], options.pfm);
        }
        options.out = out;
        /* put the list back, for the next frame of a movie */
        options.aov = "albedo,normal";
    }

    const char *sceneName = options.scene[0] ? options.scene : state.display.c_str(); /* the simple main sets none */
    std::printf("TIME %s build=%.3f render=%.3f total=%.3f threads=%d\n", sceneName, build, renderTime,
                total.seconds(), threads);
    budget.report(sceneName, renderTime, (long long)w * h, spp);
    std::fflush(stdout);

    clearWorld();
}
