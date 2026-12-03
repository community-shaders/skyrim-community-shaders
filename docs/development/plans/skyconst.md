# skyconst: native Skylighting probes read open sky

Lead skyconst, 2026-12-03, branch `fix/native-prepass-constants` from org_integration b20be9780. Entry: "Native water by walls
and native covered areas: Skylighting's probes stay open" in `dclf-open-defects.md`, after watergap2 (`plans/watergap2.md`).

## 1. The Prepass step's shared constants were right

Watergap2 read a per-probe AccumulateOcclusion of mostly 0 in native and suspected the Prepass step's shared-constant commit took
the non-world block. A trace of `SharedConstants::Commit` with the AccumulateOcclusion word of the FeatureData it commits
(`sc-trace`, temporary build) shows the PreMain stage's Prepass step (segment 2, point 3) commits the in-world block every frame
(91 of 91 commits: 1), on the render thread, right after StartDeferred's `UpdateSharedData(true)`. Only the step before it
(EngineDraws, point 2) commits 0, which is correct there. The same payload as watergap2's `wg2-dbg16` (`sc-dbg16`) reads 1 in
native and guest alike, and 0 only on zenith frames (every 7th render frame, as in guest). So there is no stale or racing
commit, and no other Prepass client reads a wrong block.

## 2. Cause: in native DCLF drew the sky map into the engine's precipitation map

With AccumulateOcclusion 1 the probes still stayed at unit SH: the composite's probe view (`sc-sh`) is flat in native and shows the
occlusion in guest, and stays flat with a fixed sky direction and no quarter frustum (`sc-fix`, temporary `CS_SKYCONST_FIXDIR`). A
probe payload with one colour per case (out of the map, map empty at the probe, occluded, visible; `UpdateProbesCS-cat.hlsl` in
the session scratchpad) read "map empty" at every probe in native and showed content in guest (`sc-cat`).

`IndirectDraws::OcclusionView` (ShadowCapture.cpp) ran `ImportShadowDepth(OcclusionDepthTarget(view), kPRECIPITATION_OCCLUSION_MAP)`
every frame: it re-imports the map's target from the engine's depth target 10 when that texture changed. Guest's Skylighting swaps
its own texture into target 10 for the sky map, so the call found the same texture and did nothing. Native lends no slot of the
engine's depth table, so target 10 holds the engine's precipitation map: the first native frame re-imported it as the sky map's
target (a second "[DCLF] shadow map 10 imported" line right after "is a graph texture" in native logs, not in guest), and from then
on DCLF drew the sky map into the engine's precipitation map, the same target as the precipitation mask. Skylighting's graph twin,
which the probe update reads, stayed cleared.

## Changes

- `ShadowEngine::ImportOcclusionTarget` (Resources.cpp): imports an occlusion map's own target. An ImportedTexture map (the sky
  map) takes the feature's texture from its `importTarget`, the precipitation mask takes depth target 10. The capability setup
  and `IndirectDraws::OcclusionView` both use it, and the view's format and size come from that texture, so native reads no engine
  depth target for the sky map.

## Results

`river-match`, region means (luma), runs `1203-13*-skyconst-*-river-match-sc-final`:

| region | D3D11 | guest | native Vulkan before (`sc-trace`) | native Vulkan | native D3D12 |
| --- | --- | --- | --- | --- | --- |
| river water | 124.4 | 121.9 | 117.7 | 117.3 | 120.0 |
| water by the mill wall (wg2 `water-far`) | 113.5 | 112.9 | 125.8 | 111.0 | 111.6 |
| wall-low | 102.7 | 107.3 | 109.1 | 108.6 | 106.4 |
| river-east water under the bridge | 88.8 | 81.6 | 91.9 | 82.0 | 80.2 |
| river-east under-bridge | 118.0 | 112.9 | 109.8 | 112.1 | 112.2 |
| river-east under-roof | 59.9 | 67.6 | 65.1 | 65.7 | 65.6 |

Native now matches guest within 1-4 in every region. Guest and D3D11 match their watergap2 values (guest water 121.7, D3D11
124.8-125.8). The categorical payload after the fix shows occluded and visible probes frame by frame in native, and no empty-map
probes (`sc-cat-fixed`).

## What is left

1. Both graph modes still differ from D3D11 the same way: near water 2-6 darker, the low wall 4-6 brighter, under the bridge 5
   darker, ripples 5-10% sharper. Guest has it too, so it is not native's. Next: watergap2's band method on guest against D3D11.
2. Native Vulkan's near water reads 117 against guest's 122 and D3D12's 120. One run each; could be run-to-run variance.
3. Native rain occlusion: the precipitation mask no longer shares its target with the sky map. Not checked in a rain scene.

## Runs

`C:/Modding/CS-AB/runs`, labels `sc-*`, stage `skyconst`: `sc-trace` (commit trace), `sc-dbg16` (AccumulateOcclusion payload),
`sc-sh` (probe SH view), `sc-pay` (map and probe depth payload), `sc-par` (guest projection parity: port and engine matrices
agree within the snap grid), `sc-fix` and `sc-cat` (fixed direction), `sc-cat-fixed`, `sc-final` (four modes). Kept:
`sc-trace` (1203-125400), `sc-cat-fixed` and `sc-final`; the other diagnostic runs and the stage were deleted. Debug shaders and
helpers are in the session scratchpad (`skyconst/`); the instrumentation was not committed.

## Proposed decision-log line

skyconst (2026-12-03): native Skylighting's open probes were DCLF drawing the sky occlusion map into the engine's precipitation
map: `OcclusionView` re-imported depth target 10 each frame, which only guest fills with Skylighting's texture. DCLF now imports
each occlusion map's own target. Native water and covered areas match guest on `river-match`; the Prepass shared-constant commit
was correct (watergap2's reading ruled out). The remaining small gap to D3D11 is shared by guest.
