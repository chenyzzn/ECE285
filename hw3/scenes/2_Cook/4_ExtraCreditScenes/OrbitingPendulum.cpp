/*
 * Original HW3 extra-credit demonstration: OrbitingPendulum.
 * A red pendulum bob swings through three keyed poses during the shutter,
 * blurring both its silhouette and its shadow while the yellow support arm
 * follows the same motion. The blue marker and lamp stay still. Cook uses
 * 64 Sobol samples per pixel; whitted shows the first pose without blur.
 * Output: renders/<integrator>/4_ExtraCreditScenes/OrbitingPendulum.png
 */

#include "rt.h"
#include "sceneutil.h"

void OrbitingPendulum(void)
{
    RtPoint eye = {0, 2.8f, 8.0f}, look = {0, 1.2f, 0};
    RtVector up = {0, 1, 0};
    RtColor ka = {0.095f, 0.095f, 0.11f};
    RtColor sky = {0.035f, 0.05f, 0.075f};
    RtMaterial lamp = EMITTER(45, 42, 36);
    RtMaterial floorMat = MATTE(0.42f, 0.45f, 0.5f);
    RtMaterial red = {{0.8f, 0.055f, 0.025f}, {0.32f, 0.32f, 0.32f}, 0.28f, 0, 0, 1.5f, {0, 0, 0}};
    RtMaterial gold = PLASTIC(0.75f, 0.48f, 0.09f);
    RtMaterial blue = PLASTIC(0.06f, 0.3f, 0.72f);

    rtBegin();
        rtFormat(800, 450);
        rtDisplay("4_ExtraCreditScenes/OrbitingPendulum");
        rtCamera(eye, look, up, 38);
        rtPixelSamples(64);
        rtSampler("sobol");
        rtAmbient(ka);
        rtBackground(sky);
        rtWorldBegin(0);
            rtMaterial(&lamp);
            rtTransformBegin();
                rtTranslate(-2.6f, 5.2f, 1.1f);
                rtSphere(0.55f);
            rtTransformEnd();

            rtMaterial(&floorMat);
            Floor(8);

            /* A static blue marker gives the viewer a fixed reference. */
            rtMaterial(&blue);
            rtTransformBegin();
                rtTranslate(2.6f, 0.65f, 0.1f);
                rtSphere(0.65f);
            rtTransformEnd();

            const float times[3] = {0.0f, 0.5f, 1.0f};
            const float angles[3] = {-42.0f, 0.0f, 42.0f};
            rtMaterial(&gold);
            rtTransformBegin();
                for (int i = 0; i < 3; ++i) {
                    rtMotionBegin(times[i]);
                        rtTranslate(-0.5f, 3.6f, 0.0f);
                        rtRotate(angles[i], 0, 0, 1);
                    rtMotionEnd();
                }
                Box(Vec3(-0.075f, -2.25f, -0.075f), Vec3(0.15f, 2.25f, 0.15f));
            rtTransformEnd();

            rtMaterial(&red);
            rtTransformBegin();
                for (int i = 0; i < 3; ++i) {
                    rtMotionBegin(times[i]);
                        rtTranslate(-0.5f, 3.6f, 0.0f);
                        rtRotate(angles[i], 0, 0, 1);
                    rtMotionEnd();
                }
                rtTranslate(0, -2.25f, 0);
                rtSphere(0.56f);
            rtTransformEnd();
        rtWorldEnd();
    rtEnd();
}
