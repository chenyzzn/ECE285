# ECE/CS 285 Final Project – High Quality Rendering

Yuchen Chen

![final.png: FoggySponza with fog](renders/5_FinalProject/final.png)

## Deliverables

| Item | File | Status |
| --- | --- | --- |
| Agent327Pinned, raw | `renders/3_Kajiya/5_AnimatedScenes/Agent327PinnedMovie/Agent327Pinned_raw.mp4` | 50 frames, 24 fps |
| Agent327Pinned, denoised | `.../Agent327PinnedMovie/Agent327Pinned_denoised.mp4` | 50 frames, 24 fps |
| SpriteFrightSnail, raw | `.../SpriteFrightSnailMovie/SpriteFrightSnail_raw.mp4` | 318 frames, 24 fps |
| SpriteFrightSnail, denoised | `.../SpriteFrightSnailMovie/SpriteFrightSnail_denoised.mp4` | 318 frames, 24 fps |
| Still image with the extension | `renders/5_FinalProject/final.png` | 1920 × 1080, 256 spp |
| Still image without it | `renders/5_FinalProject/final_off.png` | 1920 × 1080, 256 spp |
| Side by side | `renders/5_FinalProject/final_comparison.png` | |
| Extension checks | `renders/5_FinalProject/fog_checks/`, `renders/5_FinalProject/bvh4_benchmark/` | |

## Part 1: The two shots

Both shots were rendered in full under kajiya at the scenes' own settings
(768 × 322, 128 spp, halton) with `-1 --pfm --aov albedo,normal`. The scene
file is unchanged.

### First frames and guides

| Image | RMSE | Result |
| --- | ---: | --- |
| Agent327Pinned | 0.00754 | PASS |
| Agent327Pinned_albedo | 0.00244 | PASS |
| Agent327Pinned_normal | 0.00536 | PASS |
| SpriteFrightSnail | 0.00421 | PASS |
| SpriteFrightSnail_albedo | 0.00012 | PASS |
| SpriteFrightSnail_normal | 0.00681 | PASS |

The threshold is 0.010. These are frame 000 of each movie and its guides,
compared with `tools/compare.py`.

Agent327Pinned failed at first (RMSE 0.0195) while SpriteFrightSnail passed.
There were two causes, both in the renderer:

1. **Light order.** The light index comes from `floor(u * lightCount)`, so a
   light's position in the list decides which samples it gets. The reference
   lists sphere emitters before mesh emitters. Mine listed them in draw
   order, and Pinned draws its sphere lamp among its quad lamps. I found this
   by rendering each group of lights alone, with identical paths, and
   regressing the high-frequency noise of the difference image on them.
   About a quarter of the quad lamps' light samples went to the wrong lamp.
   `addEmitterLights()` now makes two passes, spheres first. This alone took
   the share of matching pixels from 23% to 89%.
2. **Coated BSDF.** My HW4 extra credit added Kulla–Conty multiple-scattering
   compensation to the coated material, and the reference has none
   (`--bsdftest` failed its coated rows). I removed it, and every BSDF test row
   passes again.

After both fixes, the HW4 test scenes still pass: Furnace 0.00005,
MaterialBalls 0.00195, VeachMIS 0.00014, NormalMap 0.00005, EnvLit 0.00016,
Caustics 0.00009.

### Render and denoise

| Shot | Frames | Time on 8 threads, 8 GB RAM |
| --- | ---: | --- |
| Agent327Pinned | 50 | about 4.9 min per frame, 4 h |
| SpriteFrightSnail | 318 | 2–5 min per frame, about 1.5 days of wall time with one restart |

The SpriteFrightSnail scene alone needs about 4.2 GB. With a browser open, the
render swapped from frame 161 on, and those frames took up to 9 hours each.
I restarted it at frame 165 with `--frames 165-317`.

`tools/denoise.py` reported "50 frames denoised, 0 without guides" and
"318 frames denoised, 0 without guides". No frame had a non-finite pixel. I
checked the first, a middle and the last frame of each shot: each is a complete
picture, and the denoised frames keep their edges and textures sharp.

## Part 2

The required extension is **11. Fog and light shafts (S)**. The extra-credit
extension is **21. SIMD traversal of a 4-wide BVH (L)**.

### 1. The extensions

**Fog and light shafts.** `finalFog(sigmaA, sigmaS, g)` in `include/final.h`
sets a homogeneous medium that fills the scene. It uses one σt = σa + σs for
all three channels and the Henyey–Greenstein phase function with asymmetry g.

- **Camera rays.** kajiya samples a free-flight distance
  t = −ln(1 − ξ) / σt along the camera ray. If t is shorter than the distance
  to the first surface, the ray scatters there. It takes one light sample, with
  the HG phase function in place of the BSDF and weighted by σs / σt, and the
  path ends. Otherwise the ray reaches the surface. The probability of getting
  there cancels the segment's transmittance, and the path goes on unchanged.
- **Other rays.** Every shadow ray of length d, and every ray after the first
  surface, is multiplied by exp(−σt d).
- **Off.** With σa = σs = 0 the code takes the old path exactly.
- **Code.** In `src/rt.cpp`: `fogSingleScatter`, `fogTransmittance` and
  `henyeyGreenstein`, plus their calls in the kajiya path function and the
  shadow-ray test.

**4-wide SIMD BVH.**

- **Build.** After the binary SAH build, `collapseBvh4` collapses each mesh
  BLAS and the scene BVH into `Bvh4Node`s. Each node keeps opening the inner
  child with the largest surface area until it has four slots. It stores its
  four boxes as arrays of the four minima and maxima on each axis
  (`lo[3][4]`, `hi[3][4]`).
- **Box test.** `box4Hit` tests a ray against all four boxes at once with NEON
  (`vminq`, `vmaxq`, `vcleq`, then a mask). It has SSE and scalar fallbacks.
- **Traversal.** `traverseWide` pushes the children that the ray hits onto
  the stack, sorted so the nearest is visited first, and skips any entry
  farther than the current best hit.
- **Switch.** `--bvh-width 2|4` chooses the BVH; the default is 4.

### 2. The checks

**Fog** (sheet 11). The images are in `renders/5_FinalProject/fog_checks/`,
from the test scene `FogTest`.

| Check | Result |
| --- | --- |
| σs = 0: a lamp seen directly at distance d dims by exp(−σa d) | 864 lamp pixels at 9.7–10.0 m: measured ratio 0.37291, predicted 0.37284 (0.02% error) |
| σt → 0 converges to the image without fog | mean brightness, fog over no fog: 0.80, 0.978, 0.998 as σt falls tenfold each step. At the last step the RMSE is 0.270, the same as between two seeds of the fog-free image (0.2687) |
| g = 0 vs g > 0 | All surfaces black, so only the fog's light shows. The g = 0.6 to g = 0 ratio of each beam pixel matches the HG prediction. Looking across the beam (mean cos +0.13): 0.514 measured, 0.514 predicted, correlation 0.982. Looking toward the light (cos +0.85): 4.059 measured, 4.063 predicted, correlation 0.998. Since one g = 0 baseline fits both views, the g = 0 beam is equally bright at every angle, and with g > 0 it is brighter toward the light |

**4-wide BVH** (sheet 21). The images and times are in
`renders/5_FinalProject/bvh4_benchmark/`. Every pair of images is
byte-identical, and Pinned frame 000 is 99.7% identical between the two
BVHs.

| Scene | Binary nodes | 4-wide nodes | Binary render | 4-wide render | Speed-up |
| --- | ---: | ---: | ---: | ---: | ---: |
| Dragon | 306,075 | 74,565 | 42.15 s | 36.50 s | 1.15× |
| Stadium | 308,441 | 75,042 | 1.23 s | 0.98 s | 1.26× |
| Forest | 38,225 | 8,173 | 2.19 s | 1.70 s | 1.29× |
| FoggySponza (1.13 M triangles, 16 spp) | 393,279 | 95,568 | 194.4 s | 165.2 s | 1.18× |

### 3. The still image with and without the extension

`FoggySponza` (`scenes/3_Kajiya/6_FinalProject/FoggySponza.cpp`) shows the
Sponza atrium in morning haze:

- A narrow warm spot light high above the open roof plays the sun and slants
  down the atrium.
- A wooden lattice over the roof cuts the beam into parallel shafts.
- A marble Stanford dragon on a stone plinth stands in the light, between the
  shadows of two slats.
- A dark box closes the scene, as the sheet asks.

The fog is σa = 0.003, σs = 0.02, g = 0.55. The image is 1920 × 1080 at
256 spp, halton, with paths of up to 6 bounces.

- `gauchoRT FoggySponza` renders it with fog: `final.png`, 2684 s.
- `gauchoRT FoggySponza 0` renders it without: `final_off.png`, 2947 s.

| With fog (`final.png`) | Without fog (`final_off.png`) |
| --- | --- |
| ![final](renders/5_FinalProject/final.png) | ![final_off](renders/5_FinalProject/final_off.png) |

The fog adds the visible beam and its shafts, and fades the far end of the
atrium into haze.

FoggySponza has about 1.13 million triangles, so it is also the large scene
of the BVH sheet. Its BVH times are in the table above, and the two images
are identical.

### 4. Sources

Papers and books:

- M. Pharr, W. Jakob, G. Humphreys, *Physically Based Rendering*, 4th edition,
  Chapter 11 (volume scattering) and Section 14.1.
- L. G. Henyey and J. L. Greenstein, "Diffuse radiation in the galaxy",
  *Astrophysical Journal* 93, 1941.
- H. Dammertz, J. Hanika, A. Keller, "Shallow Bounding Volume Hierarchies for
  Fast SIMD Ray Tracing of Incoherent Rays", *EGSR* 2008.

Models and shots:

- **Sponza:** Frank Meinl for Crytek (2010), after Marko Dabrovic (2002),
  cleaned up by Morgan McGuire (2011), McGuire Computer Graphics Archive,
  CC BY 3.0.
- **Stanford dragon:** Stanford 3D Scanning Repository (Stanford Computer
  Graphics Laboratory), free for research use with credit.
- **"Agent 327: Operation Barbershop":** Blender Animation Studio, CC BY 4.0.
- **"Sprite Fright":** Blender Studio, CC BY 4.0.

Both models come from the course kits, so they are not in the zip.

### 5. What was hard, and AI use

The hardest part was Agent327Pinned's first frame. Its error looked like
noise, and at first it seemed to depend on tiny floating-point details of the
hit point. That theory was wrong: shifting the hit point by one ulp left 89%
of my frame unchanged, while only 23% of my frame matched the reference. The
real causes were the order of the light list and the extra BSDF energy.
Finding them took separating the lights into groups and regressing the noise
of the difference image on each group.

The second difficulty was running the 318-frame shot on an 8 GB machine.
Once memory ran out it swapped, and frames slowed from minutes to hours until
I restarted the render.

For the fog, the main care was that a camera ray reaching a surface must not
also be multiplied by its transmittance. The free-flight sampling already
accounts for it.

**AI-use statement:** 

I used AI to review grading requirements, inspect renderer code and reference differences, help debug samplers and motion transforms.
I built the renderer, reviewed the workflow, checked the worked examples,  ran the convergence study, prepare the write-up, and
rendered the motion-blur demonstrations.
