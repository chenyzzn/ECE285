/* An original Jensen caustic-map scene: two clear glass lenses focus warm
 * and cool point lights onto a matte floor. Kajiya has no finite geometry
 * to hit for either point light after refraction; Jensen's photon map does. */
#include "rt.h"
#include "sceneutil.h"

void PhotonCaustics(void)
{
    RtPoint eye = {0.0f, 3.0f, 8.8f}, lookat = {0.0f, 0.9f, 0.0f};
    RtVector up = {0.0f, 1.0f, 0.0f};
    RtColor warm = {62.0f, 27.0f, 8.0f};
    RtColor cool = {8.0f, 30.0f, 68.0f};
    RtPoint warmAt = {-1.45f, 3.65f, 0.05f};
    RtPoint coolAt = {1.35f, 3.05f, -0.05f};
    RtMaterial floor = MATTE(Color8(166, 171, 178));
    RtMaterial wall = MATTE(Color8(44, 58, 76));
    RtMaterial glass = GLASS;
    RtMaterial blueGlass = {{0.34f, 0.67f, 0.92f}, {1, 1, 1}, 0, 0, 1, 1.5f, {0, 0, 0}};
    RtMaterial accent = MATTE(Color8(220, 166, 73));

    rtBegin();
        rtFormat(720, 450);
        rtDisplay("4_ExtraCreditScenes/PhotonCaustics");
        rtCamera(eye, lookat, up, 38);
        rtPixelSamples(128);
        rtSampler("halton");
        rtMaxDepth(16);
        rtTonemap("aces", -1.0f);
        rtBackground(Color8(20, 29, 43));
        rtWorldBegin(0);
            rtPointLight(warmAt, warm);
            rtPointLight(coolAt, cool);

            rtMaterial(&floor);
            Floor(12.0f);
            rtMaterial(&wall);
            Quad(Vec3(-6, 5, -3.7f), Vec3(12, 0, 0), Vec3(0, -5, 0));

            rtMaterial(&glass);
            rtTransformBegin(); rtTranslate(-1.45f, 0.88f, 0.05f); rtSphere(0.72f); rtTransformEnd();
            rtMaterial(&blueGlass);
            rtTransformBegin(); rtTranslate(1.35f, 0.73f, -0.05f); rtSphere(0.58f); rtTransformEnd();

            rtMaterial(&accent);
            rtTransformBegin(); rtTranslate(0.0f, 0.23f, -1.65f); rtScale(0.62f, 0.23f, 0.38f);
            rtSphere(1.0f); rtTransformEnd();
        rtWorldEnd();
    rtEnd();
}
