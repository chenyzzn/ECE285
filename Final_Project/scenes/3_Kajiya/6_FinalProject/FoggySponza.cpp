/*
 * ECE/CS 285 – Final Project scene: FoggySponza
 * The still image of Part 2. The Sponza atrium in morning haze. A warm
 * "sun" (a narrow spot light high above the open roof) slants down the
 * atrium toward the camera. The fog shows its cone as a beam, a wooden
 * lattice over the roof cuts it into parallel light shafts, and the far end
 * of the atrium fades into the haze. A marble Stanford dragon stands on a
 * stone plinth in the beam, in the gap between two shafts' shadows.
 *
 * It shows both extensions:
 *   - fog and light shafts (sheet 11), switched by the scene's argument:
 *       gauchoRT FoggySponza            with fog   (final.png)
 *       gauchoRT FoggySponza 0          without it (final_off.png)
 *       gauchoRT FoggySponza 1 A S G    fog with sigmaA = A, sigmaS = S, g = G
 *   - the 4-wide SIMD BVH (sheet 21): with about 1.13 million triangles
 *     (Sponza's 262,266 and the dragon's 869,844), it is the large scene of
 *     the sheet. --bvh-width 2 traces the binary BVH instead and gives the
 *     same image.
 *
 * Fog needs a closed room (final.h). So the atrium sits inside a dark box,
 * 41 m by 31 m by 26 m, whose ceiling holds the sun 15 m above the roof.
 * 1920 x 1080, 256 spp, halton, seed 0, paths of up to 6 bounces.
 *
 * Models:
 *   Sponza: Frank Meinl for Crytek (2010), after Marko Dabrovic's original
 *     (2002), cleaned up by Morgan McGuire (2011), McGuire Computer Graphics
 *     Archive, CC BY 3.0 (models/sponza/copyright.txt).
 *   Dragon: the Stanford 3D Scanning Repository (Stanford Computer Graphics
 *     Laboratory, 1996), dragon_vrip.ply, free for research use with credit.
 *
 * Output: renders/5_FinalProject/FoggySponza.png
 */

#include "final.h"
#include "rt.h"
#include "obj.h"
#include "sceneutil.h"

void FoggySponza(void)
{
    const bool fog = rtSceneArg(0, 1) != 0;
    const float sigmaA = rtSceneArg(1, 0.003f), sigmaS = rtSceneArg(2, 0.02f), g = rtSceneArg(3, 0.55f);

    /* down the atrium from its west end, a little above the floor */
    RtPoint eye = {-11.0f, 1.9f, -1.2f}, lookat = {4.0f, 3.6f, 0.4f};
    RtVector up = {0, 1, 0};
    RtColor black = {0, 0, 0};

    RtMaterial enclosure = MATTE(0.04f, 0.04f, 0.045f);
    RtMaterial stone = MATTE(0.55f, 0.52f, 0.47f);
    RtMaterial marble = PLASTIC(0.82f, 0.78f, 0.70f);
    RtMaterial wood = MATTE(0.30f, 0.20f, 0.12f);

    rtBegin();
        rtFormat(1920, 1080);
        rtDisplay("5_FinalProject/FoggySponza");
        rtCamera(eye, lookat, up, 58.0f);
        rtPixelSamples(256);
        rtSampler("halton");
        rtMaxDepth(6);
        rtAmbient(black);
        rtBackground(black);
        rtTonemap("filmic", 1.6f);
        finalFog(fog ? sigmaA : 0, fog ? sigmaS : 0, g);
        rtWorldBegin(0);
            /* The sun: a narrow warm spot under the enclosure's ceiling, east
             * of the roof, aimed down the atrium toward the camera. */
            RtPoint sun = {8.0f, 29.0f, 1.5f};
            RtVector sunDir = {-8.8f, -27.5f, -1.5f}; /* onto the plinth */
            RtColor sunI = {8000, 6600, 4700}; /* W/sr: about 9 W/m^2 on the plinth */
            rtSpotLight(sun, sunDir, sunI, 10.0f, 4.0f, 0);

            /* the enclosure that closes the scene for the fog */
            rtMaterial(&enclosure);
            Box(Vec3(-21.0f, -1.3f, -13.0f), Vec3(20.0f, 30.0f, 13.0f), true);

            /* a wooden lattice over the open roof, in the sun's path: its
             * slats cut the beam into parallel shafts */
            rtMaterial(&wood);
            for (int k = 0; k < 9; ++k) {
                const float x = -2.75f + 1.3f * k; /* a gap over the dragon */
                Box(Vec3(x, 14.45f, -4.0f), Vec3(x + 0.4f, 14.7f, 4.5f));
            }

            /* Sponza, modeled in centimeters */
            ObjMesh *sponza = obj_load("models/sponza/sponza.mesh");
            rtTransformBegin();
                rtScale(0.01f, 0.01f, 0.01f);
                ObjDraw(sponza);
            rtTransformEnd();
            obj_free(sponza);

            /* the plinth and the marble dragon in the beam. The scan is 0.144 m
             * tall with its feet at y = 0.053; scaled by 14 it stands 2 m. */
            rtMaterial(&stone);
            Box(Vec3(-2.2f, 0, -1.1f), Vec3(0.6f, 0.9f, 1.1f));
            ObjMesh *dragon = obj_load("models/dragon/dragon.mesh");
            rtMaterial(&marble);
            rtTransformBegin();
                rtTranslate(-0.8f, 0.9f, 0);
                rtRotate(-115, 0, 1, 0);
                rtScale(14, 14, 14);
                rtTranslate(0.006f, -0.053f, 0.005f);
                ObjDraw(dragon, OBJ_KEEP_MATERIAL);
            rtTransformEnd();
            obj_free(dragon);

        rtWorldEnd();
    rtEnd();
}
