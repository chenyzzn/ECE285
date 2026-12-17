/*
 * final.h: the calls of the Final Project's Part 2 extensions, beside
 * rt.h's (which stays as the kits give it). Plain C types and C linkage,
 * as rt.h's calls have.
 */
#ifndef FINAL_H
#define FINAL_H

#include "rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fog and light shafts (extension sheet 11): a homogeneous medium that
 * fills the whole scene, with the absorption and scattering coefficients
 * sigmaA and sigmaS (per meter, the same for red, green and blue) and the
 * Henyey-Greenstein asymmetry g in (-1, 1) (0: scatters equally in every
 * direction; > 0: mostly forward). kajiya and jensen render it with single
 * scattering on the camera ray: a camera ray may scatter in the fog and
 * take one light sample there, and every later ray and every shadow ray
 * is dimmed by exp(-(sigmaA + sigmaS) d). finalFog(0, 0, 0), the default
 * at rtBegin, is no fog. Keep the camera and the lights inside a closed
 * room: a ray that leaves the scene crosses fog without end. */
RtVoid finalFog(RtFloat sigmaA, RtFloat sigmaS, RtFloat g);

#ifdef __cplusplus
}
#endif

#endif
