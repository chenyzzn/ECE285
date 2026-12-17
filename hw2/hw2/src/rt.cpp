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

#include "debug.h"
#include "image.h"
#include "options.h"
#include "texture.h"
#include "timer.h"
#include "transform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
};

struct Ray {
    Vec3 origin, direction;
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
    bool tintedShadows = false;
    std::string display = "out"; /* rtDisplay's name, without extension */
    std::string tonemap = "none"; /* rtTonemap: the PNG's tone map and exposure (stops) */
    float exposure = 0;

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
    std::vector<Instance> instances;
    std::vector<MeshBlas> meshBvhs;
    std::unordered_map<const void *, std::vector<SourceMesh>> meshSources;
};

State state;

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
    state.instances.clear();
    state.meshBvhs.clear();
    state.meshSources.clear();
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
    c.time = 0;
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
    const Ray obj{d.worldToObject.point(ray.origin), d.worldToObject.vector(ray.direction)};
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
        const Vec3 outward = normalize(d.normalToWorld.vector(po / s.radius));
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
        h.dpdu = d.objectToWorld.vector(du * (2.0f * 3.14159265358979323846f * s.radius));
        h.dpdv = d.objectToWorld.vector(dv * (3.14159265358979323846f * s.radius));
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
    h.po = d.worldToObject.point(h.p);
    const Vec3 outward = instance ? normalize(instance->normalToWorld.vector(t.normal)) : t.normal;
    h.frontFace = dot(worldRay.direction, outward) < 0;
    h.ng = h.frontFace ? outward : -outward;
    h.n = h.ng;
    const float b0 = 1.0f - b1 - b2;
    if (mesh.hasNormals) {
        Vec3 n = normalize(mesh.n[(size_t)t.i0] * b0 + mesh.n[(size_t)t.i1] * b1 + mesh.n[(size_t)t.i2] * b2);
        if (instance)
            n = normalize(instance->normalToWorld.vector(n));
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
        h.dpdu = instance ? instance->toWorld.vector(t.tangentU) : t.tangentU;
        h.dpdv = instance ? instance->toWorld.vector(t.tangentV) : t.tangentV;
    }
    if (mesh.hasColors)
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
    return p.kind == 0 ? intersectSphere(p.index, ray, tMin, tMax, depth, best)
                       : intersectTriangle(p.index, ray, tMin, tMax, depth, best);
}

struct QueryStats { int nodes = 0, primitives = 0; };

bool intersectInstance(const Instance &instance, const Ray &worldRay, float tMin, float tMax,
                       int depth, Hit &best, QueryStats *stats, bool anyHit)
{
    const MeshBlas &blas = state.meshBvhs[(size_t)instance.mesh];
    const Ray local{instance.toBase.point(worldRay.origin), instance.toBase.vector(worldRay.direction)};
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
    float nearRoot;
    if (!boxHit(blas.nodes[0].bounds, local, tMin, std::min(tMax, best.t), &nearRoot))
        return false;
    struct Entry { int node; float nearT; };
    std::vector<Entry> stack{{0, nearRoot}};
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
    struct Entry { int node; float nearT; };
    std::vector<Entry> stack;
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

void buildAcceleration()
{
    state.primitives.clear();
    state.primitiveOrder.clear();
    state.bvh.clear();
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
        if (!options.noAccel && !blas.refs.empty())
            buildNode(blas.refs, blas.order, blas.nodes, 0, (int)blas.order.size());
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

void addEmitterLights()
{
    for (size_t drawIndex = 0; drawIndex < state.draws.size(); ++drawIndex) {
        const DrawCall &d = state.draws[drawIndex];
        const Vec3 emission(d.material.emission);
        if (maxComponent(emission) <= 0 || d.lightArea <= 0)
            continue;
        Light l;
        l.type = Light::Point;
        l.position = d.lightCenter;
        /* A rounded emitter uses its projected disk rather than its full
         * curved surface. Flat emissive meshes retain their front area. */
        const bool rounded = d.sphere || d.roundedEmitter;
        l.intensity = emission * (rounded ? 0.25f : 1.0f) * d.lightArea;
        l.direction = d.lightNormal;
        l.draw = (int)drawIndex;
        l.areaStandin = !rounded;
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

bool shadowed(const Vec3 &point, const Vec3 &normal, const Vec3 &direction, float maxT, int ignoreDraw = -1)
{
    const float side = dot(normal, direction) >= 0 ? 1.0f : -1.0f;
    Ray shadowRay{point + normal * (side * 1.0e-4f), direction};
    Hit blocker;
    return intersectScene(shadowRay, 1.0e-4f, maxT, -1, blocker, nullptr, true, ignoreDraw);
}

Vec3 shadowTransmission(const Vec3 &point, const Vec3 &normal, const Vec3 &direction, float maxT, int ignoreDraw)
{
    if (!state.tintedShadows)
        return shadowed(point, normal, direction, maxT, ignoreDraw) ? Vec3(0.0f) : Vec3(1.0f);

    const float side = dot(normal, direction) >= 0 ? 1.0f : -1.0f;
    const Ray ray{point + normal * (side * 1.0e-4f), direction};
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

Ray cameraRay(int x, int y, int width, int height)
{
    const Vec3 eye(state.eye), look(state.lookat), upHint(state.up);
    const Vec3 forward = normalize(look - eye);
    Vec3 right = normalize(cross(forward, upHint));
    if (lengthSquared(right) < 1.0e-20f)
        right = Vec3(1, 0, 0);
    const Vec3 up = normalize(cross(right, forward));
    const float aspect = (float)width / (float)height;
    const float halfHeight = std::tan(state.fovy * 0.5f * 3.14159265358979323846f / 180.0f);
    const float sx = (2.0f * (x + 0.5f) / width - 1.0f) * aspect * halfHeight;
    const float sy = (1.0f - 2.0f * (y + 0.5f) / height) * halfHeight;
    return {eye, normalize(forward + right * sx + up * sy)};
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

int shadowVisibility(const Hit &h)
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
        if (!shadowed(h.p, h.ng, L, maxT, light.draw))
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
    Vec3 e;
    for (int axis = 0; axis < 3; ++axis) {
        const float a = d.objectToWorld.m[0][axis];
        const float b = d.objectToWorld.m[1][axis];
        const float c = d.objectToWorld.m[2][axis];
        e[axis] = radius * std::sqrt(a * a + b * b + c * c);
    }
    s.bounds.add(d.lightCenter - e);
    s.bounds.add(d.lightCenter + e);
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
        if (source.nverts != nverts || source.ntris != ntris || source.normals != N ||
            source.uvs != st || source.colors != Cs || source.first != first ||
            source.middle != middle || source.last != last ||
            source.firstIndex != indices[0] || source.middleIndex != indices[3 * (ntris / 2)] ||
            source.lastIndex != indices[3 * ntris - 1])
            continue;
        DrawCall d;
        d.objectToWorld = ctm();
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
    std::fprintf(stderr, "--warptest %s: the warps are HW3's; this renderer has none yet\n", o.warp.c_str());
    return 1;
}

int bsdfTest(const Options &o)
{
    (void)o;
    std::fprintf(stderr, "--bsdftest: the BSDFs are HW4's; this renderer has none yet\n");
    return 1;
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
    buildAcceleration();
    const double build = total.seconds();

    Timer render;
    std::vector<float> rgb((size_t)w * h * 3, 0.0f);
    RenderBudget budget(options.timeLimit); /* --time-limit: the clock starts here (timer.h) */
    if (options.progress)
        budget.progress((long long)w * h); /* --progress: a line every two seconds */
    constexpr int tileSize = 16;
    const int nx = (w + tileSize - 1) / tileSize;
    const int ny = (h + tileSize - 1) / tileSize;
    const int tileCount = nx * ny;
    const std::vector<int> order = budget.tileOrder(tileCount);
    std::atomic<int> nextTile(0);
    const bool debug = !options.aov.empty();
    auto worker = [&]() {
        for (;;) {
            const int slot = nextTile.fetch_add(1);
            if (slot >= tileCount || budget.expired())
                break;
            const int tile = order[(size_t)slot];
            const int x0 = (tile % nx) * tileSize;
            const int y0 = (tile / nx) * tileSize;
            const int x1 = std::min(w, x0 + tileSize);
            const int y1 = std::min(h, y0 + tileSize);
            for (int y = y0; y < y1; ++y) {
                if (budget.expired())
                    break;
                int rowPixels = 0;
                for (int x = x0; x < x1; ++x) {
                    traceBegin(x, y);
                    const Ray ray = cameraRay(x, y, w, h);
                    float *pixel = &rgb[3 * ((size_t)y * w + x)];
                    if (debug) {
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
                                 didHit ? shadowVisibility(hit) : 0, (int)state.lights.size(), pixel);
                    } else {
                        QueryStats cameraStats;
                        const Vec3 color = traceRadiance(ray, 0, &cameraStats);
                        color.store(pixel);
                    }
                    traceEnd();
                    ++rowPixels;
                }
                if (rowPixels)
                    budget.done(rowPixels);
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
    writeImage(imagePath(state.display), w, h, rgb.data(), options.pfm, tonemap, exposure, options.format);

    const char *sceneName = options.scene[0] ? options.scene : state.display.c_str(); /* the simple main sets none */
    std::printf("TIME %s build=%.3f render=%.3f total=%.3f threads=%d\n", sceneName, build, renderTime,
                total.seconds(), threads);
    budget.report(sceneName, renderTime, (long long)w * h, 1);
    std::fflush(stdout);

    clearWorld();
}
