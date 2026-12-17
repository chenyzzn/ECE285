# ECE/CS 285 HW3: GauchoRT — Cook distributed ray tracer

Yuchen Chen

| Cook comparison | Extra-credit motion scene |
| --- | --- |
| ![Whitted and Cook comparison](hw3_comparison.png) | ![Orbiting pendulum motion blur](renders/2_Cook/4_ExtraCreditScenes/OrbitingPendulum.png) |

## Setup

I used C++17, CMake, and Apple clang on macOS. Run commands from this
folder, which contains `scenes/`, `models/`, `textures/`, `reference_renders/`,
and `renders/`

## Renders and results

1. **Test scenes:** `renders/2_Cook/1_TestScenes/` contains the camera,
   sampling, warp, lighting, visibility, glossy, and environment checks.
   The two `ShadowRays` variants are saved there as well. The eight
   `FocusSweep` frames and `FocusSweep.png` are under
   `renders/2_Cook/2_StudyScenes/FocusSweep/` and its parent folder.

2. **Studies:** `renders/2_Cook/2_StudyScenes/` contains `ManyLights.png`,
   `LightSamples.png`, the convergence CSV, the sampler gallery, and the
   [convergence plot](renders/2_Cook/2_StudyScenes/convergence.svg). It
   includes independent, stratified, Halton, and Sobol. Sobol's four
   worked-example samples pass the Samplers handout
   check; its convergence curve is best at 4 spp, while Halton is best at
   256 and 1024 spp.

3. **Hero scenes:** `renders/2_Cook/3_HeroScenes/` contains Candy,
   ChopperTitan, and MagicalClock. The Whitted/Cook comparison image above
   shows CornellBox, Paperclip, and Skylight. The full-reference audit
   passed 37 of 49 reference images.

4. **Motion-blur demonstrations:** the scene files are in
   `scenes/2_Cook/4_ExtraCreditScenes/`. The four stills and the 96-frame
   `MoleculeFastMovie` diagnostic are in
   `renders/2_Cook/4_ExtraCreditScenes/`. MotionBlur and MotionBlurPan were
   rendered at 320 × 180 and 16 spp, 1984 at 320 × 320 and 16 spp, the
   pendulum at 400 × 225 and 64 spp, and the molecule frames at 96 × 96 and
   2 spp for practical checks. The scene files retain their requested
   default render settings. The pool texture images were absent from this
   workspace, so `1984` uses colored ball and felt materials as fallbacks.

## Coverage

| HW3 requirement | Implementation and checks |
| --- | --- |
| Pixel and lens sampling | Deterministic per-pixel samplers; film, lens, shutter time, and hit dimensions are drawn in the workflow's fixed order in `src/rt.cpp`. `DepthOfField_*`, `Convergence`. |
| Samplers | PCG independent, shuffled stratified, Owen-scrambled Halton, and Burley-scrambled Sobol in `src/sampler.cpp`; exact Sobol examples in `tools/sampler_test.cpp`. |
| Warps | Disk, cosine hemisphere, uniform sphere/cone, triangle, and Phong transforms; `python3 tools/warptest.py all --rt build_hw3/gauchoRT`. |
| Area lights and visibility | Sphere and mesh emitters, solid-angle sampling, soft and tinted shadows, cutouts; `QuadLight`, `SphereLight`, `PerforatedLamp`, `ShadowRays`. |
| Cook shading | Diffuse direct lighting, glossy reflection, caustic weighting, AO, thin lens, and environment-map lighting; `Paperclip`, `GlossyFurnace`, `AmbientOcclusion`, `Skylight`. |
| Motion blur (extra credit) | Per-sample shutter time; keyed camera and object transforms; interpolated spheres and meshes, ray time preserved for secondary and shadow rays, and swept BVH bounds; all four workflow scenes plus `OrbitingPendulum`. |
| Reference checks | `tools/compare.py` checks the required Cook output set. |

### Whitted and Cook comparison

Whitted traces one ray through each pixel and uses point lights, so its
shadows have sharp edges. Cook takes more samples and adds soft area-light
shadows, glossy reflections, depth of field, and ambient occlusion. In the
Cornell box, Cook's shadows are softer. In Paperclip, its glossy coat shows
the clip reflected in the wood. In Skylight, Cook lights the scene and casts
shadows from the environment map; Whitted uses the sky mainly for ambient
light and reflections.

![Whitted and Cook results for CornellBox, Paperclip, and Skylight](hw3_comparison.png)

### Difficulties

One tricky bug was environment-map rotation. I initially rotated the sampled
directions the wrong way, so Skylight's RMSE was 0.12347. Reversing that
rotation brought it down to 0.00051, below the 0.002 limit. The
`ScatteringPebbles` assets are in `models/pebbles/`, and I rendered the full
40,000-instance scene. I also checked Skylight's time limit: a 0.2-second
limit stopped at 0.203 seconds and reported a frame-time estimate.

## Extra credit attempted

- **Sobol sampler:** implemented the (0,2)-sequence using the supplied
  `hashing.h` Owen-scramble primitives and the workflow's index shuffle and
  coordinate scrambles. `Convergence` is the demonstration: Sobol is best
  at 4 spp in this scene, while Halton has the lower error at 256 and 1024
  spp. `tools/sampler_test.cpp` checks the four worked-out Sobol film samples.

- **Motion blur:** `rtMotionBegin()` and `rtMotionEnd()` key object
  transforms and `rtCamera()` at times in the shutter interval. Cook draws
  one time after the lens dimensions and carries it through intersections,
  secondary rays, and shadow visibility. `MotionBlur`, `MotionBlurPan`,
  `1984`, and `MoleculeFastMovie` are the four workflow checks. My original
  `OrbitingPendulum` scene shows a keyed arm, bob, and swept shadow beside a
  stationary marker.

## AI-use

I used AI to review grading requirements, inspect renderer code and reference differences, help debug samplers and motion transforms.
I built the renderer, reviewed the workflow, checked the worked examples, 
ran the convergence study, prepare the write-up, and rendered the motion-blur demonstrations.
