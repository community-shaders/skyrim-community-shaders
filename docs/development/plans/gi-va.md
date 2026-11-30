# gi-va: sync 18 ports for SSGI and the View Atmosphere reflection

Lead gi-va, triage chunks C5 (SSGI) and C6 (View Atmosphere reflection). Base: org_integration 6ce57542e.

## C5, SSGI

### #3244 (902cab022) upsample edge test, normal mip 0
- Shaders are shared and merged cleanly in sync 18.
- Mirrored the C++ half in `ORGScreenSpaceGI.cpp`: `UsesStep` skips prefilter-radiance when GI is off, and the
  `SSGI::Radiance` transient is not made then. gi.cs reads it only under `GI`; the null texture binds `Unused()`.

### #3253 (6515aef79) history ghosting, linear AO history, horizon mask
- Removed the sync-18 gate (`SSGI_RESOLVED_AO_OUTPUT`, a95da7785). gi.cs keeps a linear AO history on both paths and writes
  the resolved AO to `outAoResolved` (u5, now in `GI_TRACE_RESOURCES`) at full resolution. The upsample resolves AO again.
- Graph resources: the AO partner (`SSGI::AOPartner`) now exists at every resolution and is AO's history. At full resolution
  the published `SSGI::AO` (`SSGI::CompositeAO`) is the resolved texture GI writes through u5. Below full resolution nothing
  changes: the partner is the history and the upsample writes the resolved output. This is the extra full-res R16 texture
  D3D11 also added (`texAoOutput`).
- Readers: the published id and its content (resolved AO) are unchanged for ORGDeferredComposite and the D3D11 fallback of
  `GetOutputTextures`, which already returns `texAoOutput`. Before this port, full-res graph AO already held resolved AO in its
  history, so the visible difference is the temporal blend running on linear AO (as D3D11) instead of resolved AO.

### #3265 (9b3179c26) exclude sky from GI radiance
- Removed the `SSGI_SKY_EXCLUDED_RADIANCE` gate. `srcNDCDepth` (t10) is in `RADIANCE_DISOCC_RESOURCES`, and the graph binds
  `in.depth` (the final depth copy, `kPOST_ZPREPASS_COPY`, the texture `Util::GetCurrentSceneDepthSRV()` gives D3D11).

## C6, View Atmosphere reflection

### #3275 (5d8afb0af) stop reflection fog flicker
- The D3D11 path took upstream's ping-pong pair and weight in the merge.
- Graph port (`ORGViewAtmosphereReflection.cpp`, `Reflection.cs.hlsl`):
  - t125/t126 are EXTERN in the reflection's header list (they were UNREAD). `kCommonWords` is 4 + 1 + 1 + 18.
  - A persistent history pair (`ViewAtmosphere::ReflectionLuminanceHistory`, `...TransmittanceHistory`, born zero and one)
    is bound to the medium as t125/t126. Two gated copies (current to history) follow the medium in the same builder. The
    sky SH pass binds null there.
  - The published luminance/transmittance ids keep one texture each, so DCLF's face draws and other readers are unchanged.
  - The commit writes the history weight into the parameters' `history.x` (word 44): the clamped `historyWeight` only when
    the last medium run was the previous render frame (FrameClock), no `ShouldResetHistory()`, and the flags words equal
    the last run's; else 0. A run without the medium forgets the last run.

### #3227 (0e06285b2) no unbind off the render thread
- Resolved correctly in the merge: `ViewAtmosphere::ClearShaderCache` has no trailing `Unbind()`. Nothing in the graph port.

## Decisions
- SSGI: AO's history moves to the partner at full resolution rather than adding a new declared texture, so the published id
  stays the resolved output at every resolution, as the triage proposed.
- Reflection history: a copy into a history pair, not a ping-pong. The published ids are one version each, and a
  same-resource SRV and UAV in one dispatch is not valid. Cost: 2 x 256 KB and two 32^3 copies a frame.
- Reflection history validity uses frame continuity of medium runs, not `Written()` on the history versions. The history is
  persistent and born neutral; a run lost before submission would only blend once with an older history.
- The graph runs the medium once per render frame (first cubemap render). D3D11 may run it again in the same frame, which
  blends the history once more per extra run; the graph keeps one blend a frame.

## Runs

Opt build (/O2) of e9c9eba4b + fa24486a9, stage gi-va with the default preset packs. Run folders in `C:\Modding\CS-AB\runs`.
- `native-vulkan+ssgi` and `d3d11+ssgi`: passed, all 12 shots, every resolution mode and option change made its client.
  The config's scene is unpinned (fight, damage blur), so the image check used the runs below.
- `native-vulkan+upscalers` and `d3d11+upscalers` with SSGI on at full resolution, GI on, AOPower 1.5 (so linear and resolved AO
  differ), volumetric fog off: passed. Native matches d3d11 in AO darkness under the rocks and characters (mean luma of the AO
  crop 126.0 vs 124.3 with DLSS, 130.5 vs 127.2 with TAA, within run-to-run exposure).
- `native-vulkan+upscalers` at resolution modes 1 and 2 (DLSS, FSR, XeSS, TAA): passed. No streaks or edge rows at any upscaler.
- `river-flicker` (fog on, volumetric fog off) in d3d11, native-vulkan and guest: passed. Bursts: d3d11 spike 6.0 / 3.6,
  0 flickering tiles; native-vulkan 2.8 / 2.2, 0 tiles; guest 7.8 / 0.8, 1 tile (the turning water wheel). The medium runs with
  fog (flags.y 1). Native's reflection fog on the water matches d3d11. Guest's water reads less hazy than d3d11, and the same
  before the port (guest river-flicker on the `dir` stage, org_integration c38636798: same image, spike 6.4).
- `quick` with SSGI on in d3d11, guest, native-vulkan and native-d3d12: passed (native-d3d12 after one cold-cache timeout). The
  four images agree, apart from the known black far field in guest and native-vulkan (fog-vl's defect).
- `-DSC_UNITY_BUILD=OFF` build in `build\NoUnity`: clean.

## Open items
- Guest water reflection is less hazy than d3d11 at Riverwood (pre-existing; see the graph water parity notes). Not from this port.
- The river scenes are at noon in clear weather, where reflection fog is weak. A sunrise or sunset check of the history weight
  against d3d11 is still worth one run once fog-vl's fix lands.

## Proposed decision-log line

Sync 18 C5/C6 (gi-va): the graph SSGI takes upstream's linear AO history and resolved AO output (AO's partner is its history at
every resolution, the published AO is GI's resolved u5 output at full resolution) and the sky-excluded radiance (t10 bound to the
final depth copy); prefilter radiance is skipped without GI. The graph reflection medium takes #3275's history: a history pair
filled by two gated copies after the medium (the published ids keep one texture), and a weight written only across consecutive
medium runs with equal flags and no history reset. The CS_ORG_BINDLESS gates from the sync-18 merge are removed.
