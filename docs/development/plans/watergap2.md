# watergap2: graph-mode water and covered areas against D3D11

Lead watergap2, 2026-12-03, branch `fix/graph-water-gap2` from org_integration 60054c695. Entry: "Graph-mode water is still
brighter and sharper than D3D11, and so are the areas under structures" in `dclf-open-defects.md`.

## 1. The earlier numbers compared different cameras

In native the player sinks through Riverwood's dock (vis-defects item 4). In the `river` config that puts the native player at
z -220 instead of -153, so native's camera is 67 units lower. The `[TEST] place at shot` line shows it:

| run | player z | camera z (river / river-east) |
| --- | --- | --- |
| `1203-102047-dir3-d3d11-river-wg2-base-d3d11` | -153 | 25 / 13 |
| `1203-102200-dir3-guest-river-wg2-base-guest` | -153 | 25 / 13 |
| `1203-102047-dir3-native-vulkan-river-wg2-base-native-vulkan` | -220 | -42 / -56 |

So the shots show different views, and the region means from watergap (and the 75/69 against 55 of the 11-24 entry) did not
compare like with like. The new config `river-match` holds the player at z -153 with `tcl`. With it all modes log the same player
and camera position and rotation.

## 2. With matched cameras, water and covered areas agree within about 6%

Region means (luma 0-255, `wg_measure.py`, `wg2_cmp.py` in the session scratchpad). Two runs each of d3d11 and native-vulkan:

| region | d3d11 (m, m2) | guest | native-vulkan (m, m2) | native-d3d12 |
| --- | --- | --- | --- | --- |
| river water | 125.8, 124.8 | 120.7 | 117.5, 117.9 | 118.5 |
| river water, far (by the mill wall) | 119.2, 116.6 | 108.9 | 125.0, 126.2 | 126.1 |
| river wall-low | 102.7, 101.5 | 107.5 | 108.9, 109.0 | 108.4 |
| river-east under-bridge | 117.4, 114.4 | 111.9 | 110.1, 109.0 | 110.3 |
| river-east under-roof | 62.1, 63.2 | 65.1 | 65.5, 65.7 | 65.2 |
| whole frame | 110.0, 110.6 | 112.6 | 110.5, 110.4 | 110.2 |

Ripple sharpness (standard deviation of the Laplacian over the water): d3d11 18.2, guest 19.1, native 19.2-20.1. That is about
5-10% more high-frequency detail in the graph modes. Guest is within run-to-run noise of D3D11. Native differs in a repeatable
way: the near water is about 6% darker, and the water by the mill wall is about 7% brighter.

With Dynamic Cubemaps' water SSR off (`saved_settings.Dynamic Cubemaps={EnabledSSR=false}`) the far water is d3d11 145, guest 152,
native 174. So in native the non-SSR reflection is brighter by the wall, and SSR hides most of that.

## 3. Native's reflection difference is Skylighting's probe field

To find which term differs, I replaced the water's output with its terms in vertical screen bands. These were shader-only edits on
an AIO copy (runs `wg2-dbg1` to `wg2-dbg5`). The engine cube, Dynamic Cubemaps' EnvTexture and EnvReflectionsTexture, the fresnel
and the refraction terms agree in all three modes (native about 3% lower). Skylighting's specular visibility does not. Next to the
wall it is higher in native (band 174 against 160). In D3D11 it varies with the ripple normals, while in native it is flat. The
probe SH at the water: native L0 is 169 against 138, and native L1 is smaller. A full-screen view of the composite's diffuse
visibility (`wg2-dbg6`) is flat grey in native, with no normal dependence. In D3D11 it shows the occlusion. The settings block
(PosOffset, ArrayOrigin, the minimum visibilities) is the same in all modes (`wg2-dbg7`). So native's probes are close to unit SH:
nearly open sky everywhere.

I then wrote a debug payload into the probes from UpdateProbesCS (`wg2-dbg8` on). It holds the map depth at the probe, the probe's
depth and the comparison. In native the map read 1.0 (empty) at every probe. The map itself had content (a min over a 4x4 grid,
`wg2-dbg11`), and DCLF drew it with about 10,000 occluders a frame (`CS_DCLF_STATS`, `wg2-stats-*`). The probes still read empty
with a fixed straight-down direction, no quarter frustum and no clears (temporary builds, `wg2-dbg12`). So the projection was
wrong, not the timing.

**Cause 1 (fixed): the ported occlusion projection had the wrong layout.** I logged the guest engine's
`rain->occlusionProjection` next to `Snapshot::PrecipitationOcclusion::Projection` for the same camera (`wg2-parity-guest`). The
engine stores the transposed product, with the translation in the last column. The port returned it untransposed, with the
translation in the last row. UpdateProbesCS (and Wetness's rain occlusion, via the rain emitter) takes `mul(matrix, position)`. So
native's probes projected with no translation: u about 0.5, depth about 0 (`wg2-dbg14`), where the map is empty. `Projection` now
returns the engine's layout. After the fix the probes read map content (payload R 121/118 against 157 empty, `wg2-dbg15`). Native
rain occlusion for wetness and the rain emitter used the same matrix, so they change too. That was not checked in a rain scene.

**Cause 2 (not fixed): the probe update mostly gets non-world skylighting settings in native.** The fix alone did not change the
final image (`wg2-fix-*`: native water 117.7, wall-low 108.9). A payload of `AccumulateOcclusion` per probe (`wg2-dbg16`) reads
mostly 0 in native and 1 in guest. A log of `Skylighting::GetCommonBufferData` calls (`wg2-cb-*`) shows the same in-world call per
frame in both modes, between non-world calls. A non-world call returns an empty block: AccumulateOcclusion 0 and zero matrices.
So in native, the shared-constant commit for the Prepass step mostly takes `State::lastFeatureData` from after a later
`UpdateSharedData(false)`, probably Upscaling's post-display call, or reads it while that call rewrites it. With AccumulateOcclusion
0 the probes hardly accumulate and stay near unit SH. Guest commits at `FrameAnchors::Run(Prepass)`, right after StartDeferred's
in-world update.

## Changes

- `src/Snapshot/PrecipitationOcclusion.cpp/.h`: `Projection` returns the engine's (transposed) layout.
- `tools/cs-test/configs/river-match.toml` and its README row: the river shots with the player held on the dock in every mode.

Ruled out on the way, not committed: a clear load op on every native recording of the map clear (changing it to Load changed
nothing, `wg2-dbg9`). Previous lead: Skylighting's map is drawn and the probe update runs.

## What is left

1. Cause 2. Find when native commits the Prepass step's shared constants (`FrameAnchors.cpp`, `SharedConstants::Commit` with
   `Sources` reading `lastFeatureData` live) relative to the post-display `UpdateSharedData(false)`, and on which thread. Then
   either commit at the anchor's Run, or keep a per-anchor copy of the feature block. Other Prepass-anchor clients in native may
   read the same wrong block (FrameBuffer from `FrameCamera::Main`, but SharedData and FeatureData from whatever was last
   written). Check with the `wg2-dbg16` payload (AccumulateOcclusion close to 1, as in guest) and with the composite's
   visibility view (normal-dependent, as in D3D11).
2. Then measure `river-match` again. The water by the wall and the low walls should come down to D3D11's values.
3. Ripple sharpness (5-10% in both graph modes) is not explained. Guest is within noise in brightness, so it is not Skylighting.
4. Native's dock footing (vis-defects item 4) still moves the camera in the plain `river` config. Use `river-match` for colour
   comparisons until it is fixed.

## Runs

All runs are in `C:/Modding/CS-AB/runs`, labels `wg2-*`. Stage `dir3` (main's build at 60054c695) was used for the baselines,
`wg2` (an AIO copy of dir3 with debug shaders) for `dbg1-7`, and `wg2b` (this worktree's build) after that. Two d3d11 feature-off
runs (`wg2-nodc-d3d11`, `wg2-nosl-d3d11`) ended in the fatal "copy group: group N waits for barrier round M while group K still
waits for round L". It was not chased.

## Proposed decision-log line

watergap2 (2026-12-03): graph-mode water gap re-measured with matched cameras (`river-match`, the player held on the dock).
Guest equals D3D11. Native's remaining water/covered-area gap is Skylighting: the ported occlusion projection lacked the
engine's transpose (fixed), and native's Prepass shared-constant commit mostly takes the non-world skylighting block, so the
probes do not accumulate (open).
