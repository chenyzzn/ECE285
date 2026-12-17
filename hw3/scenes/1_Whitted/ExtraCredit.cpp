/* Small, self-contained comparisons for the HW2 extra-credit features. */
#include "rt.h"
#include "sceneutil.h"

#include <cmath>
#include <cstdio>

static void ShadowGlassWorld()
{
    RtPoint lamp = {0, 5, 0};
    RtColor power = {65, 65, 65};
    rtPointLight(lamp, power);
    RtMaterial ground = MATTE(0.8f, 0.8f, 0.8f);
    rtMaterial(&ground);
    Quad(Vec3(-4, 0, -4), Vec3(8, 0, 0), Vec3(0, 0, 8));
    RtMaterial glass = GLASS;
    glass.albedo[0] = 0.9f;
    glass.albedo[1] = glass.albedo[2] = 0.2f;
    glass.transmission = 0.9f;
    rtMaterial(&glass);
    rtTransformBegin();
        rtTranslate(0, 1.35f, 0);
        rtSphere(0.8f);
    rtTransformEnd();
}

void ExtraCreditShadows(void)
{
    RtPoint eye = {2, 3, 7}, look = {0, 0.4f, 0};
    RtVector up = {0, 1, 0};
    RtColor ambient = {0.08f, 0.08f, 0.08f};
    rtBegin();
    rtFormat(480, 320);
    rtCamera(eye, look, up, 42);
    rtAmbient(ambient);
    rtDisplay("1_TestScenes/ExtraCreditShadowsOpaque");
    if (rtWorldBegin(0)) { ShadowGlassWorld(); rtWorldEnd(); }
    rtTintedShadows(1);
    rtDisplay("1_TestScenes/ExtraCreditShadowsTinted");
    if (rtWorldBegin(1)) { ShadowGlassWorld(); rtWorldEnd(); }
    rtEnd();
}

static bool WriteNormalMap()
{
    FILE *f = std::fopen("renders/extra_normal_map.pfm", "wb");
    if (!f)
        return false;
    std::fprintf(f, "PF\n64 64\n-1.0\n");
    for (int y = 63; y >= 0; --y)
        for (int x = 0; x < 64; ++x) {
            const float nx = 0.45f * std::sin(x * 0.34f);
            const float ny = 0.45f * std::cos(y * 0.37f);
            const Vec3 n = normalize(Vec3(nx, ny, 1));
            const float rgb[3] = {0.5f * (n.x + 1), 0.5f * (n.y + 1), 0.5f * (n.z + 1)};
            std::fwrite(rgb, sizeof(float), 3, f);
        }
    return std::fclose(f) == 0;
}

static void NormalMapWorld(int map)
{
    RtPoint lamp = {-1.5f, 4, 1};
    RtColor power = {45, 45, 45};
    rtPointLight(lamp, power);
    RtMaterial m = PLASTIC(0.65f, 0.7f, 0.75f);
    m.specular[0] = m.specular[1] = m.specular[2] = 0.5f;
    m.roughness = 0.35f;
    rtMaterial(&m);
    rtNormalMap(map, 1);
    Quad(Vec3(-2, 0, 0), Vec3(4, 0, 0), Vec3(0, 0, -4));
    rtNormalMap(-1, 0);
}

void ExtraCreditNormalMap(void)
{
    if (!WriteNormalMap())
        return;
    RtPoint eye = {0, 3, 3}, look = {0, 0, -2};
    RtVector up = {0, 1, 0};
    RtColor ambient = {0.03f, 0.03f, 0.03f};
    rtBegin();
    rtFormat(480, 320);
    rtCamera(eye, look, up, 45);
    rtAmbient(ambient);
    const int map = rtMakeTexture("renders/extra_normal_map.pfm", 0);
    rtDisplay("1_TestScenes/ExtraCreditNormalFlat");
    if (rtWorldBegin(0)) { NormalMapWorld(-1); rtWorldEnd(); }
    rtDisplay("1_TestScenes/ExtraCreditNormalMapped");
    if (rtWorldBegin(1)) { NormalMapWorld(map); rtWorldEnd(); }
    rtEnd();
}
