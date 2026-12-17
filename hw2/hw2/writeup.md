# HW2 timing and implementation notes

## Timings

The [timing table](timing_table.md) lists historical build and render times
in seconds for the 14 benchmark and hero scenes at 1920 × 1080 with eight
threads. The SAH and midpoint columns contain one run each, recorded
before the latest shading corrections and instancing. The brute-force
column is extrapolated from
300-second limited runs for five scenes; the other nine were not completed.
This is not the required three-run median, so those measurements should
not be presented as leaderboard-equivalent timings.

## BVH statistics

These counts were printed by the current renderer for the SAH builder,
using the scenes' normal geometry with a 1 × 1 image to avoid spending
time on pixel rendering. Depth counts the root as level 1. The printed
`build` time is the acceleration-build measurement for this diagnostic
run, not the full-frame render timing in the timing table.

| Scene | Primitives | Nodes | Leaves | Depth |
|---|---:|---:|---:|---:|
| Dragon | 869,860 | 306,075 | 153,038 | 25 |
| Stadium | 876,278 | 308,441 | 154,221 | 26 |
| Forest | 131,200 | 38,225 | 19,113 | 18 |
| Sponza | 262,266 | 86,729 | 43,365 | 26 |
| WhiteLands | 1,687,502 | 581,673 | 290,837 | 33 |
| BarcelonaPavilion | 142,860 | 50,203 | 25,102 | 28 |
| BarcelonaPavilionSunOnly | 142,860 | 50,203 | 25,102 | 28 |
| SanMiguel | 3,630,006 | 1,297,437 | 648,719 | 38 |
| Crown | 2,667,578 | 929,989 | 464,995 | 34 |
| Barbershop | 14,162,148 | 4,743,147 | 2,371,574 | 37 |
| BarbershopSunOnly | 14,162,148 | 4,743,147 | 2,371,574 | 37 |
| Chess | 50,079 | 16,193 | 8,097 | 19 |
| FishyCat | 3,522,381 | 1,220,717 | 610,359 | 32 |
| AtticCloseup | 137,780 | 48,339 | 24,170 | 25 |

The top-level counts include one primitive per instance rather than one
per repeated triangle. Forest uses 128 instance draws and stores 113,022
triangles in shared local BVHs (39,114 local nodes); BarcelonaPavilion
uses 20,701 instance draws, 127,345 shared triangles and 43,832 local
nodes. `--no-accel` traverses the same shared meshes without either BVH.
At 16 × 9 pixels, Forest's accelerated and brute-force PNG hashes matched.

Selected **post-instancing** full-resolution SAH runs on the same macOS
machine (one run, eight threads; not leaderboard medians):

| Scene | Build (s) | Render (s) | Reference RMSE |
|---|---:|---:|---:|
| Forest | 0.215 | 2.091 | 0.00970 |
| BarcelonaPavilion | 0.280 | 138.369 | 0.01554 |
| BarcelonaPavilionSunOnly | 0.279 | 8.299 | 0.01400 |
| FishyCat | 5.057 | 5.865 | 0.01326 |

## Extra credit demonstrations

`ExtraCreditShadows` compares the required opaque blocker with a tinted
glass shadow. `ExtraCreditNormalMap` compares a flat UV-mapped quad with
its tangent-space normal-mapped version. Both render pairs are under
`renders/1_Whitted/1_TestScenes/`; their sources are in
`scenes/1_Whitted/ExtraCredit.cpp`. Forest, BarcelonaPavilion, SanMiguel,
and FishyCat exercise two-level BVH instancing; Forest, both Barcelona
variants and FishyCat were compared against reference renders after
instancing and passed at full resolution.

## Difficulties and correctness checks

The most difficult mismatch was a partially transparent surface whose
opaque mirror contribution was being added to its Fresnel reflection. A
reference trace through Dragon exposed the difference; changing the glass
reflection weight brought a depth-limited pixel into agreement and made
both BarcelonaPavilion renders pass the reference threshold. Ray-origin
offsets also mattered on the dragon's dense glass mesh: reducing them
from 0.0002 m to 0.0001 m brought successive refracted hit points into
line with the reference trace. Two other problems were a curved emissive
mesh treated like a flat panel (FishyCat's reflector), and light leaking
through the back side of an emissive panel seen in Crown's mirror.

At the scenes' own resolutions, `tools/compare.py` currently reports
229 of 231 matching-reference PNGs passing the 0.020 RMSE threshold,
including both 96-frame movies. All 25 test still/debug images pass, as
do 2 of 3 benchmark scenes and 10 of 11 hero scenes. The outstanding
images are Dragon (RMSE 0.02414) and WhiteLands (RMSE 0.02108). The
corrected renderer should be timed again before using the old table as a
performance comparison.
