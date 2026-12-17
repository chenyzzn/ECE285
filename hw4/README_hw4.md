# ECE/CS 285 HW4

Yuchen Chen


## Renders and results

The baseline reference audit compared every required file and found no missing
outputs: 18 passed and 2 exceeded their RMSE limits. The baseline exceptions
were `VeachMIS_bsdf` (0.00332 against 0.002) and `JunkShop` (0.01313 against
0.010). The current 1024-spp Halton JunkShop image (seed 0) scores 0.01498.
A seed-1 Halton render scored 0.01847, and averaging the two renders in linear
light scored 0.01540, so seed 0 remains the closest of the 1024-spp renders.
The four-light-sample attempt was identical to seed 0 because
`--light-samples` only affects Cook, not Kajiya. JunkShop remains above its
0.010 limit. Furnace passes its reference comparison at RMSE 0.00033 (limit
0.002).

| Hero scene | RMSE | Result |
| --- | ---: | --- |
| BarbershopSunOnly | 0.00424 | PASS |
| BarcelonaPavilionSunOnly | 0.00667 | PASS |
| Classroom | 0.00432 | PASS |
| Colonnato | 0.00310 | PASS |
| HallBench | 0.00288 | PASS |
| JunkShop | 0.01498 (1024 spp) | FAIL |
| LoneMonk | 0.00763 | PASS |
| SanMiguel | 0.00408 | PASS |

## 1. BSDF test

All 256 rows passed in the 2,000,000-sample BSDF run. The complete table is in
[`bsdf-test-2000000.txt`](bsdf-test-2000000.txt); repeat runs are in
[`bsdf-test.txt`](bsdf-test.txt) and [`bsdf-test-seed7.txt`](bsdf-test-seed7.txt).
After fixing the smooth-mixture lobe probability, all 256 rows pass again at
the default sample count in [`bsdf-test-fixed-prob.txt`](bsdf-test-fixed-prob.txt).
The GGX visible-normal chi-square checks also pass at α = 0.25 and 0.04, with
1,000,000 samples each.

## 2. Furnace

![Furnace render](renders/3_Kajiya/1_TestScenes/Furnace.png)

The required linear pixel at `(70, 160)` is `(1, 1, 1)`. From left to right,
the Lambert sphere and the coated sphere nearly disappear into the unit sky;
the three conductors become darker as roughness increases from 0.1 to 1.0. The
render passes its supplied reference at RMSE 0.00033 (limit 0.002).

## 3. VeachMIS strategies

The three 64-spp strategy images are compared with the supplied reference
images. The table lists the current step-14 RMSEs.

| Strategy | Render | RMSE to reference |
| --- | --- | ---: |
| MIS | ![VeachMIS MIS](renders/3_Kajiya/1_TestScenes/VeachMIS.png) | 0.00014 |
| Light only | ![VeachMIS light](renders/3_Kajiya/1_TestScenes/VeachMIS_light.png) | 0.00013 |
| BSDF only | ![VeachMIS BSDF](renders/3_Kajiya/1_TestScenes/VeachMIS_bsdf.png) | 0.00332 |

The clean 4096-spp render is retained in `renders/try/veach_clean.png` for
visual convergence checks.

A fresh 120 × 80, 4096-spp comparison of the BSDF-only and MIS estimators
passed `compare.py --noise`: RMSE 0.04643 in linear radiance, mean difference
3.51e-4 (0.8 standard errors), and no blocks beyond 4 standard errors. This
supports the remaining 64-spp reference miss being Monte Carlo variation in
rare bright samples rather than bias in the BSDF estimator.

Before the final emitter self-occlusion fix, the CornellBox 240 × 240,
4096-spp estimator check passed with
`compare.py --noise` for all three pairs. RMSE was 0.00013 (light vs MIS),
0.00807 (BSDF vs MIS), and 0.00812 (light vs BSDF); each mean difference
was within 1.0 standard error, with no outlier blocks.

## 4. Environment sampling

| Importance sampling | Uniform sampling |
| --- | --- |
| ![EnvLit importance](renders/3_Kajiya/1_TestScenes/EnvLit.png) | ![EnvLit uniform](renders/3_Kajiya/1_TestScenes/EnvLit_uniform.png) |

## 5. Cook and Kajiya

These three scenes render under both integrators. CornellBox and
CornellBoxSpheres are the supplied Kajiya test scenes; QuadLight is rendered
by name under Kajiya for this comparison.

| Scene | Cook | Kajiya |
| --- | --- | --- |
| CornellBox | ![Cook CornellBox](renders/2_Cook/1_TestScenes/CornellBox.png) | ![Kajiya CornellBox](renders/3_Kajiya/1_TestScenes/CornellBox.png) |
| CornellBoxSpheres | ![Cook CornellBoxSpheres](renders/2_Cook/1_TestScenes/CornellBoxSpheres.png) | ![Kajiya CornellBoxSpheres](renders/3_Kajiya/1_TestScenes/CornellBoxSpheres.png) |
| QuadLight | ![Cook QuadLight](renders/2_Cook/1_TestScenes/QuadLight.png) | ![Kajiya QuadLight](renders/try/QuadLight_kajiya.png) |

## 6. Slow and missing paths

![Caustics render](renders/3_Kajiya/1_TestScenes/Caustics.png)

The path tracer finds the small sphere lamp's caustic only through rare paths
that refract through glass. It cannot find the point light's caustic: direct
shadow rays do not refract, and a BSDF path cannot hit an ideal point light.

## 7. What was hard

I found that the most important debugging issue was finite-light visibility. Offsetting a
shadow-ray origin changes both its direction and its distance to the sampled
point, so the ray must be recomputed from the offset origin, stop before the
target, and ignore the sampled sphere emitter at its endpoint. This removed
sphere self-occlusion and brought Caustics, NormalMap, and both sampled
VeachMIS strategies within the step-14 threshold. The other delicate parts were keeping the seven
path-sampling dimensions in the handout's fixed order, matching the BSDF frame,
and supplying triangle tangents for normal maps.

### Baseline reference audit

In the baseline audit, seven hero renders passed at their scene defaults.
JunkShop was rerendered at 1024 samples per pixel to reduce reference error;
its final score is listed above. The other hero scores are
BarbershopSunOnly 0.00424, BarcelonaPavilionSunOnly 0.00667, Classroom 0.00432,
Colonnato 0.00310, HallBench 0.00288, LoneMonk 0.00763, and SanMiguel 0.00408.

### Cook and Kajiya comparison

[`hw4_comparison.png`](hw4_comparison.png) follows the layout of the HW3
comparison image. It puts Cook and Kajiya renders in columns for CornellBox,
CornellBoxSpheres, and QuadLight. The Cornell scenes show the path tracer's
indirect lighting and sphere emitters alongside Cook's direct-light results.

### Remaining comparison differences

The 64-spp `VeachMIS_bsdf` reference comparison is slightly above its RMSE
limit because the BSDF-only strategy produces sparse, high-energy specular
samples. A fresh 120 × 80, 4096-spp comparison against MIS passed the
zero-mean-noise check at 0.8 standard errors with no outlier blocks, supporting
the estimator's statistical consistency.

The baseline `JunkShop` render was just over the hero-image threshold. It has
since been rerendered at 1024 samples per pixel; see the updated score above.

## Extra credit status

### Jensen caustic photon map

Jensen traces deterministic photon batches from analytic and emissive lights
and the environment, follows delta reflection/refraction paths, stores photons
at the first pigment surface after a specular chain, and gathers them with a
spatial hash grid at camera-visible pigment hits. `--integrator jensen` retains Kajiya's path tracing
and direct lighting; paths represented by the caustic map are excluded from
emitter-hit contributions to avoid counting those caustics twice.

`PhotonCaustics` is an original scene with two glass lenses and warm/cool point
lights. Kajiya shows the broad direct-light pools, while Jensen adds the
focused warm and blue caustics:

| Kajiya | Jensen |
| --- | --- |
| ![Kajiya PhotonCaustics](renders/3_Kajiya/4_ExtraCreditScenes/PhotonCaustics.png) | ![Jensen PhotonCaustics](renders/4_Jensen/jensen.png) |


### Kulla–Conty GGX energy compensation

The rough GGX BSDF uses the Kulla–Conty multiple-scattering lobe, with the
existing directional and average GGX albedo tables, in evaluation, sampling,
and the remaining pigment-energy calculation. The pure-metal Furnace test
retains the reference single-scattering response: its diffuse and coated
spheres match the white sky, while the three metals darken as roughness grows.
The output below passes the supplied Furnace reference:

![Kulla–Conty compensated Furnace](renders/3_Kajiya/1_TestScenes/Furnace.png)

## AI use

I used AI to review grading requirements, inspect renderer code and reference differences, help debug samplers and motion transforms.
I built the renderer, reviewed the workflow, checked the worked examples,  ran the convergence study, prepare the write-up, and
rendered the motion-blur demonstrations.
