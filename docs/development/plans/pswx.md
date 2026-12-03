# pswx: Physical Sky's untested graph paths (2026-12-03)

Entry: "Physical Sky's lightning, storms, voxel clouds, local NDF, middle and cirrus layers and clouds in water reflections are
untested on the graph." Base: org_integration 8e6024e2e, branch `test/physsky-weathers`.

## Result

| Path | Config | Graph against D3D11 |
| --- | --- | --- |
| Lightning | `clouds-lightning` | Matches once the strike is the same (below). |
| Storms | `storm-tamriel` (haze, 2026-12-03) | Ran in all four modes there and matched; not repeated. |
| Middle and cirrus layers | `clouds-layers` | Sky cells match within 0.5; each layer's share is within 2-3 of D3D11's. |
| Local cloud map | `clouds-assets` | Same shape and place; the dense part about 8 brighter. |
| Voxel clouds | `clouds-assets` | Were unshadowed: fixed. About 16 brighter left. |
| Voxel noise | `clouds-assets` | Same as voxel clouds. |
| Clouds in water | `clouds-water` | Cloud reflections match. Dark blotches on the lake are not Physical Sky's. |

Region means are Rec. 709 luma of rectangles (scratchpad `pswx/grid.py`, a 6x4 grid, and fixed boxes). The scene has the save's
guard fight: arrows, blood and a dust puff land in some cells, so the max cell difference is not the measure.

### Lightning

`clouds-lightning`: Whiterun at 13:00 in 0010A241 (the default pack's storm with lightning, set before coc), time stopped, AI off.
Automatic strikes are off (rate 0), the cloud wind is stopped, and `call physicalsky.lightning=4242` starts one discharge.
1024 strokes of 5 ms make a steady flash of about 5 s. Shots: `storm`, `flash`, a 30-frame burst, `flash-back`.

The first runs struck in different places per mode, for three reasons, all test-side:

- the cloud field moves with real time (the wind), and the GPU source query takes the first candidate with cloud;
- the seed was set at the request, and frames before the event drew more randoms;
- the query hashes the event generation, and the weather's automatic strikes before the rate-0 step counted differently.

With the wind stopped and the seeded event made generation 1, every mode logs the same strike: `lightning 1: seed 405862fb,
source -596 51182 39196, ground 54171 -977 37877, cloud discharge from the base, 99 segments` (runs `1203-174955` d3d11,
`1203-172322` guest, `1203-172440` native-vulkan, `1203-172554` native-d3d12, label `psw-b`; d3d11 in `psw-b` was rerun after a
copy group fatal, below). Flash minus storm, whole frame: d3d11 +11.8, guest +14.7, native-vulkan +14.3, native-d3d12 +13.0; the
sky top-left +10.1, +10.7, +10.3, +9.5. Flash grids against D3D11: medians -0.5, -0.9, -2.7. The bolt is drawn at the same place
in every mode.

The flash burst has some flickering tiles in d3d11 and guest and none in native: the 5 ms strokes against frame lengths. Not a
defect of the lightning; native averages the pulse over the snapshot step.

### Middle and cirrus layers

`clouds-layers`: 0010A245 (a broken middle layer), camera pitched up 40. Shots `layers`, `no-middle` (middle off), `no-cirrus`
(cirrus off too). Top sky cells (rows 1-2, columns 3-7 of 8x6), runs `psw-a`:

| | d3d11 | guest | native-vulkan | native-d3d12 |
| --- | --- | --- | --- | --- |
| layers | 191.9 | 192.4 | 192.4 | 192.1 |
| middle's share (layers - no-middle) | -1.0 | -0.9 | -3.2 | -3.4 |
| cirrus's share | -1.1 | 0.0 | +1.0 | +1.7 |

The middle layer is visible in the shots and goes away in every mode. Cirrus is faint in this weather; SkyrimClear's strong
cirrus already matched within 1 in `clouds-sky` (psclouds).

### Voxel clouds and local cloud maps

No assets ship. `tools/cs-test/data/make_ps_assets.py` writes `data/ps-assets`: a voxel cumulus (`VoxelClouds/TestCumulus`, merged
spheres, 64x64x40 Modeling and packed distance volumes) and a banded local cloud disc (`LocalNdf/TestDeck`). `clouds-assets`
copies them in (`game.data_files`), sets SkyrimClear before coc, then places the voxel cloud 2.4 km north (`voxel`), turns on the
voxel noise (`voxel-noise`) and adds the local deck to the north-west (`local`). The placements' worldspace is Tamriel: `coc
Whiterun` lands outside the walls.

**Defect found and fixed:** the graph modes drew the voxel cloud bright white with contour rings: unshadowed. The lighting cache
(t85) was made only by D3D11's renderer (`VoxelCloudManager::UpdateLighting`), so the graph had no target; and `PlanLighting`
spent its one full rebuild on frames whose adopted registration bound none. `b822918e5`: the manager makes the cache with its
placements (`EnsureLighting`, from `Update`), and the clouds client calls `InvalidateLighting` whenever the adopted registration's
target changes and plans only while one is bound.

Voxel cloud box (x 0.47-0.60, y 0.55-0.72), luma:

| | d3d11 | guest | native-vulkan | native-d3d12 |
| --- | --- | --- | --- | --- |
| before (`psw-b`) | 155.5 | 232.9 | 231.6 | 232.0 |
| after (`psw-d`) | 154.6 | 171.2 | 171.4 | 171.0 |
| local deck (x 0.02-0.12, y 0.42-0.6), after | 168.7 | 176.1 | 176.2 | 177.0 |
| open sky | 180.6 | 179.8 | 179.5 | 180.5 |

**Left:** the dense clouds stay brighter in every graph mode, the voxel cloud by about 16 and the local deck by about 8; the
graph deck looks softer, with less dark self-shadow low in it. Sky and thin clouds match. Not the cause (`pswx-x*` runs, d3d11
and guest): cascade shadows off (voxel 155.4/171.4, deck 168.8/176.2), multiple scattering off (deck 143.6/157.5: the gap grows),
ambient off (voxel 147.7/165.0, deck 162.7/171.6). So it is the single-scattered sunlight through dense cloud: the light
transmittance (the shadow volume and its history resample, or the voxel cache lookup) or the trace's reconstruction. **Next:**
a one-frame GPU snapshot of `texShadowVolume` and the voxel lighting cache, guest against D3D11, at the `voxel` shot.

### Clouds in water

`clouds-water`: Lake Ilinalta from Bleak Falls Barrow (setpos 1875 -47096 8497, looking west), SkyrimCloudy_A before coc. The
clouds over the mountains read 173.5 / 177.3 / 177.4 / 177.9 and open lake 108.6 / 109.7 / 109.8 / 110.4 (`psw-e`); the
reflected clouds look alike.

Two differences that are not Physical Sky's, seen and not chased:

- The lake carries dark blotches in every graph mode that D3D11 does not draw (the `lake-down` shot). They stay with Physical
  Sky inactive (guest with Cloud Shadows off at boot, shot taken while the features still compiled, `psw-ncs2`), so they come
  from the water's reflection on the graph.
- The player is not drawn in the graph modes at that spot (both shots; the place log has the same player and camera in every
  mode). D3D11 draws him. The Riverwood and Whiterun shots draw the player in every mode.

## Copy group fatal, again

`1203-172239-pswx-d3d11-clouds-lightning-psw-b` (kept): "copy group: group 242 waits for barrier round 209 while group 240 still
waits for round 207", 205 frames after world-ready, D3D11, builds saturating the CPUs. Matches the D3D11-only entry; noted there.

## Changes

| Commit | What |
| --- | --- |
| `034b6db27` | `call physicalsky.lightning=<seed>`; each promoted source and the chosen query candidate logged |
| `694d06510` | a seeded event is generation 1 and drops an older ground pick |
| `b822918e5` | fix: voxel cloud lighting on the graph |
| (this commit) | configs `clouds-lightning`, `clouds-layers`, `clouds-assets`, `clouds-water`; `data/ps-assets` and its writer; notes |

## Proposed decision-log line

pswx (2026-12-03): Physical Sky's remaining paths now have graph configs (clouds-lightning with a seeded strike, clouds-layers,
clouds-assets with synthetic voxel and local cloud assets, clouds-water at Lake Ilinalta). Lightning, layers, local maps and
water reflections match D3D11; voxel clouds were unshadowed on the graph (no lighting cache target) and are fixed (b822918e5).
Dense clouds stay 8-16 brighter on the graph (single scattering through dense cloud; next: snapshot the shadow volume).
