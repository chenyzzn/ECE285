# ECE/CS 285 HW2: GauchoRT — a Whitted ray tracer

Yuchen Chen

| Earlier render | Revised render |
| --- | --- |
| ![Original Barcelona Pavilion render](renders/1_Whitted/3_HeroScenes/BarcelonaPavilion.png) | ![Updated Barcelona Pavilion render](renders/1_Whitted/3_HeroScenes/BarcelonaPavilion_updated.png) |

## Setup

I used C++17 and CMake on macOS with Apple clang. From `hw2/`, the folder
containing `scenes/`, `models/`, `textures/`, and `renders/`, I tested:

## Renders and results

1. **Test scenes:** `renders/1_Whitted/1_TestScenes/` contains the camera,
   primitive, shader, lighting, cutout, environment, and refraction checks.
   It also contains 96 PNG frames each for `MoleculeMovie/` and
   `FunWithRefractionMovie/`, plus `MoleculeMovie.mp4` and
   `FunWithRefractionMovie.mp4`. The 217 PNGs with matching references in
   this tier pass `tools/compare.py` at its 0.020 RMSE threshold. Debug
   images such as `Spheres_raydir.png` are included.

2. **Benchmarks:** `renders/1_Whitted/2_BenchmarkScenes/` contains Dragon,
   Forest, and Stadium. I kept earlier images as `<scene>.png` and the
   revised Dragon and Forest as `<scene>_updated.png`. Forest improves from
   RMSE 0.01078 to 0.00970; Dragon improves from 0.07489 to 0.02414 but
   still exceeds 0.020. Stadium passes.

3. **Hero scenes:** `renders/1_Whitted/3_HeroScenes/` retains the earlier
   `<scene>.png` files and uses `<scene>_updated.png` where a revised render
   was saved. The updated BarcelonaPavilion, BarcelonaPavilionSunOnly,
   Barbershop, BarbershopSunOnly, Crown, FishyCat, and SanMiguel images pass
   reference comparison. Sponza, Chess, and AtticCloseup also pass. The
   saved `WhiteLands.png` is the earlier render (RMSE 0.04550); a later
   diagnostic render improved it to 0.02108 but was not retained under an
   `_updated.png` filename, so it still does not pass.

Choosing `_updated.png` when available yields **229 passing images out of
231 reference-matched PNGs**; Dragon and WhiteLands are the remaining
failures. The plain `<scene>.png` files deliberately preserve earlier
versions, so comparing that folder without selecting the updated files
reports the earlier failures. The submitted movie MP4s and frames are in
`renders/1_Whitted/1_TestScenes/`.

## Coverage

| HW2 grading requirement | Implementation and checks |
| --- | --- |
| Camera and pixel loop | One pinhole ray per pixel center, camera frame, debug AOVs, and tiled pixel loop in `src/rt.cpp`; `Spheres_raydir.png`. |
| Spheres and triangle meshes | Object-space sphere/ellipsoid intersection, triangle intersection, interpolated shade context and UVs; `Spheres`, `Ellipsoids`, `Bunny`. |
| Lights and shadows | Point, directional, spot, and emissive stand-in lights; hard shadow rays and cutouts; `CornellBox`, `Skylight`, `Cutout`. |
| Whitted illumination | Ambient, diffuse, Phong highlight, and emitted radiance; `WhittedSpheres`, `GlossySweep`. |
| Reflection and refraction | Fresnel reflection, Snell refraction, total internal reflection, and depth limits; `FunWithRefraction`, `Nested`, `Dragon`. |
| Shaders, cutouts, environment | Bound surface/cutout callbacks, texture lookup and lat-long environment on misses; `Earth`, `Cutout`, `Skylight`. |
| BVH | Midpoint and SAH builders, traversal, and brute-force comparison; `Forest` and BarcelonaPavilion demonstrate two-level instancing. |
| Threads and timing | Tile workers and `TIME <scene> build=... render=... total=... threads=...`; Forest images matched with 1 and 8 threads and between SAH, midpoint and brute force at reduced size. |
| Timing and write-up | [Historical timing table](timing_table.md), [BVH statistics, post-instancing measurements and difficulties](writeup.md); limitations below. |
| Build and documentation | Tested commands above, figures and deliverables here, and AI-use statement below. |

## Timing and what was hard

The [timing table](timing_table.md) has SAH and midpoint build/render
measurements for all 14 benchmark and hero scenes, taken **before** the
latest shading and instancing changes. It has 300-second brute-force
whole-frame estimates for only five scenes. These are single builder runs,
not the requested three-run medians; the other nine brute-force estimates
are still missing. [The write-up](writeup.md) records current SAH BVH
primitives, nodes, leaves, and depth for every scene, as well as selected
full-resolution post-instancing timings. These measurements are not a
leaderboard rank.

The hardest debugging work was separating a glass surface's Fresnel
reflection from an incorrect additional mirror contribution. A Dragon
pixel trace against the reference revealed the wrong weight. Secondary-ray
origin offsets also changed which triangles were reached deep inside the
glass mesh. Other mismatches came from treating FishyCat's curved emissive
reflector as a flat panel and showing the back of an emitting panel in a
Crown reflection. Those corrections brought six previously failing
benchmark/hero renders below the comparison threshold; Dragon and
WhiteLands still need work.

## Extra credit attempted

- **Tinted transparent shadows:** `rtTintedShadows(1)` lets a
  shadow ray continue through glass carrying its transmission and color.
  The standard HW2 scenes retain opaque hard shadows by default. Run
  `./build/gauchoRT ExtraCreditShadows` for the opaque/tinted pair in
  `scenes/1_Whitted/ExtraCredit.cpp`.

  | Opaque shadow | Tinted shadow |
  | --- | --- |
  | ![Opaque glass shadow](renders/1_Whitted/Extra/ShadowsOpaque%28Extra%29.png) | ![Tinted glass shadow](renders/1_Whitted/Extra/ShadowsTinted%28Extra%29.png) |

- **Tangent-space normal mapping :** `rtNormalMap(handle, strength)`
  perturbs the shading normal using `dPdu`, `dPdv`, and a linear RGB normal
  map. `./build/gauchoRT ExtraCreditNormalMap` generates its PFM map under
  `renders/` and draws a flat and mapped UV quad for comparison.

  | Flat normal | Normal mapped |
  | --- | --- |
  | ![Flat normal](renders/1_Whitted/Extra/NormalFlat%28Extra%29.png) | ![Tangent-space normal map](renders/1_Whitted/Extra/NormalMapped%28Extra%29.png) |

- **Instancing with a two-level BVH:** repeated mesh draws share
  one local BVH; instance transforms and bounds live in the world BVH.
  `Forest`, both BarcelonaPavilion variants, `SanMiguel`, and `FishyCat`
  demonstrate it. Forest's world-BVH primitive count decreased from
  7,364,480 baked primitives to 131,200; BarcelonaPavilion's from
  20,671,554 to 142,860. The [write-up](writeup.md) includes the shared
  triangle counts and current BVH statistics. These are attempted
  extra-credit items, not guaranteed awarded points.

The four displayed extra-credit figures are curated copies under
`renders/1_Whitted/Extra/`. The two demo commands themselves write images
named `ExtraCreditShadows*.png` and `ExtraCreditNormal*.png` under
`renders/1_Whitted/1_TestScenes/`; those generated images can be copied
into the figure folder if the demonstrations are rerun.

## AI-use

I used AI to review grading requirements, inspect reference-image differences 
and trace logs, help debug the renderer, and prepare documentation. I verified the
changes by building the C++ project, proposing and editing rendering scenes, and comparing
images.
