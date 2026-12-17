/*
 * ECE/CS 285 – Final Project test scene: FogTest
 * The small test of extension sheet 11, fog and light shafts: a closed grey
 * room, 6 m wide, 4 m high and 8 m deep, lit only by one spot light under
 * its ceiling that points down onto a sphere and a box. In fog the spot's
 * cone shows as a beam, and the sphere and the box cut dark shafts into it.
 * The camera and the light are inside the room, so no ray crosses fog
 * without end.
 *   gauchoRT FogTest            the fog (sigmaA 0.02, sigmaS 0.15, g 0.3)
 *   gauchoRT FogTest 0          the same room without fog
 *   gauchoRT FogTest 1 A S G    the fog with sigmaA = A, sigmaS = S, g = G
 *   gauchoRT FogTest 1 A S G 1  with a lamp on the back wall that the camera
 *                               sees directly (the check that fog with
 *                               sigmaS = 0 dims it by exp(-sigmaA d))
 *   gauchoRT FogTest 1 A S G 0 V B  V = 1: the camera on the floor, looking
 *                               up the beam at the spot; B = 1: every
 *                               surface black, so the image is the fog's
 *                               light alone (the checks of the phase
 *                               function)
 * 480 x 270, 64 spp, halton, seed 0, paths of up to 4 bounces.
 *
 * Output: renders/5_FinalProject/FogTest.png
 */

#include "final.h"
#include "rt.h"
#include "sceneutil.h"

void FogTest(void)
{
    const bool fog = rtSceneArg(0, 1) != 0;
    const float sigmaA = rtSceneArg(1, 0.02f), sigmaS = rtSceneArg(2, 0.15f), g = rtSceneArg(3, 0.3f);
    const bool lamp = rtSceneArg(4, 0) != 0;
    const bool upView = rtSceneArg(5, 0) != 0, allBlack = rtSceneArg(6, 0) != 0;

    RtPoint eye = {0, 1.6f, 3.6f}, lookat = {0, 1.1f, -3.5f};
    if (upView) { /* on the floor beside the box, looking up the beam at the spot */
        eye[0] = 0.9f; eye[1] = 0.15f; eye[2] = -2.6f;
        lookat[0] = 0.3f; lookat[1] = 3.85f; lookat[2] = -4.2f;
    }
    RtVector up = {0, 1, 0};
    RtColor black = {0, 0, 0};
    RtMaterial walls = MATTE(0.6f, 0.6f, 0.6f);
    RtMaterial red = MATTE(0.7f, 0.15f, 0.1f);
    RtMaterial blue = MATTE(0.15f, 0.25f, 0.7f);
    if (allBlack)
        walls = red = blue = MATTE(0, 0, 0);

    rtBegin();
        rtFormat(480, 270);
        rtDisplay("5_FinalProject/FogTest");
        rtCamera(eye, lookat, up, 50.0f);
        rtPixelSamples(64);
        rtSampler("halton");
        rtMaxDepth(4);
        rtAmbient(black);
        rtBackground(black);
        rtTonemap("filmic", 1.0f);
        finalFog(fog ? sigmaA : 0, fog ? sigmaS : 0, g);
        rtWorldBegin(0);
            /* a warm spot under the ceiling, tilted a little toward the
             * camera so the beam crosses the view */
            RtPoint spot = {0.3f, 3.85f, -4.2f};
            RtVector down = {-0.05f, -1.0f, 0.12f};
            RtColor I = {60, 52, 40};
            rtSpotLight(spot, down, I, 24.0f, 6.0f, 0);

            rtMaterial(&walls);
            Box(Vec3(-3, 0, -6), Vec3(3, 4, 4.2f), true);

            /* in the beam: a sphere above a box */
            rtMaterial(&red);
            rtTransformBegin();
                rtTranslate(0.1f, 1.9f, -4.0f);
                rtSphere(0.35f);
            rtTransformEnd();
            rtMaterial(&blue);
            Box(Vec3(-0.45f, 0, -4.4f), Vec3(0.55f, 0.8f, -3.5f));

            if (lamp) { /* a panel just in front of the back wall, facing the camera */
                RtMaterial panel = EMITTER(4, 4, 4);
                rtMaterial(&panel);
                Quad(Vec3(-2.6f, 3.2f, -5.98f), Vec3(1.2f, 0, 0), Vec3(0, -0.8f, 0));
            }
        rtWorldEnd();
    rtEnd();
}
