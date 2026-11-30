# Upstream sync batch 18: ORG follow-up triage

Range: `531781833..upstream/dev`, 66 commits (#3217-#3297). `sync/vulkan-base` already has the merge (c58b10fc3). The ORG tree was
read at `org_integration` 824b2913f. The in-progress merge was read in `org-port-worktrees/sync18` where noted. Read-only: nothing was
built or run.

Sizes: S < 50 lines, M 50-200, L > 200.

## Counts

Primary class per commit (the table is the source of truth; many mirrors also carry conflict-risk):

| Class | Count | Commits |
| --- | --- | --- |
| none | 23 | #3201 #3222 #3228 #3235 #3241 #3249 #3255 #3260 #3261 #3262 #3267 #3268 #3272 #3273 #3274 #3277 #3281 #3283 #3284 #3285 #3288 #3291 #3292 |
| shared | 22 | #3217 #3220 #3221 #3224 #3225 #3227 #3237 #3239 #3240 #3246 #3254 #3257 #3258 #3259 #3263 #3264 #3266 #3270 #3271 #3280 #3290 #3297 |
| mirror | 11 | #3214 #3233 #3244 #3250 #3251 #3253 #3265 #3275 #3276 #3279 #3282 |
| port | 1 | #3289 |
| decision | 2 | #3196 (Q2), #3269 (D5) |
| conflict-risk | 7 | #3209 #3216 #3234 #3238 #3243 #3256 #3278 |
| **total** | **66** | |

Sub-decisions inside mirrors: #3250 (D1), #3276 (Q1). Mirrors that also carry conflict-risk: #3214, #3250, #3251, #3253, #3275, #3276,
#3282. Batch-17 items: 1 mirror (#3200), 1 port (#3181), 1 decision (#3199, D4).

Batch-17 open items: #3200 (Physical Sky low-quality toggles) **not done, mirror (M), includes a live bug**; #3181 (Effects11
adaptation publish) **not done, port (M)**; #3199 (fused Composite + Grading, shared targets) **not done, decision (D4)**; the shared
targets half is none on the graph.

## Urgent (before or right after the merge commit)

1. **SSS shaders do not compile after the auto-merge** (sync lead). `DiffuseExtractionCS.hlsl:24` and `SeparableSSSCS.hlsl:33` in the
   sync18 worktree read a bare `DispatchOrigin`; in ORG the SSS constants are the struct `PerFrameSSS`, so it must be
   `DTid.xy += PerFrameSSS.DispatchOrigin;`. Confirmed in the worktree.
2. **VL generate and the VL composite stop building on the graph** (#3282). Both shaders now include Physical Sky / height-fog headers
   under `PHYSICAL_SKY` / `EXP_HEIGHT_FOG`, which ORG builds with the live defines; the headers' `ORG_HEADER_SRV`s have no handles in
   the ORG resource lists, so DXC fails. Chunk C1.
3. **Existing ORG bug from #3200:** `ORGVolumetricClouds.cpp::Stage` (~1531) builds `CloudBoundaryCB` without `.traceScale`, so it is
   0, and `CloudBoundary.hlsl` divides by `4 * traceScale`. Fix: `.traceScale = c.cloudTraceScale`. Confirmed at 824b2913f. Chunk C2,
   first item.
4. **Storm stride** (#3214): `CloudStormData` grows 1824 -> 1840 bytes; ORG's `static_assert` and the bindless HLSL stride
   `kCloudStormStride = 1824u` in `Volumetrics.cs.hlsl` must change, or every storm after the first reads shifted data. Chunk C2.

## Table

| Commit | PR | Title | Class | ORG files | Work | Size |
| --- | --- | --- | --- | --- | --- | --- |
| 9534fce91 | #3239 | moon disc brightness | shared | - | Superseded inside the batch by #3250; resolve Sky.hlsl/PhysicalSky.* to #3250's form. | - |
| 6d4c15537 | #3228 | UTF-8 safe path logging | none | - | Logging only. | - |
| ff1b52e52 | #3225 | guard adapted luminance target | shared | Effects11/EffectManager.cpp | D3D11 path only; the ORG port of #3181 needs no such guard. | - |
| cec55ed4c | #3220 | IBL distance fallback to specular | shared | IBL.hlsli, DynamicCubemaps.hlsli, DeferredCompositeCS.hlsl, Lighting.hlsl | Shared HLSL, no new inputs (ORGDeferredComposite and DCLF build the same files). | - |
| 876ef88ac | #3217 | presets: ignore unknown keys | shared | BaselineManager, State.cpp, SettingsCatalog | Settings plumbing; State.cpp is ORG-diverged (merge only). | - |
| 950e39a14 | #3222 | copy scene settings per feature | none | - | CS editor UI. | - |
| bd35bfc4b | #3216 | VL apply loaded settings immediately | conflict-risk | VolumetricLighting.cpp/.h | Keep ORG's side: `EarlyPrepass` compares wanted vs applied every frame; drop upstream's `ApplyIfChanged`/`operator==` (do not fit `CS::Setting`). | resolve |
| d8885e36a | #3196 | Lighting PS without FXC opt | decision (Q2) | ShaderCache.cpp, ShaderCompileFlags.h | FXC only. Native/DCLF use DXC (unaffected); guest's FXC DXBC now goes through dxbc-spirv unoptimized, unmeasured. | S |
| c9754e022 | #3221 | scene-control Linear Lighting | shared | SceneSettingsPolicy.h | Settings values only (ACEScg excluded, so no define flips). | - |
| 36e3bd779 | #3240 | lean trees like rain and snow | shared | TreeWind.hlsli | Shared HLSL (ORG's `TREE_WIND_ROWS` elsewhere). | - |
| 0e06285b2 | #3227 | VA: no unbind off render thread | shared | ViewAtmosphere.cpp `ClearShaderCache` | Drop the trailing `Unbind()`; ORG's function has an extra first line, so the hunk may need hand-applying. | S |
| 10b6f74c7 | #3235 | PP release idle colour scratch | none | - | D3D11 chain's pool; the graph uses transient targets. | - |
| 24f9dce55 | #3233 | guard collision scenegraph walks | mirror | GrassCollision.cpp `Walk` (anonymous namespace, ~line 126) | ORG restructured the walk into a cached `BodiesOf`/`Walk` and still calls `RE::BSVisit::TraverseScenegraphCollision`; switch it to the new `Util::TraverseCollision` (ActorUtils.h's template is carried by the merge). | S |
| 2cbbf8de7 | #3224 | stop cell-crossing stutter | shared | TruePBR.cpp, Utils/EditorIDCache, Utils/Form, CSEditor | `FormEditorIDIndex` removed; ORG's users are all in CSEditor (EditorWindow, WeatherUtils.h, Widget.h) which the merge carries. No ORG-only callers. | - |
| 9b94b4ac9 | #3201 | Development Conditions button | none | AdvancedSettingsRenderer, RemoteControl | Dev UI (ORG diverged AdvancedSettingsRenderer: merge only). | - |
| 57415a544 | #3209 | tidy the Profiling page UI | conflict-risk | Menu/ProfilingRenderer.cpp, Menu.cpp, FeatureListRenderer.cpp | UI; keep ORG's DXVK split markers (`SplitMarker`, footnote) and the Average FPS line through upstream's re-layout. | resolve |
| d12605c48 | #3237 | release mats through mat database | shared | GrassOptimizations/GrassMeshLibrary.h | No other ORG code retains `BSShaderMaterial` smart pointers (grep). | - |
| 5dad195d8 | #3243 | PSky water sampler once per batch | conflict-risk | PhysicalSky.cpp/h | Keep `CS_ENGINE_READ(ShadowState, ...)` wrappers in the new Hold/Restore hooks. Native water binds s13 per draw already. | resolve |
| 129da0f8e | #3238 | tree-wind bend data off-thread | conflict-risk | TreeWind/TreeShapes.cpp/h, TreeWind.cpp | ORG split TreeShapes into plain-value `ShapeFacts`/`Classify`/`BuildBendData` (for DCLF); upstream made `BendWeights` async on a new `BS::thread_pool(1)`. Re-apply ORG's split on top of the async version; `Get` loses the frame argument, `Commit()` goes into ORG's `Reset`. The new pool is for the CPU-scheduling round (becomes a background task). | resolve (M) |
| ff64d2512 | #3234 | pair trunk cards through a grid | conflict-risk | TreeWind/TreeShapes.cpp | Same file as #3238; the grid lookup must land in ORG's free `BuildBendData`. | resolve |
| 902cab022 | #3244 | SSGI upsample edge test, normal mip 0 | mirror | ORGScreenSpaceGI.cpp `UsesStep` | Skip prefilter-radiance when GI is off. Shaders shared. | S |
| f9aedebe8 | #3214 | per weather storm | mirror + conflict-risk | ORGVolumetricClouds.cpp, Volumetrics.cs.hlsl, CloudLighting.hlsli, CloudStorm.hlsli, Storm.cpp/h | Stride 1824 -> 1840 (assert + HLSL); bindless accessor for the secondary calibration read; re-merge `CloudStormManager::Update` with ORG's graph branch, drop its unconditional `++revision`. | M |
| 5d0d2b1f5 | #3249 | block incompatible DLLs | none | XSEPlugin.cpp | List only. | - |
| c90aec074 | #3246 | widen asphere index math | shared | PhysicalLensModel.h | Header shared with ORGPhysicalLens. | - |
| 363ac0246 | #3250 | moon disc from moonlight | mirror + decision (D1) | Sky.hlsl, PhysicalSky.cpp/h (Capture/Block/Reset), MoonTexture.cpp | Sky.hlsl must use `SKY_EXTRA_DESCRIPTOR`; moon texture paths come through the snapshot `Block`; decode placement is D1. | M |
| 6515aef79 | #3253 | SSGI ghosting, linear AO history | mirror + conflict-risk | ORGScreenSpaceGI.cpp, common.hlsli, gi.cs.hlsl | The sync lead gated it off for ORG (`SSGI_RESOLVED_AO_OUTPUT`); remove the gate, add u5 `outAoResolved`, give full-res AO a separate history partner. | M |
| baf7cbf54 | #3258 | EncodeScene out of PreExposure | shared | Permutation.hlsli, PreExposure.hlsli | Lands after ORG's `#if` chain. Confirm with a full shader build (FXC + DXC + DCLF) that nothing relied on the transitive include. | check |
| b46a49113 | #3256 | sun glare in third person | conflict-risk | VanillaBinding.cpp | Keep `Tripwire::Unwrap`/`CS_ENGINE_READ`; wrap the new `shadowState->depthStencil` read. Native draws no glare at all (pre-existing). | resolve |
| 47bae6dc2 | #3254 | race loading location data | shared | SceneSettingsManager | Editor/scene data, all modes. | - |
| 9b3179c26 | #3265 | SSGI exclude sky from radiance | mirror | ORGScreenSpaceGI.cpp, radianceDisocc.cs.hlsl | Gated off for ORG by the sync lead; add t10 `srcNDCDepth`, bind `in.depth`. | S |
| 8091dd38b | #3261 | sky and fog tooltips | none | - | UI. | - |
| c0310d46e | #3260 | copy tombstones between pages | none | - | Editor. | - |
| 03f777158 | #3257 | TAA history in float targets | shared | HDRDisplay.cpp `kLDRTargets`, ISTemporalAA.hlsl | ORG's `PlanTarget` reads the same array, so graph TAA history becomes RGBA16F (about +66 MB at 4K, graph modes plan it always). Verify the "declared in format" log line. | check |
| 8bc71f84d | #3241 | trademark policy | none | - | Docs. | - |
| 3fdfc76a0 | #3262 | psky beta, vol-cloud warning | none | - | ini flag + popup; Physical Sky has no CORE marker. | - |
| 500fdde7a | #3255 | perf overlay hidden by default | none | - | UI default. | - |
| 0becad110 | #3263 | middle density for middle MS | shared | CloudLighting.hlsli, UpperCloud.hlsli | Shared HLSL, no new inputs. | - |
| 9e5461f62 | #3259 | clear unsaved state on reset | shared | State.cpp/h, FeatureUndo, FeatureListRenderer | `MarkSettingsChanged(Feature*)`: all callers are in shared menu code (grep), no ORG-only caller. | - |
| 1176e3d69 | #3264 | skylighting unroll probe loop | shared | Skylighting.hlsli | Shared HLSL. | - |
| dbff1c6c3 | #3269 | ship and auto-apply default presets | decision (D5) | UnifiedPresetCatalog, State.cpp, Sky.hlsl, SunDisc.hlsli, ProceduralSun.* | Shader parts shared (Sky.hlsl sun clamp, `SunDisc::MaxRadiance`). The auto-apply changes test baselines. | - |
| f681430a6 | #3272 | correct sky and fog tooltips | none | - | UI. | - |
| 4389c2ebb | #3273 | count copy sources | none | - | Editor. | - |
| 5f3c11ece | #3271 | keep unsaved state when save fails | shared | State.cpp/h | Settings plumbing. | - |
| 5d8afb0af | #3275 | stop reflection fog flicker | mirror + conflict-risk | ViewAtmosphere.cpp/.h `ReflectionParameters`, ORGViewAtmosphereReflection.cpp, Reflection.cs.hlsl | Reflection medium history: history pair + gated copy in ORG, weight from frame continuity. | M |
| 92bb264b4 | #3270 | aurora weather scene control | shared | SceneSettingsPolicy.h | Settings values. | - |
| 8a996ad1a | #3274 | save overlay visibility as menu state | none | - | UI state. | - |
| 811f9cd74 | #3267 | drop missing packs from baseline order | none | - | Presets. | - |
| af1eb1c0d | #3268 | stable atmosphere inherit keys | none | - | Weather editor. | - |
| 01e6baa4e | #3276 | SSS dispatch only the face rect | mirror + conflict-risk + decision (Q1) | ORGSubsurfaceScattering.cpp, SubsurfaceScattering.cpp/h, DCLF SSS integration, SSS shaders, Utils/Game.cpp, ORGVolumetricClouds.cpp (ScreenRect API) | `validMaterials` -> `skinBounds`; DCLF marks full screen (Q1 A); shared `ProjectBoxToScreenRect` must use the snapshot camera; ORG cloud code uses the new `Util::ScreenRect` API. | M |
| cd2260cba | #3282 | VL occluded by fog and clouds | mirror (blocker) | ISVolumetricLightingGenerateCS.hlsl, ISCompositeLensFlareVolumetricLighting.hlsl, ORGVolumetricLighting.cpp, ImageSpace.cpp | Resource-list entries + bindings for the cloud shadow volume/mean and the transmittance LUT. | M |
| 40de660cc | #3281 | ignore stray enbseries.ini | none | - | Presets. | - |
| fe6459706 | #3280 | stop shaded foliage sun leak | shared | Lighting.hlsl, RunGrass.hlsl | Shared HLSL, merged cleanly. | - |
| 18d1967e3 | #3251 | clamp flowmap bounds, log stalls | mirror + conflict-risk | UnifiedWater/Flowmap.cpp | ORG rewrote generation to a CPU compose (no device lock, no readback). Re-apply the bounds clamp and the watchdog steps that still apply in ORG's path; drop the device-lock and GPU-readback step texts. | S |
| 6d6970ea0 | #3277 | copy disabled overrides | none | - | Editor. | - |
| 2dabac9ee | #3278 | light effects from scene lighting | conflict-risk (check) | Effect.hlsl (resolved in sync18), DCLF Effect family | Non-LIGHTING particles now read LLF lights, TexShadowVolume, Skylighting, IBL; confirm DCLF resolves those header views per program. | S (check) |
| b3633045e | #3279 | soften and stabilise cloud shadows | mirror | ORGVolumetricClouds.cpp, VolumetricClouds.cpp, Volumetrics.cs.hlsl, CloudTableList.hlsli | Shadow-volume history: extra graph texture + t38 + copy before resample (no swap: the volume is published). | M |
| ee3b36d06 | #3266 | drop set sun from light blend | shared | SkySync.cpp | Game-thread sky hook. | - |
| 51215e094 | #3283 | comments describe current code | none | - | .claude/CLAUDE.md. | - |
| e1b58176a | #3284 | update default pp preset | none | - | Preset data (see D5). | - |
| e169341ec | #3285 | PP cover art | none | - | Asset. | - |
| 6532b81af | #3288 | cover art and baseline swap | none | - | Preset data (see D5). | - |
| 653693468 | #3289 | feature shader compile progress | port + conflict-risk | Menu/OverlayRenderer.cpp, RenderGraph/ProgramService.* | Upstream counts D3D11 standalone compiles only; native feature programs (OMS/ProgramService) do not show. Add their pending count to the same bar. Same function carries ORG's DCLF pipeline-precompile progress. | S |
| c5e18acac | #3290 | hook SE weather sound entry | shared | PhysicalSky/Lightning.cpp | Game-thread hook. | - |
| 20941ff91 | #3291 | release chore/refactor on hotfix | none | - | CI. | - |
| 3e4715f1a | #3292 | range promotion guard | none | - | CI. | - |
| 7e53d43e8 | #3297 | calmer default LOD tree sway | shared | TreeWind.cpp/.h | Defaults and presets; DCLF's TreeLod reads `FrameWind()`. | - |
| 01687e5da (b17) | #3200 | Physical Sky low-quality toggles | mirror (not done) | ORGVolumetricClouds.cpp | traceScale bug, voxel rect size, fast-reconstruction programs, ambient grid gating. | M |
| 1bd3f69cd (b17) | #3181 | Effects11 adaptation publish | port (not done) | ORGFxRuntime.cpp, ImageSpace.h, ChainSteps.inl | Write ENB adaptation into this frame's `ImageSpace::AdaptedLuminance{parity}`. | M |
| 15be229eb (b17) | #3199 | fused Composite + Grading | decision (D4, not done) | ORG/ORGComposite.cpp, ORG/ORGColorGrading.cpp, ORGPostProcessing.cpp | Graph runs separate passes; shared targets half is none. | M-L if ported |

## Decision questions

**D1. Where should Physical Sky's moon texture measurement run in native and guest modes?**
Upstream #3250 measures each moon's bound phase texture and its full-moon texture: it reads and decodes the DDS through
`BSResourceNiBinaryStream` and averages it on the CPU, caching the result per path. It does this inside `PhysicalSky::Reset` the
first time a path is seen, which happens about once per in-game day per moon. In ORG, `Reset` runs on the render thread, and the
texture paths have to come from the game-thread snapshot (`PhysicalSky::Capture`) in any case. Options:
(a) decode synchronously in `Reset` on the render thread: simplest, and parity with upstream, but a one-off hitch of a few ms on the
render thread per new texture;
(b) decode in `Capture` on the game thread: the same one-off hitch, moved to the main thread;
(c) queue the decode as an async job, keyed by path. Until it is ready, the disc uses upstream's own fallback
(`moonDiscRadiance.w = -1`, the vanilla disc) and the moonlight uses phase 1, then it switches over when ready. No frame waits.
Recommendation: (c). It follows "async work gates readiness, frames never wait". The fallback already exists upstream (an unreadable
texture gives the vanilla disc), and the cost is about 30 lines more than (a).

**Q1. Subsurface Scattering in native mode: where does the face screen rect come from?**
Upstream (#3276) now dispatches the SSS passes only over a padded screen rect around the faces drawn this frame. It builds the rect
from each facegen geometry's world bound in the D3D11 `SetupSkin` hook. In native and DCLF, skin is drawn indirectly and that hook
does not fire. DCLF only reports through its colour-commit hook that some facegen pipeline was used. Options:
- A. Native and DCLF draws mark the frame full screen (`skinBounds.fullScreen = true`). The image is the same as today's graph path.
  Native gets no perf gain; guest frames without DCLF-taken faces get the rect. Small change.
- B. DCLF publishes the world bounds of facegen objects it drew this frame (from its node records). The ORG commit projects them with
  the snapshot frame camera. Native gets the same perf win as D3D11. M-L: a new per-frame DCLF output plus a projection on the render
  thread.
Recommendation: A now, as part of the mirror. B as a later perf item, only if SSS shows up in native GPU timings.

**Q2. Guest mode: keep upstream's FXC skip-optimization for Lighting pixel shaders?**
Upstream (#3196) compiles Lighting PS with `D3DCOMPILE_SKIP_OPTIMIZATION` instead of `/O3`. It measured 3-4x faster FXC compiles and
6-13% less Lighting GPU time on native D3D11. In guest mode on DXVK, Lighting PS is still FXC by default and goes through dxbc-spirv.
Unoptimized DXBC may translate to worse SPIR-V, and nobody has measured that. Native and DCLF use DXC and are unaffected. The flag
also changes every Lighting PS's compile, so the first launch after the merge recompiles all Lighting shaders. Options:
- A. Take it as is (shared code).
- B. Take it, then run one guest A/B of Lighting GPU time (`perf-quick`, Release) with and without it. Gate it off under DXVK if
  guest is slower.
- C. Gate it off under DXVK now and keep `/O3` for guest.
Recommendation: B. Compile time matters for cold caches, and the GPU effect through DXVK has to be measured, not assumed.

**D4. Fuse Post Processing's Composite and Color Grading on the graph (#3199, batch-17 item)?**
Upstream #3199 fuses Post Processing's Composite with Color Grading (and with the output conversion when grading is off) to save one
full-screen pass. It applies only with linear lighting and an RGBA32F composite output. The ORG graph chain still runs them as
separate passes (ORGComposite, ORGColorGrading, output copy), with the same image. The "shared targets" half of #3199 is a D3D11 pool
detail the graph's transient aliasing already covers. Should the graph chain get the same fusion? Options:
- A: port both fusions. ORGComposite gets the Graded and Converted variants, and the grade pass and copy drop out of the order when
  fused. M-L, about 200 lines.
- B: port only Composite + Grading, the common case. M, about 120 lines.
- C: leave the graph unfused, record it as a known perf difference, and revisit with a GPU-time measurement.
Recommendation: B after the correctness items, measuring the saved pass first (one RGBA32F full-res read and write, about
0.1-0.3 ms at 4K). If it costs under 0.1 ms in native, take C.

**D5. Default preset auto-apply (#3269, with #3284 and #3288) and the test baselines.**
Upstream now ships two default packs (Default Physical Sky, Default Post Processing) inside the feature folders and, once per pack,
on the first boot where the pack's features are installed and no other preset is in use, makes it the active pack: it enables its
Baseline (several hundred settings across Physical Sky, Post Processing, fog, IBL, Linear Lighting, VL, Skylighting, Sky Sync and
more), selects the Post Processing pipeline, applies its "Disable at Boot" toggles and saves the config. Baselines layer under user
edits, so keys a test config does not set come from the pack. Every cs-test stage and MO2 profile that has not seen the packs will
switch on its first launch after the merge: reference images and perf baselines move, and Post Processing becomes active where it was
off (decision 145 traced the "haze" to the Post Processing configuration). Options:
- A: accept the new defaults everywhere; regenerate the cs-test references and perf baselines once after the merge.
- B: keep tests on their pinned settings: cs-test marks the packs as seen (or strips the default packs from staged mods) so nothing
  auto-applies; users of the ORG build still get the defaults.
- C: B for the regression configs, plus one cs-test config that boots fresh and checks that the defaults apply and render the same in
  d3d11, guest and native.
Recommendation: C. It keeps the regression set comparable across the merge and still covers what new users will see first.

## Detail for items outside the three slices

### #3233 (24f9dce55) GrassCollision walk guard, mirror, S
- File: `src/Features/GrassCollision.cpp`, anonymous-namespace `Walk(BodyCache&, ActorBodies&, RE::NiAVObject*)` (~line 126 at
  824b2913f). Replace `RE::BSVisit::TraverseScenegraphCollision(a_root, ...)` with `Util::TraverseCollision(a_root, ...)` (new in
  `src/Utils/ActorUtils.h/.cpp`, carried by the merge). The lambda already returns `BSVisitControl`.
- Upstream's own call site (`QueueCollisions`) no longer exists in ORG's restructured file; the ActorUtils.h template update is shared.
- Test: grass collision on in an exterior with NPCs; one load and a cell crossing.

### #3251 (18d1967e3) flowmap clamp, mirror + conflict-risk, S
- ORG replaced the GPU flowmap generation (deferred context, `MultithreadScope`, readback) with a CPU compose (`Compose` and `Tile`
  in `src/Features/UnifiedWater/Flowmap.cpp`). Keep ORG's version.
- Re-apply into ORG's `GenerateFlowmap`: the `kMaxCellRadius = WaterCache::kMaxWorldspaceCells / 2` clamp of
  `worldMinX/Y`/`worldMaxX/Y` with the warning, right after the bounds are read and before the per-cell probe loop.
- Keep the new `LoadWatchdog` (UnifiedWater.cpp `DataLoaded`, LoadWatchdog.cpp/h are new shared files) and the `SetStep` calls for
  clearing, loading the texture, reading flow textures and saving. Drop or reword the two steps that name the D3D11 device lock and
  the GPU readback, since ORG's path has neither.
- WaterCache.cpp/h changes (`kMaxWorldspaceCells`) are shared.

### #3289 (653693468) feature-shader compile progress, port + conflict-risk, S
- Upstream adds a "Compiling Feature Shaders" bar fed by `ShaderCache::GetStandalonePending()` (D3D11 standalone compiles). In native
  and guest graph paths, feature programs are OMS program builds (`src/RenderGraph/ProgramService.*`, `ProgramBuild.*`), which that
  counter does not see, so the bar stays empty while Physical Sky's graph programs build.
- Work: expose a pending-builds count from ProgramService (queued + compiling program builds) and add it to the sampled count in
  `TrackFeatureShaderBatch` (`src/Menu/OverlayRenderer.cpp`). Also add it to `ShouldSkipRendering`.
- Conflict: the same function already shows ORG's DCLF pipeline-precompile progress (`GetPipelinePrecompileProgress()`); keep both.
- Test: cold store launch in native; the bar counts down and disappears.

### #3238 + #3234 tree-wind async bend builds, conflict-risk, M to resolve
- ORG made `TreeShapes` read plain values (`ShapeFacts`, `Classify(const ShapeFacts&)`, `ShapeData`, `BuildBendData`, `Block` and
  `TrunkCard` at namespace scope) so DCLF can run the classification from its own records. Upstream rewrote `BendWeights` around a
  job/result queue on a one-thread `BS::thread_pool`, moved `Block`/`TrunkCard` inside the build thread, and added a trunk-card grid
  (#3234).
- Resolution: take upstream's async `BendWeights` (Queue/Build/Commit/Evict on `globals::state->timer`) and make its `Build` call ORG's
  free `BuildBendData` (with #3234's grid inside it), keeping the namespace-scope types. `TreeWind::Reset` (ORG's snapshot-driven one)
  gains `bendWeights.Commit()`; `BeginDraw` drops the frame argument.
- Not for this batch: the new `BS::thread_pool(1)` belongs in `docs/development/plans/cpu-scheduling.md`'s pool table; it becomes a
  background-arena task in that round.
- Observation, not from this batch: no DCLF code calls `TreeShapes`; DCLF's TreeLod reads only `TreeWind::FrameWind()`. Whether
  DynDOLOD object-LOD tree sway (the bend data) works in native mode is worth one check; it is not caused by this merge.

### #3209 Profiling UI and other UI-file conflicts, resolve only
- `src/Menu/ProfilingRenderer.cpp`: ORG adds DXVK submission-split markers (`SplitMarker`, `split` fields in the cached groups and
  passes, the footnote) and an Average FPS line. Keep them through upstream's re-layout.
- `src/State.cpp` (ORG +500 lines) takes #3217, #3259, #3269 and #3271; `src/XSEPlugin.cpp` takes #3201, #3224 (EditorIDCache
  install) and #3249; `src/Menu/AdvancedSettingsRenderer.cpp` takes #3201. All are shared plumbing; the merge resolution is the work.

## Checks (no lead; whoever validates the merge)
- #3278: native and DCLF smoke or dust particles with Physical Sky clouds on, against d3d11 mode: no black particles and no NoView
  errors from the Effect family (header views for LLF t36/t37, TexShadowVolume t112, Skylighting, IBL).
- #3257: graph modes log the TAA history targets as RGBA16F ("declared in format"); VRAM up about 66 MB at 4K is expected.
- #3258: a full shader build (FXC, DXC and the DCLF families) to catch any shader that relied on PreExposure including Permutation.
- #3216: VL settings loaded from a preset apply on the next frame in guest and native (ORG's `EarlyPrepass` comparison).
- Q2 measurement, if the user picks B.

## Chunk plan (lead-sized, no file overlap between chunks)

Order: C1 and C2's first two items are blockers or live bugs; the rest can run in parallel after the merge lands.

| Chunk | Items | Files (exclusive to the chunk) | Size | Depends on |
| --- | --- | --- | --- | --- |
| C1 VL occlusion (blocker) | #3282 both parts; verify #3216 resolution | `package/Shaders/ISVolumetricLightingGenerateCS.hlsl`, `package/Shaders/ISCompositeLensFlareVolumetricLighting.hlsl`, `src/Features/VolumetricLighting/ORGVolumetricLighting.cpp/.h`, `src/RenderGraph/Engine/ImageSpace/ImageSpace.cpp` (composite binds) | M | merge |
| C2 Physical Sky clouds | #3200 (traceScale bug first), #3214, #3279, #3276 cloud parts (ScreenRect API in ORG) | `src/Features/PhysicalSky/ORGVolumetricClouds.cpp`, `src/Features/PhysicalSky/VolumetricClouds.cpp`, `src/Features/PhysicalSky/Storm.cpp/.h`, `features/Physical Sky/Shaders/PhysicalSky/{Volumetrics.cs.hlsl, CloudTableList.hlsli, CloudLighting.hlsli, CloudStorm.hlsli}` | L (several M items) | merge; uses C4's `ProjectBoxToScreenRect` fix (compiles without it) |
| C3 Physical Sky moon | #3250 after D1 | `package/Shaders/Sky.hlsl`, `src/Features/PhysicalSky.cpp/.h`, `src/Features/PhysicalSky/MoonTexture.cpp/.h` | M | D1 |
| C4 SSS face rect + shared rect helper | #3276 SSS parts (Q1 A by default), the snapshot camera in `ProjectBoxToScreenRect` | `src/Features/SubsurfaceScattering/ORGSubsurfaceScattering.cpp`, `src/Features/SubsurfaceScattering.cpp/.h`, `src/Features/DrawcallLimitFix/Integrations/SubsurfaceScattering/SubsurfaceScatteringIntegration.cpp`, `features/Subsurface Scattering/Shaders/SubsurfaceScattering/*` (if the sync lead has not fixed `PerFrameSSS.DispatchOrigin`), `src/Utils/Game.cpp` | M | Q1 |
| C5 SSGI | #3244, #3253, #3265 | `src/Features/ScreenSpaceGI/ORGScreenSpaceGI.cpp`, `features/Screen Space GI/Shaders/ScreenSpaceGI/{common.hlsli, gi.cs.hlsl, radianceDisocc.cs.hlsl, upsample.cs.hlsl}`, check of `src/Features/ScreenSpaceGI.cpp` `GetOutputTextures` | M | merge |
| C6 View Atmosphere reflection | #3275 (+ #3227 resolution) | `src/Features/ViewAtmosphere.cpp/.h`, `src/Features/ViewAtmosphere/ORGViewAtmosphereReflection.cpp`, `features/Atmosphere and Fog/Shaders/ViewAtmosphere/Reflection.cs.hlsl` | M | merge |
| C7 FX adaptation publish | #3181 | `src/Features/Effects11/ORG/ORGFxRuntime.cpp`, `src/RenderGraph/Engine/ImageSpace/ImageSpace.h`, `src/RenderGraph/Engine/ImageSpace/ChainSteps.inl`, `features/Effects11/Shaders/Effects11/CopyPS.hlsl` (DXC check) | M | merge; must not touch ImageSpace.cpp (C1) |
| C8 small CPU mirrors | #3233, #3251, #3289 | `src/Features/GrassCollision.cpp`, `src/Features/UnifiedWater/Flowmap.cpp`, `src/Menu/OverlayRenderer.cpp`, `src/RenderGraph/ProgramService.cpp/.h` | S-M | merge |
| C9 PP fusion (only if D4 = A or B) | #3199 | `src/Features/PostProcessing/ORG/ORGComposite.cpp`, `src/Features/PostProcessing/ORG/ORGColorGrading.cpp`, `src/Features/PostProcessing/ORGPostProcessing.cpp/.h` | M-L | D4 |

Notes on the split:
- C2 and C3 are both Physical Sky but share no file: C2 must not edit `PhysicalSky.cpp` (the #3214 `UpdateCloudStorm` argument change
  there is merge resolution). If C2 finds it needs `PhysicalSky.cpp`, it coordinates with C3 or the two run as one lead.
- `src/Utils/Game.cpp` belongs to C4 only; C2's storm and voxel rects go through the same helper and pick up the snapshot camera from C4.
- Tree-wind (#3238/#3234) is merge resolution for the sync lead; its thread pool goes to the CPU-scheduling round, not a chunk here.
- D5 (presets) is cs-test work (`tools/cs-test`) if B or C is chosen; it overlaps none of the chunks.

## Pre-existing gaps noticed (not caused by this batch)
- Native mode draws no sun glare (`RenderDepth.h`: no CS family draws it). #3256 only fixes the D3D11 and guest path.
- `EFFECT_ORG` (non-DCLF ORG Effect build) undefines LLF, Physical Sky, Skylighting and IBL, so scene-lit particles get sun + ambient
  only there; same as LIGHTING effects already.
- Physical Sky's ambient transport volumes are allocated eagerly on the graph (about 30 MB) where upstream now allocates lazily; left
  as is because lazy allocation would need a graph rebuild.
- DynDOLOD object-LOD tree sway in native: see the #3238 note above.

---

# Appendix: slice details

The sections below are the full per-slice notes (tables, implementation detail, conflict notes). Where they and the tables above
differ on a class name, the master table wins (for example, #3249 is counted as none).


## A. Sync 18 triage: Physical Sky / sky slice

Range `531781833..upstream/dev`. ORG tree = `org_integration` 824b2913f (pre-merge). Sizes: S < 50 lines, M 50-200, L > 200.

Background facts used below:
- Physical Sky's `cbData` reaches every mode through `FeatureBuffer.cpp` (shared). Native sky draws (DCLF `Features/Sky/SkyNative.cpp`)
  compile the shared `package/Shaders/Sky.hlsl` with DXC and get the per-draw IsMoon/IsSecunda bits from
  `State::UpdateSkyShaderPermutation` into `SkyDraw.ExtraShaderDescriptor`. ORG's Sky.hlsl reads the descriptor through the
  `SKY_EXTRA_DESCRIPTOR` macro (line ~90); upstream writes `Permutation::ExtraShaderDescriptor` directly.
- ORG volumetric clouds: shared `VolumetricClouds.cpp::RenderVolumetricClouds` fills `cloudData` and `lowW/lowH`, then hands off
  to `ORGVolumetricClouds::Stage` (graph path). ORG builds its own `CloudBoundaryCB`, latch layout, program list and pass
  schedule in `src/Features/PhysicalSky/ORGVolumetricClouds.cpp`. Under `CS_ORG_BINDLESS`, `Volumetrics.cs.hlsl` reads the storm
  list from a byte-address latch with a hard-coded stride (`kCloudStormStride = 1824u`) and accessors `CloudStormParcelAt` /
  `CloudStormMsCalibration` (macros `CLOUD_STORM_PARCEL`, `CLOUD_STORM_MS_CALIBRATION`); resources are declared with
  `ORG_HEADER_SRV/UAV` against `features/Physical Sky/Shaders/PhysicalSky/CloudTableList.hlsli` (`PHYSSKY_CLOUD_TABLE`).
- ORG `PhysicalSky::Reset` runs on the render thread (`ThreadSide::ExpectRender`) and reads the engine only through the
  `PhysicalSky::Block` snapshot filled by `PhysicalSky::Capture` (game thread).

## Table

| Commit | PR | Title | Class | ORG files | Work | Size |
| --- | --- | --- | --- | --- | --- | --- |
| 9534fce91 | #3239 | moon disc brightness | shared (superseded) | - | Replaced inside the batch by #3250 (`diskBrightness` removed again). Net nothing; resolve Sky.hlsl/PhysicalSky.* to #3250's form. | - |
| 6d4c15537 | #3228 | UTF-8 safe path logging | none | - | Logging only (LocalNdf/Storm/VoxelCloud). Storm.cpp include line sits next to ORG's added includes: trivial. | - |
| f9aedebe8 | #3214 | per weather storm | mirror + conflict-risk | ORGVolumetricClouds.cpp, Volumetrics.cs.hlsl (bindless block), CloudLighting.hlsli, CloudStorm.hlsli, Storm.cpp/h | Storm stride 1824 -> 1840 in the C++ assert and the HLSL latch stride; bindless accessors for the new `lifecycle` and secondary-storm calibration reads; re-merge `CloudStormManager::Update` with ORG's graph branch and `Replacement`. | M |
| b3633045e | #3279 | soften and stabilize cloud shadows | mirror | ORGVolumetricClouds.cpp, VolumetricClouds.cpp (ORG twin setup), Volumetrics.cs.hlsl, CloudTableList.hlsli | Shadow-volume history: new graph texture, t38 slot, bind on resample, history copy, neutral clear. Delta-scaled extinction is shared HLSL. | M |
| 0becad110 | #3263 | middle density for middle cloud MS | shared | CloudLighting.hlsli, UpperCloud.hlsli | Shared HLSL, no new bindings (`middleLayer.z` already in the cloud CB). Small textual conflict next to ORG's `CLOUD_STORM_MS_CALIBRATION` hunk in `PrepareCloudMsProfile`. | - |
| 5dad195d8 | #3243 | swap water sampler once per batch | conflict-risk | PhysicalSky.cpp/h | D3D11 and guest-only hooks. Keep ORG's `CS_ENGINE_READ(ShadowState, ...)` wrappers in the new `HoldWaterSampler`/`RestoreWaterSampler`. Native water port (`WaterPort*` `physicalSkySampler`) binds s13 per draw already: no change. | S |
| b46a49113 | #3256 | sun glare in third person | conflict-risk | src/VanillaBinding.cpp | Keep `Tripwire::Unwrap` + `CS_ENGINE_READ(Renderer, RecordTime, ...)`, and wrap the new `shadowState->depthStencil` read in `CS_ENGINE_READ(ShadowState, RecordTime, ...)`. Native draws no sun glare at all (RenderDepth.h: "the engine's draw was dropped"). That gap was already there before this commit. | S |
| 363ac0246 | #3250 | derive moon disc from moonlight | mirror + decision | package/Shaders/Sky.hlsl, src/Features/PhysicalSky.cpp/h (Capture/Block/Reset) | Sky.hlsl: use `SKY_EXTRA_DESCRIPTOR`. Move the moon texture reads (engine scene graph) into `Capture`/`Block`; the DDS decode needs a thread decision (D1). | M |
| 3fdfc76a0 | #3262 | mark beta, warn on vol clouds | none | - | ini Beta flag + UI confirmation popup. Physical Sky has no CORE marker, so `IsDisabledByDefault` is unchanged. cs-test sets settings directly, so the popup does not affect it. | - |
| 8091dd38b | #3261 | sky and fog tooltips | none | - | UI strings and tooltip helpers only. | - |
| f681430a6 | #3272 | correct sky and fog tooltips | none | - | UI only (`NdfPower` enum for the tooltip). | - |
| c5e18acac | #3290 | hook SE weather sound play entry | shared | src/Features/PhysicalSky/Lightning.cpp | SE id 25673 -> 25674 in `SkyLightning::InstallHooks` (ORG line 111 is unchanged and conflict-free). Game-thread hook, all modes. | - |
| 01e6baa4e (psky parts) | #3276 | Storm/VoxelCloud ScreenRect -> Util::ScreenRect | mirror + conflict-risk | ORGVolumetricClouds.cpp, src/Utils/Game.cpp (`ProjectBoxToScreenRect`), Storm.cpp, VoxelCloud.cpp | Array indexing -> `ScreenRect` API in ORG. The new shared helper reads `globals::game::frameBufferCached` where ORG uses `Snapshot::FrameCamera::Main()`. | S |
| 01687e5da (batch 17) | #3200 | low quality settings | mirror (not done) | ORGVolumetricClouds.cpp | Partly followed through the shared code (`lowW` with trace stride, `cloudTraceScale`/`cloudAmbientSHOnly` in the CB). Missing: boundary `traceScale` (a bug, see below), voxel rect size, fast reconstruction programs, gating of the ambient grid by `cloudAmbientSHOnly`. | M |

Counts: none 4, shared 3 (#3239 superseded, #3263, #3290), mirror 4 (#3214, #3279, #3250, #3276 psky parts) plus #3200 left
over from batch 17, conflict-risk only 2 (#3243, #3256). Port 0. Decision 1 (inside #3250). #3214 and #3276 also carry
conflict-risk.

## Mirror items

### M1. #3214 per-weather storms (f9aedebe8)

`CloudStormData` gains `float4 lifecycle` (x = scene activation 0..1). Its size goes from 1824 to 1840 (Storm.h assert updated
upstream).

1. `src/Features/PhysicalSky/ORGVolumetricClouds.cpp` line ~124: `static_assert(... sizeof(CloudStormData) == 1824 ...)`, change
   to 1840. The latch offsets (`kStormsOffset`, `kWeightsOffset`, ...) derive from `sizeof`, so only the assert changes. The latch
   grows by 17 x 16 B.
2. `features/Physical Sky/Shaders/PhysicalSky/Volumetrics.cs.hlsl`, `CS_ORG_BINDLESS` block (~line 353):
   `kCloudStormStride = 1824u` becomes 1840u. Without this every storm after index 0 reads shifted data on the graph.
   `kCloudStormMsCalibrationOffset` (112) and `kCloudStormParcelsOffset` (896) do not change, because `lifecycle` is appended
   after `plumeUpper`.
3. Same file plus `CloudStorm.hlsli` and `CloudLighting.hlsli`: route upstream's new storm reads through the bindless accessors.
   Under bindless, `CloudStorms[i]` loads the whole struct, which the ORG comment warns copies all 1824 bytes into function memory.
   - `PrepareCloudMsProfile` (CloudLighting.hlsli): the new
     `CloudStorms[ndf.stormSecondaryIndex].msCalibration[index]` / `[index + 1u]` becomes
     `CLOUD_STORM_MS_CALIBRATION(CloudStorms[ndf.stormSecondaryIndex], ndf.stormSecondaryIndex, index)`.
   - `storm.lifecycle.x` in `SampleCloudStormNoise`, `CloudStormDisplacement` and `sampleSupercellWeatherDensity`: these reads
     go through a `storm` local that is already a whole `CloudStorms[index]` load. Keep them for parity. Optionally add a
     `CloudStormLifecycle(index)` accessor (offset 1824) beside `CloudStormMsCalibration`.
   - Check the new guards under `CS_ORG_BINDLESS` against the AMD early-return rule. Upstream adds
     `if (activation < 1.0 || coverageResidual > 0.0 || ...)` (a branch, not a return, so it is probably fine) and
     `[branch] if (ndf.stormVolume && !risingBillows && ndf.stormActivation < 1.0)`. Neither is a return or continue guard.
     Re-check on the RX 6600 if storm fades look wrong.
4. `src/Features/PhysicalSky/Storm.cpp` `CloudStormManager::Update`: conflict-risk. ORG made `references` /
   `replacementNodes` / `replacementTextures` into one `std::shared_ptr<const Replacement> replacement` (built into `next`, which
   holds form ids), renamed `TextureManager` to `NdfTextureManager`, and added a graph branch that submits `ORGCloudMaps` storm
   dispatches and then `++revision; return;`. Upstream rewrites the same function. It adds a selection blend, per-instance
   `activation`, `NdfKey`, motion carry-over for volcanic instances, `lightingRevision = ~0` on rebuild, and moves `++revision` to
   discontinuities only. Resolution:
   - Keep upstream's new signature with ORG's `NdfTextureManager&`.
   - The early-out branch (`key == nextKey`) now writes `active[i].lifecycle.x` every frame. ORG's latch copies `Instances()`
     (= `active`) each frame (ORGVolumetricClouds.cpp ~1422), so it follows without more work.
   - Build `next->nodes/referenceIds/textures` in the loop over `nextKey.instances` (not `instances`). Keep
     `if (!active.empty()) replacement = std::move(next);`. Clear `replacement` in the disabled branch and in `CompileShaders`
     alongside upstream's new `activeIds.clear()` / `activation.clear()` / `activeWorldspace.clear()`.
   - In the graph branch, drop the unconditional `++revision`. Upstream bumps it only when `discontinuous`. Each scene fade
     crosses an activation boundary, rebuilds the key and would otherwise reset cloud history. Also make sure
     `lightingRevision = ~uint64_t(0)` is set before the graph branch returns.
   - In `PhysicalSky::UpdateCloudStorm` (ORG, called from `Reset` on the render thread): upstream passes
     `settings.supercellStorms, volWind.stormTime, SceneSettingsManager::GetTransitionControl(LocationSeconds)`. In ORG,
     `UpdateCloudWind()` runs before `UpdateCloudStorm()` in `Reset`, so `stormTime` is current. The transition control is a
     plain float the menu writes, which is acceptable.
   - `DrawCloudStormSection`/`DrawSceneSettings`/`DrawSettings`: UI, take upstream.
5. `ORGCloudMaps` storm NDF generation: no change. A rebuild still submits one `storm.{i}` dispatch per active instance.

### M2. #3279 cloud shadow history (b3633045e)

Upstream keeps the previous frame's filtered shadow volume and lerps toward it with weight 0.1 in `resampleShadowVolume`
(`TexShadowVolumeHistory : register(t38)`, gated by `info.historyValid`). It ping-pongs `texShadowVolume` and
`texShadowVolumeHistory` by swapping `unique_ptr`s.

ORG must not swap. `texShadowVolume` is a graph twin published under `ORGVolumetricClouds::kShadowVolumeId`
(VolumetricClouds.cpp ~686) and read by other features. Do this instead:
1. `VolumetricClouds.cpp::SetupVolumetricResources`: conflict-risk. Keep ORG's `MakeTexture3D` twin creation for
   `texShadowVolume` (published id) and `texShadowVolumeRaw`. Add `texShadowVolumeHistory` as a further unpublished twin
   (`ORGVolumetricClouds::MakeTexture3D(tex3d_desc, "PhysicalSky::VolumetricCloudShadowVolumeHistory")`). Keep the D3D11
   (graph off) path as upstream wrote it, swap included, but keep ORG's `if (!graph)` around the clears.
   `ShadersOK()` gains `texShadowVolumeHistory`, so it must exist in graph modes too.
2. `CloudTableList.hlsli`: add a `TexShadowVolumeHistory` slot. In `Volumetrics.cs.hlsl`, declare it as
   `ORG_HEADER_SRV(Texture3D<float>, TexShadowVolumeHistory, 38)` instead of upstream's raw `register(t38)` line, next to the
   other ORG header resources.
3. `ORGVolumetricClouds.cpp` (~650 and ~771-778): `const auto shadowHistory = CLOUD_TEX(texShadowVolumeHistory);`. In the
   `shadow-volume.resample` step, `resample.Set(Slot::TexShadowVolumeHistory, Bind::Srv(shadowHistory))`. Before the resample
   writes `shadowVolume`, copy `shadowVolume -> shadowHistory`, or copy after all of this frame's readers, the same way
   `kHistories` copies the screen histories. Copying before the resample is simplest: one 3D copy step ordered before
   `kShadowResample`. Add `gatedClear("neutral.shadow-history", shadowHistory, PhysicalSky::kClearShadowVolume, kNeutral)` beside
   the two existing shadow clears (~731), and give the texture `GraphResources::Lifetime::History`.
4. `historyValid` comes from `volMainHistoryValid` in the shared CB fill, as upstream intends. Neutral clears on new targets
   already drop it.
5. Shared HLSL: `ShadowExtinction` (delta-scaled extinction) needs no new bindings (`msTransportExtinction` is in the CB).
   ORG's hunk around the resample function (~1869, `ORG_HEADER_UAV` for `RWCloudShadowMean`) is adjacent: small textual conflict.

### M3. #3250 moon disc from moonlight (363ac0246)

1. `package/Shaders/Sky.hlsl` (ORG ~line 766, the `TEX && !DITHER && !CLOUDS && !MOONMASK` branch): upstream's block reads
   `Permutation::ExtraShaderDescriptor` twice (IsMoon, IsSecunda). Replace both with `SKY_EXTRA_DESCRIPTOR`. Native and DXC sky
   draws take the descriptor from `SkyDraw`, so the upstream form would pick the wrong moon or none at all on the graph.
   `SharedData.hlsli` (`moonDiscRadiance[2]`) and `PhysicalSky.h` (`CbData`) are shared and need no ORG layout change
   (`FeatureBuffer.cpp` packs by `sizeof`).
2. `src/Features/PhysicalSky.cpp::Reset`: conflict-risk + mirror. Upstream calls `UpdateMoonPhotometry(moonPhotometry[i],
   sky->masser/secunda, linearLightingActive)` from `Reset` and reads `globals::game::sky`. That includes the moon mesh's
   `BSSkyShaderProperty::GetBaseTexture()->name` and `moon->stateTextures[kFull]`. In ORG, `Reset` is render-thread and reads the
   engine only through `Block`. So:
   - Add to `PhysicalSky::Block` (PhysicalSky.h ~103): per moon (Masser, Secunda) `std::string boundTexture` and
     `std::string fullTexture` (empty when missing). `Block` has `operator==` default, so strings are fine.
   - Fill them in `PhysicalSky::Capture` inside the existing `CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky)` block, from
     `sky->masser` / `sky->secunda`, using the same skyrim_cast upstream uses.
   - Change `UpdateMoonPhotometry` to take `(photometry, boundPath, fullPath, linearLighting)` and call it from `Reset` with
     `frame->...`. Keep the rest of upstream's `discRadiance` lambda and the `masserColor/secundaColor * phase` scaling as written.
   - `MoonTexture::GetMeanColor` reads and decodes a DDS through `RE::BSResourceNiBinaryStream` on first use of each path. Where
     that runs is decision D1.
3. `src/Features/SkySync.cpp` (comment only), `src/Utils/UI.*` (`Util::ColorEdit3`), `SceneWidgetInterceptor.*`: shared.

### M4. #3276 ScreenRect type (01e6baa4e, Physical Sky parts)

1. `ORGVolumetricClouds.cpp` ~1527-1560: `voxelRect[2] > voxelRect[0] ...`, `stormRect[...]` and `(stormRect[2] - stormRect[0] ...)`
   stop compiling because `ScreenRect` now returns `Util::ScreenRect`. Use `!voxelRect.Empty()`, `!stormRect.Empty()`,
   `stormRect.Width()`, `stormRect.Height()`. `Impl::Put(frame, kStormRectOffset, stormRect)` keeps working only if
   `Util::ScreenRect` is 4 x uint32 (left, top, right, bottom). Add
   `static_assert(sizeof(Util::ScreenRect) == 16)` there, as upstream's `cloudDispatchCb` is now sized on it.
2. `src/Utils/Game.cpp::ProjectBoxToScreenRect` (new, shared): reads `globals::game::frameBufferCached` for the camera and the
   unjittered view-projection. ORG had already replaced those reads in `Storm.cpp`/`VoxelCloud.cpp::ScreenRect` with
   `Snapshot::FrameCamera::Main()` (render thread, snapshot camera). Upstream deletes those lines, so the fix moves into the
   helper: use `Snapshot::FrameCamera::Main().GetCameraPosAdjust()` and `.GetCameraViewProjUnjittered()`. **Overlap:** the SSS
   part of #3276 introduces this helper for SSS's face rect too, so whoever owns the SSS chunk edits the same function. Put this
   fix in one chunk only (recommended: the SSS chunk, with Physical Sky depending on it).
3. Storm.cpp / VoxelCloud.cpp `ScreenRect` bodies: take upstream's. ORG's `Snapshot::FrameCamera` lines disappear with them, which
   is fine once (2) is done.

### M5. #3200 low-quality toggles, left over from batch 17 (01687e5da)

What follows already: the shared `RenderVolumetricClouds` computes `lowW/lowH` with the trace stride, fills `cloudTraceScale` and
`cloudAmbientSHOnly` into `cloudData`, and passes both to `ORGVolumetricClouds::Stage`. The temporal and dispatch shaders read
`CloudTraceStride()` from the CB. Missing on the graph, all in `src/Features/PhysicalSky/ORGVolumetricClouds.cpp`:

1. **Bug: boundary `traceScale` is 0.** `Stage` (~1531) builds `PhysicalSky::CloudBoundaryCB boundary = { ... }` without
   `.traceScale`. The struct gained the field in #3200 and the designated initializer zero-fills it. `CloudBoundary.hlsl`
   computes `stride = 4.0 * traceScale` and divides by it, so the graph's cloud-boundary raster scale is infinite in every quality
   mode. Add `.traceScale = c.cloudTraceScale`. S, highest priority in this slice.
2. Voxel rect size (~1527): `f.voxelCloudManager.ScreenRect(c.bottomZ, (a_frame.renderW + 3u) / 4u, (a_frame.renderH + 3u) / 4u)`
   becomes `ScreenRect(c.bottomZ, lowW, lowH)` (the trace-res size, as upstream). S.
3. Fast reconstruction: add programs `{ L"reproject", { L"CLOUD_FAST_RECONSTRUCTION" } }` and
   `{ L"filterCloudWideFast", {} }` to the program list (~227-229), with matching `CloudProgram`/pass enum entries. In the schedule
   (~1577-1581) and the dispatch (~984), pick `kReprojectFast` when `f.settings.cloudFastReconstruction`, and the filter as
   `blurRadius == 1 ? kFilter : (fast ? kFilterWideFast : kFilterWide)`. Bindings are the same as for the existing
   reproject/filter steps. M.
4. Ambient SH-only (~1472): `const bool ambient = !f.settings.cloudAmbientSHOnly && c.ambientStrength > 0.f && (c.msAlbedo > 0.f ||
   c.stormCount > 0u);`. Upstream also ORs `cloudAmbientResourcesFailed` into the CB flag in the shared code, so that part already
   reaches the graph. In the `else` branch (~1522), still write the ambient CB phase, as upstream does when the grid is unused:
   `Impl::Put(frame, kAmbientOffset, PhysicalSky::CloudAmbientVolumeCB{ .phase = a_frame.ambientPhase });`. The SH-only main
   ray reads the phase from b2. Leaving `TexCloudAmbientLighting` bound is harmless. S.
5. Not mirrored on purpose: upstream allocates the ambient transport volumes lazily. ORG allocates them eagerly in graph modes
   (VolumetricClouds.cpp ~722, so the graph can declare them at setup); that costs about 30 MB (sweep 64x64x832 RGBA16F plus the
   cascades). Lazy allocation would need a graph rebuild. Leave it.

## Conflict-risk notes (merge-only, no follow-up beyond the resolution)

- `5dad195d8` (#3243) `PhysicalSky.cpp` `ModifyWater` / new `HoldWaterSampler` / `RestoreWaterSampler`: ORG wraps
  `globals::game::shadowState` in `CS_ENGINE_READ(ShadowState, RecordTime, ...)` (Modify) and `CS_ENGINE_READ(ShadowState,
  CapturePoint, ...)` (Restore). Carry the wrapper into `HoldWaterSampler` (RecordTime) and keep Restore's. The hooks change from
  vfunc 6/7 to SetupTechnique/RestoreTechnique (0x2/0x3). No other ORG code writes BSWaterShader 0x2/0x3 (FrameAnnotations,
  LLF, WaterReflectionCubemapFix and UnifiedWater hook 0x6 or 0x4 only). Native water does not run these hooks.
- `b46a49113` (#3256) `VanillaBinding.cpp::BindSkyResources`: keep ORG's `RenderGraph::Engine::Tripwire::Unwrap(CS_ENGINE_READ(Renderer,
  RecordTime, globals::game::renderer)->...depthSRV)` and choose kMAIN or kPOST_ZPREPASS_COPY with
  `CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData().depthStencil`.
- `PhysicalSky.cpp` and `VolumetricClouds.cpp` are heavily diverged in ORG (366 and 297 changed lines). Every hunk of #3250,
  #3279, #3214 and #3243 lands in ORG-restructured regions (Reset, Capture, SetupVolumetricResources, the graph hand-off).
- `Volumetrics.cs.hlsl` (309 ORG lines): ORG's `CS_ORG_BINDLESS` branch-free guards in `sampleCloudDensityFromContext` and
  `sampleWeatherCloudDensity` sit exactly where #3214 refactors (`WeatherCloudNoisePosition`, `SampleWeatherCloudModel`).
  Keep the ORG guards on top of upstream's new structure.

## Decision questions

**D1. Where should Physical Sky's moon texture measurement run in native and guest modes?**
Upstream #3250 measures each moon's bound phase texture and its full-moon texture: it reads and decodes the DDS through
`BSResourceNiBinaryStream` and averages it on the CPU, caching the result per path. It does this inside `PhysicalSky::Reset` the
first time a path is seen, which happens about once per in-game day per moon. In ORG, `Reset` runs on the render thread, and the
texture paths have to come from the game-thread snapshot (`PhysicalSky::Capture`) in any case. Options:
(a) decode synchronously in `Reset` on the render thread: simplest, and parity with upstream, but a one-off hitch of a few ms
on the render thread per new texture;
(b) decode in `Capture` on the game thread: the same one-off hitch, moved to the main thread;
(c) queue the decode as an async job, keyed by path. Until it is ready, the disc uses upstream's own fallback (`moonDiscRadiance.w = -1`,
the vanilla disc) and the moonlight uses phase 1, then it switches over when ready. No frame waits.
Recommendation: (c). It follows "async work gates readiness, frames never wait". The fallback already exists upstream (an
unreadable texture gives the vanilla disc), and the cost is about 30 lines more than (a).

## Notes outside this slice

- `ProjectBoxToScreenRect` (src/Utils/Game.cpp) is shared with the SSS part of #3276. See M4.2.
- Native mode draws no sun glare (pre-existing: `RenderDepth.h`, "no CS family draws the glare"). #3256 only fixes the D3D11 and guest
  path. If native parity should cover the glare, that is a separate port. It is not caused by this batch.

## B. Sync 18 triage, slice: SSGI, SSS, Skylighting, IBL, shared game shaders

Range 531781833..upstream/dev. ORG tree = 824b2913f. Merge state read from the sync18 worktree
(`org-port-worktrees/sync18`, merge in progress) where noted.

Sizes: S < 50 lines, M 50-200, L > 200.

| Commit | PR | Title | Class | ORG files | Work | Size |
| --- | --- | --- | --- | --- | --- | --- |
| 902cab022 | #3244 | fix(ssgi): upsample edge test and normal mip 0 | mirror | `src/Features/ScreenSpaceGI/ORGScreenSpaceGI.cpp` (`UsesStep`, `BuildsStep`, `MakeClient`) | Shaders are shared and merged cleanly (upsample edge test, prefilterNormal HALF/QUARTER gather). Mirror the C++ half: skip the prefilter-radiance step (and its `SSGI::Radiance` transient) when GI is off. Perf only. | S |
| 6515aef79 | #3253 | fix(ssgi): history ghosting, linear AO history, horizon mask | mirror + conflict-risk | `ORGScreenSpaceGI.cpp` (`kStepInfo`, `kOutputInfo`/`Fixed` declares, `MakeClient`, `StepBinds`), `features/Screen Space GI/Shaders/ScreenSpaceGI/common.hlsli`, `gi.cs.hlsl` | AO history becomes linear, resolved AO goes to a separate output. ORG full-res path publishes its history as the composite input, so it needs a separate resolved AO texture and gi.cs's new u5. The sync lead gated the new behaviour off under `CS_ORG_BINDLESS` (`SSGI_RESOLVED_AO_OUTPUT`); the mirror removes the gate. | M |
| 9b3179c26 | #3265 | fix(ssgi): exclude sky from GI radiance | mirror | `ORGScreenSpaceGI.cpp` (`kStepInfo`, `StepBinds` kRadianceDisocc), `radianceDisocc.cs.hlsl` resource list | New SRV t10 (scene NDC depth). The sync lead gated it off under `CS_ORG_BINDLESS` (`SSGI_SKY_EXCLUDED_RADIANCE`). Add the X-list entry and bind `in.depth`. | S |
| 01e6baa4e | #3276 | perf(sss): dispatch only the face screen rect (SSS + LandscapeSeamsFix parts) | mirror + conflict-risk + decision | `src/Features/SubsurfaceScattering/ORGSubsurfaceScattering.cpp` (`MakeClient` commit), `src/Features/SubsurfaceScattering.cpp/.h` (`BuildBlurConstants`, `DrawSSS`, ORG-early-return), `src/Features/DrawcallLimitFix/Integrations/SubsurfaceScattering/SubsurfaceScatteringIntegration.cpp` (`Commit`), SSS shaders | `validMaterials` is replaced by `skinBounds`; the graph pass and DCLF's commit hook still use `validMaterials`. The auto-merged shaders read a bare `DispatchOrigin`, which does not compile on either path in ORG (constants are `PerFrameSSS.<name>`). LandscapeSeamsFix, ShaderCache, State, TruePBR and Utils/Game parts are shared refactors. | M |
| 1176e3d69 | #3264 | perf(skylighting): unroll the probe sample loop | shared | `features/Skylighting/Shaders/Skylighting/Skylighting.hlsli` (ORG only changed its resource declarations) | None. The ORG declarations are above the loop, so it merges cleanly. Out-of-grid cells now read a wrapped probe with zero weight, which is safe under bindless. | - |
| cec55ed4c | #3220 | fix(ibl): apply distance fallback to specular | shared | `IBL.hlsli`, `DynamicCubemaps.hlsli`, `DeferredCompositeCS.hlsl` (also built by `src/ORGDeferredComposite.cpp`), `Lighting.hlsl` (DCLF builds the same source) | None. It adds no new inputs (`InInterior` and `iblSettings` are in shared constants), and the merged Lighting.hlsl already passes `input.WorldPosition` at all four call sites. Nothing else calls `GetDynamicCubemapSpecularIrradiance`. | - |
| baf7cbf54 | #3258 | fix(shaders): move EncodeScene out of PreExposure | shared | `package/Shaders/Common/Permutation.hlsli` (ORG-restructured: `ORG_LATCHED_PERMUTATION` / `DCLF_PULLED_ROWS` branches), `PreExposure.hlsli` | None beyond the merge. `EncodeScene` lands after the ORG `#if` chain, so all three permutation variants get it. PreExposure no longer pulls in Permutation, which is good for ORG compute shaders. Confirm with a full shader build (FXC + DXC + DCLF families) that no shader relied on that transitive include. | - |
| fe6459706 | #3280 | fix(lighting): stop shaded foliage sun leak | shared | `Lighting.hlsl`, `RunGrass.hlsl` (the DCLF/native families build these same files) | None. Merged cleanly (sync18 Lighting.hlsl ~3419/3479/3490, RunGrass ~1010). No ORG duplicate of this shadow code exists. | - |
| 2dabac9ee | #3278 | fix(effect): light effects from scene lighting | conflict-risk (shared, check native bindings) | `package/Shaders/Effect.hlsl` (ORG adds `EFFECT_ORG` and `DCLF_BINDLESS` paths, +645 lines; conflict already resolved in sync18), DCLF Effect family (`src/Features/DrawcallLimitFix/Features/Effects/EffectPrograms.cpp`, header views in `Core/Engine/Family/EngineDrawFamily.cpp`) | The logic is shared. Alpha-blended non-LIGHTING particles now run `GetLightingColor`: LLF clustered lights (t36/t37 + lights), Physical Sky `GetDirlightTransmittance` (TexShadowVolume t112), Skylighting and IBL ambient. In native and DCLF those permutations must resolve these header views. Check that native particles neither go black nor fail with NoView. `EFFECT_ORG` undefines those features, so it only gets sun + ambient (an existing gap, not new). | S (check) |
| 36e3bd779 | #3240 | fix(tree-wind): lean trees the same way as rain and snow | shared | `features/Tree Wind/Shaders/TreeWind/TreeWind.hlsli` (ORG added `TREE_WIND_ROWS`) | None. No CPU or ORG duplicate of the wind-direction math (grep `Wind.w`, `windAngle`). | - |
| d8885e36a | #3196 | perf(cache): compile Lighting PS without FXC opt | decision | `src/ShaderCache.cpp` (UU in sync18), `src/Utils/ShaderCompileFlags.h` | The flag is FXC-only. Native/DCLF build Lighting with DXC and need no equivalent. Guest on DXVK compiles Lighting PS with FXC by default (`DxcShaderStore`: DXC only where CS_SHADER_DXC says), so `/Od` DXBC now goes through dxbc-spirv. Upstream measured only native D3D11. See decision Q2. | S |

Counts (11 commits): mirror 4 (902cab022, 6515aef79, 9b3179c26, 01e6baa4e), shared 5 (1176e3d69, cec55ed4c, baf7cbf54,
fe6459706, 36e3bd779), conflict-risk 1 (2dabac9ee), decision 1 (d8885e36a). 01e6baa4e also carries a conflict-risk (a broken
auto-merge) and a sub-decision (Q1). 6515aef79 also carries a conflict-risk.

---

## Merge-blocking note for the sync lead (01e6baa4e)

`DiffuseExtractionCS.hlsl` (line 24 in sync18) and `SeparableSSSCS.hlsl` (line 33) auto-merged upstream's `DTid.xy += DispatchOrigin;`.
In ORG, `SSSCommon.hlsli` declares `struct SSSConstants` (not a cbuffer), and each shader reads it through the LATCH entry `PerFrameSSS`,
so a bare `DispatchOrigin` is undefined on both the D3D11 and ORG builds. It must read `DTid.xy += PerFrameSSS.DispatchOrigin;`
(as Burley.hlsli reads `PerFrameSSS.MeanFreePathHuman`). The struct member `uint2 DispatchOrigin;` after `MeanFreePathHuman`
merged correctly. The C++ `BlurCB` gains `DispatchOrigin[2]` + `padOrigin[2]`, and `static_assert(sizeof(LatchData) % 16 == 0)` still holds.

---

## Detail: SSGI (902cab022, 6515aef79, 9b3179c26)

Current sync18 state: the sync lead kept the shared logic and gated the two behaviour changes off for the graph build:
- `common.hlsli`: `#if !defined(CS_ORG_BINDLESS) #define SSGI_RESOLVED_AO_OUTPUT`. Under ORG, gi.cs still applies `ResolveAO`
  into the history (old behaviour), it does not declare `outAoResolved`, and the upsample writes AO without resolving it.
- `radianceDisocc.cs.hlsl`: `srcNDCDepth` and `SSGI_SKY_EXCLUDED_RADIANCE` exist only when `!CS_ORG_BINDLESS`.
- The D3D11 `ScreenSpaceGI.cpp`/`.h` merged with `texAoOutput`. ORG's out-of-line `GetOutputTextures()` (D3D11 fallback branch)
  now returns `texAoOutput`. Confirm that branch reads `texAoOutput->srv`, not `texAo[outputAoIdx]`.

Implementing agent, in `src/Features/ScreenSpaceGI/ORGScreenSpaceGI.cpp`:

1. Sky-excluded radiance (#3265)
   - Shader: in `RADIANCE_DISOCC_RESOURCES` add `X(SRV, Texture2D<float>, srcNDCDepth, 10)` after `srcPrevGISpecular, 9`. Drop the
     `!CS_ORG_BINDLESS` block and `SSGI_SKY_EXCLUDED_RADIANCE`, and let `LoadSurfaceRadiance` run on both paths.
   - `kStepInfo[kRadianceDisocc].views`: `10 + 6` becomes `11 + 6`.
   - `StepBinds` `kRadianceDisocc`: insert `Srv(in.depth)` after `Srv(s.spec)`, before the UAVs. `in.depth` is the final depth copy,
     the same texture D3D11's `Util::GetCurrentSceneDepthSRV()` gives (comment at line ~324).
2. Linear AO history + resolved output (#3253)
   - Shader: define `SSGI_RESOLVED_AO_OUTPUT` unconditionally, or remove the macro and restore upstream's code. Add
     `X(UAV, RWTexture2D<unorm float>, outAoResolved, 5)` to `GI_TRACE_RESOURCES`. Keep the write under `!HALF_RES && !QUARTER_RES`.
   - `kStepInfo[kGi].views`: `10 + 5` becomes `10 + 6`.
   - Resources: at full resolution the published `outputs[kAo]` is today also the history (`MakeClient`:
     `history = config.FullRes() ? fixed->outputs : fixed->partners`). Split AO there: the history goes to `partners[kAo]`, and
     `outputs[kAo]` becomes the resolved texture.
     - In `Setup`'s `declare`, let the AO partner exist at full resolution too. For example, pass `a_partner && i != kAo` as the
       "partner only below full res" flag, or add an `a_alwaysExists` flag. `partners[kAo]` is then R16_UNORM at display size in both modes.
       This is the extra full-res R16 texture D3D11 also added (about 16 MB at 4K).
     - In `GiState` add `const GraphResources::Texture2D* aoResolved` (full resolution only). In `MakeClient` at full resolution, set
       `state->ao = fixed->partners[kAo].Get()` and `state->aoResolved = fixed->outputs[kAo].Get()`. `aoScratch` stays `scratch[kAo]`.
       Below full resolution, nothing changes: the history is the partner, and the upsample writes `ResolveAO` into `outputs[kAo]`.
     - `StepBinds` `kGi`: append `Uav(s.aoResolved)` after `Uav(s.prevGeo)`. It is null, so `Bind::Unused()`, below full resolution.
     - Debug clears: `ClearHistory` should clear the AO partner. `NoChain` already clears `Out(kAo)`.
     - `Registrar`/`All()` already register every partner.
   - The history version key (`historyResets`, `config`) is unchanged. A build with the change starts from fresh histories anyway.
3. Prefilter radiance only with GI (#3244)
   - `UsesStep`: also skip `kPrefilterRadiance` when `!a_config.gi`. Optionally skip making `state->radiance` (`SSGI::Radiance`) when GI is
     off. `StepBinds` `kGi` passes `Srv(s.radiance.get())`, which becomes `Unused()` when null. gi.cs reads it only under `GI`.
   - `Commit`'s `open(kPrefilterRadiance, ...)` already goes through `UsesStep`.
4. Verify: SSGI at each resolution mode (0/1/2), GI on/off, temporal on/off, in native and guest. Compare AO darkness against the d3d11
   mode; before the fix, full-res ORG AO reads linear AO, so it is too light whenever AOPower differs from 1. Also check sky leak at the horizon with Physical Sky's
   sun disc.

Also note in gi.cs: ORG rewrote it (resource macros, `SsgiFrame.` prefixes, its own `pxL/pxR` AO neighbourhood). Every new upstream
constant reference (`Thickness` in the new `HorizonCosBack` calls, `GISaturation`, `GIDistanceCompensation`, `GICompensationMaxDist`,
`EffectRadius`, `AOPower` in `ResolveAO`, and `FrameDim`/`RcpFrameDim`/`MaxAccumFrames` in radianceDisocc's new motion cap) must read
`SsgiFrame.<name>`. The sync lead's `ResolveAO` already does. A DXC build of all SSGI permutations catches any it missed.

## Detail: SSS (01e6baa4e)

The upstream D3D11 flow: `BSLightingShader_SetupSkin` adds each facegen pass's world bound to `skinBounds`, `DrawSSS` projects them to
a padded screen rect (`GetDispatchRect`), dispatches `ceil(rect/8)` groups and writes `DispatchOrigin`, and `Reset` clears the bounds.

ORG points that use the old flag, and what each becomes:
1. `SubsurfaceScatteringIntegration.cpp` `Commit` (the DCLF colour commit): today `if (... || sss.validMaterials) return; ... sss.validMaterials = true`.
   DCLF's indirect skin draws bypass SetupSkin, so there are no per-geometry bounds. Become: `if (... || sss.skinBounds.fullScreen) return;`
   and set `sss.skinBounds.fullScreen = true` (see Q1 for the alternative).
2. `SubsurfaceScattering::DrawSSS` ORG early return (`if (ORGSubsurfaceScattering::Get().AfterDeferredPasses()) { validMaterials = false; return; }`):
   becomes `skinBounds.Clear()` there. Decide with the merge whether `Reset()` also clears it, as upstream does. Keep exactly one clear per frame,
   after the ORG commit consumed it.
3. `ORGSubsurfaceScattering.cpp` `MakeClient` commit lambda: replace
   `if (feature.validMaterials) { groups = Util::GetScreenDispatchCount(); OpenDispatch(...) }` with
   `if (!feature.skinBounds.Empty()) { const auto rect = feature.GetDispatchRect(); if (!rect.Empty()) OpenDispatch(kGateEntry, (rect.Width()+7)/8, (rect.Height()+7)/8, 1); }`.
   Write the latch only after the rect is known, with `DispatchOrigin = { rect.left, rect.top }`. For example, give
   `BuildBlurConstants(int a_mode, const Util::ScreenRect& a_rect)` the rect, or set `blurCBData.DispatchOrigin` before calling it.
   The D3D11 `DrawSSS` (d3d11 mode) takes the merged upstream code. Make it go through the same `BuildBlurConstants` so the two paths cannot drift.
4. Shaders: `PerFrameSSS.DispatchOrigin` (see the merge-blocking note). `SeparableSSS.hlsli` `saturate(sssAmount)` is shared.
5. Threading: `GetDispatchRect` reads `globals::game::graphicsState` and `frameBufferCached` (`Util::ProjectBoxToScreenRect`). In guest it
   runs on the render thread like D3D11. In native, with the full-screen fallback, only the size is read, which `GetScreenDispatchCount`
   already reads. If Q1 option B is taken, project with `Snapshot::FrameCamera`, not `frameBufferCached`.

Size: M (about 60-100 lines across the four files).

LandscapeSeamsFix and the `GetLightingTechnique` / `LightingTechniqueStart` helpers (ShaderCache.h, State.cpp, TruePBR.cpp): shared. ORG's
LandscapeSeamsFix changes (Tripwire unwrap, `CaptureResources`, engine reads) are elsewhere in the file. Optional cleanup, not required:
DCLF has about 36 hand-written `(descriptor >> 24) & 0x3f` decodes and `0x4800002D` constants (e.g. `SubsurfaceScatteringIntegration.cpp`,
`Core/Shading/LightingDescriptors.h`, `Core/Handoff/PrimaryCull.cpp`) that could use the new helpers. That is "none" for parity.

## Detail: Effect scene lighting (2dabac9ee)

The merged Effect.hlsl has no conflict markers left in sync18. The new `SCENE_LIT` block covers alpha-blended particles without
`LIGHTING`, gated at run time on `InWorld && !SkyObject && lightingInfluence > 0`. Things to check in native and DCLF (CPU-pipeline and GPU-driven):
- Particle permutations without LIGHTING now reach `LightLimitFix::lightGrid/lightList/lights` (ORG_HEADER_SRV t36/t37 and the lights buffer),
  `PhysSky::GetDirlightTransmittance` (TexShadowVolume, ORG_HEADER_SRV 112), Skylighting and IBL ambient. If the DCLF Effect family resolves
  header views per program from reflection (`EngineDrawFamily.cpp` `ResolveHeader`/`ResolveHeaderView`), nothing is needed. If it keys
  header tables on LIGHTING, those particles read handle 0. Test: native exterior with smoke/dust particles and Physical Sky volumetric
  clouds on; compare against d3d11 mode.
- `EFFECT_ORG` (the non-DCLF ORG build) undefines LLF, Physical Sky, Skylighting and IBL, so scene-lit particles get sun + ambient only.
  The same is already true for LIGHTING effects there, so this is not a new gap.

---

## Decision questions

**Q1. Subsurface Scattering in native mode: where does the face screen rect come from?**
Upstream (#3276) now dispatches the SSS passes only over a padded screen rect around the faces drawn this frame. It builds the rect from each
facegen geometry's world bound in the D3D11 `SetupSkin` hook. In native and DCLF, skin is drawn indirectly and that hook does not fire.
DCLF only reports through its colour-commit hook that some facegen pipeline was used.
Options:
- A. Native and DCLF draws mark the frame full screen (`skinBounds.fullScreen = true`). The image is the same as today's graph path. Native
  gets no perf gain; guest frames without DCLF-taken faces get the rect. Small change.
- B. DCLF publishes the world bounds of facegen objects it drew this frame (from its node records). The ORG commit projects them with the
  snapshot frame camera. Native gets the same perf win as D3D11. M-L: a new per-frame DCLF output plus a projection on the render thread.
Recommendation: A now, as part of the mirror. B as a later perf item, only if SSS shows up in native GPU timings.

**Q2. Guest mode: keep upstream's FXC skip-optimization for Lighting pixel shaders?**
Upstream (#3196) compiles Lighting PS with `D3DCOMPILE_SKIP_OPTIMIZATION` instead of `/O3`. It measured 3-4x faster FXC compiles and
6-13% less Lighting GPU time on native D3D11. In guest mode on DXVK, Lighting PS is still FXC by default and goes through dxbc-spirv.
Unoptimized DXBC may translate to worse SPIR-V, and nobody has measured that. Native and DCLF use DXC and are unaffected. The flag also
changes every Lighting PS's compile, so the first launch after the merge recompiles all Lighting shaders.
Options:
- A. Take it as is (shared code).
- B. Take it, then run one guest A/B of Lighting GPU time (`perf-quick`, Release) with and without it. Gate it off under DXVK if guest is slower.
- C. Gate it off under DXVK now and keep `/O3` for guest.
Recommendation: B. Compile time matters for cold caches, and the GPU effect through DXVK has to be measured, not assumed.

---

## Chunks (this slice)

- Chunk SSGI: the three SSGI mirrors (#3244, #3253, #3265). Files: `src/Features/ScreenSpaceGI/ORGScreenSpaceGI.cpp`,
  `features/Screen Space GI/Shaders/ScreenSpaceGI/{common.hlsli,gi.cs.hlsl,radianceDisocc.cs.hlsl,upsample.cs.hlsl}`, and a check of
  `src/Features/ScreenSpaceGI.cpp` `GetOutputTextures`. M total.
- Chunk SSS: the #3276 mirror (after Q1; A is the default). Files: `src/Features/SubsurfaceScattering/ORGSubsurfaceScattering.cpp`,
  `src/Features/SubsurfaceScattering.cpp/.h`, `src/Features/DrawcallLimitFix/Integrations/SubsurfaceScattering/SubsurfaceScatteringIntegration.cpp`,
  plus the shader fix if the sync lead has not made it. M.
- Check (no code unless it fails): Effect scene lighting in native and DCLF (#3278). It can ride with whichever chunk owns the DCLF Effect
  family or particles. No file overlap with the two chunks above.
- Measurement: guest Lighting FXC flag A/B (Q2), after the user's choice.

## C. Sync 18 triage: Volumetric Lighting, View Atmosphere, Post Processing, HDR, Effects11

Range 531781833..upstream/dev. ORG tree read at org_integration 824b2913f; base resolution at c58b10fc3.
Size: S < 50 lines, M 50-200, L > 200.

## Table

| Commit | PR | Title | Class | ORG files | Work | Size |
|---|---|---|---|---|---|---|
| bd35bfc4b | #3216 | fix(volumetric-lighting): apply loaded settings immediately | conflict-risk | src/Features/VolumetricLighting.cpp/.h | Keep ORG's side. ORG's `EarlyPrepass` compares `WantedEngineVL()` with `appliedVL` every frame, so loaded and reset settings already apply on the next frame. Native gives the engine nothing. Upstream's `ApplyIfChanged`, `operator==` on `Settings` and `SetupVL()` do not fit ORG's `CS::Setting` members. Drop them in the rebase. | none (resolve only) |
| cd2260cba | #3282 | fix(vl): occlude rays by fog and volumetric clouds | mirror (+ conflict-risk in Hooks.cpp / VolumetricLighting.cpp) | ISVolumetricLightingGenerateCS.hlsl (ORG list), ORGVolumetricLighting.cpp (generate step, registration key), ISCompositeLensFlareVolumetricLighting.hlsl (ORG list), RenderGraph/Engine/ImageSpace/ImageSpace.cpp (composite binds) | Both shaders now include PhysicalSky/Common.hlsli (and the fog header in generate) under PHYSICAL_SKY / EXP_HEIGHT_FOG. ORG builds both with the live feature defines, so the ORG (DXC) build breaks on the header SRVs until the lists and bindings are added. **Blocker after the merge.** | M (about 150-200 total) |
| 0e06285b2 | #3227 | fix(view-atmosphere): no unbind off render thread | shared | src/Features/ViewAtmosphere.cpp `ClearShaderCache` | Drop the trailing `Unbind()` in ORG's `ClearShaderCache`, which has an extra first line, so the hunk may not apply cleanly. `Unbind()` already returns early under ORG. Nothing in ORGViewAtmosphere*. | S (resolve) |
| 5d8afb0af | #3275 | fix(view-atmosphere): stop reflection fog flicker | mirror + conflict-risk | ViewAtmosphere.cpp `ReflectionParameters` / `RenderReflection`, ViewAtmosphere.h, ORGViewAtmosphereReflection.cpp, Reflection.cs.hlsl (ORG list) | Reflection medium history (ping-pong plus a history weight with a validity rule). ORG factored the parameter fill into `ReflectionParameters(flags)`, shared by both paths, and upstream edits it inline in `RenderReflection`. The terrain blur and the TerrainShadows.hlsli overload are shared HLSL. | M |
| 10b6f74c7 | #3235 | perf(pp): release idle color scratch targets | none | PostProcessing.cpp | The `colorTargets` pool is the D3D11 chain's (`GetColorTarget`). The graph chain (ORGPostProcessing + ORG/*) uses transient graph targets, so the pool is empty in graph modes. A small textual merge in `Prepass` only. | none |
| c90aec074 | #3246 | refactor(pp): widen asphere index math | shared | PostProcessing/PhysicalLensModel.h (included by ORGPhysicalLens via PhysicalLensImagingGPU.h / PhysicalLensZoom.h) | The merge carries it. | none |
| 03f777158 | #3257 | fix(hdr): keep TAA history in float targets | shared | HDRDisplay.cpp `kLDRTargets` (also feeds ORG's `PlanTarget` in `PostPostLoad`), ISTemporalAA.hlsl (ORG ImageSpace builds the same file) | The two new entries go into the shared array. In graph modes `PlanTarget` sets the unbacked kTEMPORAL_AA_ACCUMULATION_1/2 handles to RGBA16F. `ImageSpace::TAAHistory0/1` take that format through `OwnedDescLike`. Check after the merge that the entries landed in the one `kLDRTargets` array, and look for a "declared in format" log line for the TAA targets. Graph modes plan these targets unconditionally (not only with HDR on), as the other LDR targets already are. Cost at 4K: about +66 MB if the targets were 32-bit before. | none (verify) |
| ff1b52e52 | #3225 | fix(effects11): guard adapted luminance target | shared | Effects11/EffectManager.cpp | D3D11 path only. ORG FX runtime has no adapted-luminance publish yet (see #3181 below). The port should use ImageSpace's own parity, not the engine's downsample-walk replay, so it needs no guard. | none |
| dbff1c6c3 (ProceduralSun.hlsli part) | #3269 | feat(presets): ship and auto-apply default presets | shared | features/Effects11/Shaders/Effects11/ProceduralSun.hlsli | Uses `SunDisc::MaxRadiance` (Common/SunDisc.hlsli). ORG FX runtime compiles the same file. | none |
| 1bd3f69cd (open item) | #3181 | fix(effects11): publish adaptation to engine | port | Effects11/ORG/ORGFxRuntime.cpp, RenderGraph/Engine/ImageSpace/ImageSpace.h (+ ChainSteps.inl accessor) | Not done in ORG. See below. | M |
| 15be229eb (open item) | #3199 | perf(pp): combine composite and colorgrading | decision | PostProcessing/ORG/ORGComposite.cpp, ORG/ORGColorGrading.cpp, ORGPostProcessing.cpp | Not done in ORG: the graph runs separate composite, grade and output-copy passes. The "shared targets" half is moot on the graph, because transient targets alias. | M-L if ported |

Counts (9 slice entries + 2 open items):
Per class: none: 10b6f74c7. shared: 0e06285b2, c90aec074, 03f777158, ff1b52e52, dbff1c6c3 (ProceduralSun part). mirror: cd2260cba, 5d8afb0af. conflict-risk only: bd35bfc4b. port: #3181. decision: #3199.
So: none 1, shared 5, mirror 2, conflict-risk 1, port 1, decision 1.

## Mirror: cd2260cba (#3282), VL occluded by fog and clouds

This is a must-do right after the merge. Both ORG programs are built with the D3D11 feature defines: `ORGVolumetricLighting::FeatureDefines()` and ImageSpace's `LiveDefinesOf` both take `ShaderCache::GetCompileDefines`. PhysicalSky and ExponentialHeightFog both return `HasShaderDefine(ImageSpace) = true`. So PHYSICAL_SKY and EXP_HEIGHT_FOG are defined. The new includes declare their resources with `ORG_HEADER_SRV`. In a CS_ORG_BINDLESS build these expand to `ResourceDescriptorHeap[OrgHandle_<name>]`, and no handle exists, so DXC fails and the VL generate and the composite programs do not build.

### Part 1: generate (package/Shaders/ISVolumetricLightingGenerateCS.hlsl + src/Features/VolumetricLighting/ORGVolumetricLighting.cpp)
- Shader, ORG list `VL_GENERATE_RESOURCES` (top of file, CS_ORG_BINDLESS block):
  - Add `X(EXTERN, Texture3D<float>, TexShadowVolume, 112)` and `X(EXTERN, Texture2D<float4>, MeanProfile, 69)`. 69 is the cloud shadow mean; take the name from Reflection.cs.hlsl's list.
  - Add `UNREAD` entries for every other `ORG_HEADER_SRV` that PhysicalSky/Common.hlsli (non-prepass branch), ShadowVolume.hlsli and ExponentialHeightFog.hlsli declare: TexTrLut 61, TexSvLut 62, TexApLut 63, TexApShadow 64, TexSkyTail 66, TexDiskPhaseLut 106, TexLightningChannels 113, TexLightningReflection 109, TexVolTr 110, TexVolLum 111, TexVolCubeTr 114, TexVolCubeLum 115, TexVolCubeDepth 67, TexCloudDiffuseTransport 70, ExponentialHeightFogIntegratedLightScattering 19, …Far 22, plus whatever CloudShadows/IBL/DynamicCubemaps headers pull in under the live defines.
  - Use features/Atmosphere and Fog/Shaders/ViewAtmosphere/Reflection.cs.hlsl's `VIEW_ATMOSPHERE_REFLECTION_HEADER_RESOURCES` as the template. It already lists Physical Sky's header SRVs.
  - Check whether `GetDirlightTransmittance` reads TexTrLut. It does not (only the shadow volume). `ExponentialHeightFog::GetSunlightFogAttenuation` reads SharedData only.
  - FrameBuffer comes through the SHARED entry (ORG_SHARED_CONSTANTS). D3D11 had to bind per-frame at b12 by hand; ORG does not.
- C++ `Make` → `add("generate", …)` lambda (around line 720):
  - Append bindings in list order: `Bind::Published(ORGVolumetricClouds::kShadowVolumeId)` and `Bind::Published(ORGVolumetricClouds::kCloudShadowMeanId)` when the clouds are on the graph. Otherwise use the null descriptor (`DCLF::GpuTextures::Get().NullBinding()`), as ORGViewAtmosphereReflection's `cloud()` lambda does, or `Bind::Unused()` if the list kind allows it.
  - The UNREAD entries need no binding, according to ShaderBindings' kinds. Check ORGModuleServices OrgResources.hlsli for UNREAD semantics.
- Registration key: the generate's `shared` inputs (`shadowHeights`, `cloudShadows`) gain a "clouds" bool, as `ReflectionInputs::clouds` does, from `physicalSky.VolumetricCloudsEnabled() && ORGVolumetricClouds::OutputsWritten()`. Add the client's `DependsOn` on `physicalSky.settings.enableVolumetricClouds`. A registration that binds the published cloud ids before they exist fails declarability, so keep the existing "waits for … to be published" path.
- Ordering: D3D11 reads last frame's shadow volume, because Physical Sky renders after the VL generate. On the graph, the published persistent volume read before its writer in the frame must give the previous frame's contents. Check the schedule window (render-graph-schedule.md) that it neither pulls the cloud passes ahead of the VL anchor nor adds a cross-queue wait. If the graph reorders, accept it only if the frame cost does not move. Otherwise ask.

### Part 2: composite (package/Shaders/ISCompositeLensFlareVolumetricLighting.hlsl + src/RenderGraph/Engine/ImageSpace/ImageSpace.cpp)
- Shader: the PS reads `PhysSky::SampleDirLightTr(VLSourceSampler)`, which needs TexTrLut (t61) and SharedData.
  - Add to `ISCOMPOSITE_ORG_RESOURCES`: `X(EXTERN, Texture2D<float4>, TexTrLut, 61)`, plus UNREAD for the other Physical Sky header SRVs, as in part 1. The include is guarded `PSHADER && VOLUMETRIC_LIGHTING && PHYSICAL_SKY`, so the VS stage and the lens-flare-only form are unaffected.
  - The ORG block must also define `ORG_HEADER_RESOURCES` so the header uses the handle macros. VL's generate does this.
- C++: ImageSpace's `EffectInfo` table (around line 229) has fixed SRV counts. `FeatureBinds` (around line 1066) exists only for the SAO composite (`features = true`), and its last `read` already handles `ORGPhysicalSky::kTransmittanceLutId`.
  - For `ISCompositeVolumetricLighting` and `ISCompositeLensFlareVolumetricLighting`, add the TrLut handle when `has("PHYSICAL_SKY")`. Either generalise `features` to a per-effect list of header reads, or add a small dedicated flag that appends `Bind::Published(ORGPhysicalSky::kTransmittanceLutId)`. The missing-feature path (line ~1348, "is not published … pass is left out") then covers Physical Sky being off the graph.
  - The read masks (`reads`) are computed per define set (line ~172). Check that the new EXTERN entry is accounted for there.
- D3D11 side (Hooks.cpp `isVLGenerate` / `VolumetricLighting::SetGenerateResources`): this is the d3d11-mode path and is shared.
  - ORG's Hooks.cpp diverges heavily (218 lines differ from base in this area). Watch the resolution: ORG reads engine globals through `CS_ENGINE_READ`, so `*globals::game::perFrame.get()` in `SetGenerateResources` may need the `CS_ENGINE_READ(BoundState, BoundState, globals::game::perFrame)` form that ViewAtmosphere.cpp uses.
- Test: native and guest, exterior with volumetric clouds and fog. Compare VL shafts against d3d11 mode under cloud cover (shafts should dim). In ORG logs, no "generate waits" loop.

## Mirror: 5d8afb0af (#3275), reflection medium history

Upstream:
- ping-pongs ReflectionLuminance/Transmittance;
- reads the previous pair at t125/t126 in Reflection.cs.hlsl (`ViewAtmosphere::Luminance/Transmittance.Load`);
- blends with `history.x`.

`history.x` = `settings.historyWeight` (clamped 0-0.99) only when all of these hold:
- the last update was the previous frame or the same frame;
- no `ShouldResetHistory()`;
- `reflection.flags` are unchanged.

Otherwise it is 0.

### Shared code (ViewAtmosphere.cpp/.h), conflict-risk
ORG's `ViewAtmosphere::ReflectionParameters(const ReflectionFlags&)` builds the words for both paths. Upstream writes `reflection.history` inline in `RenderReflection`.
- Resolve by giving `ReflectionParameters` a history-weight argument: `ReflectionParameters(flags, float a_historyWeight)` writes `reflection.history = {w,0,0,0}`. The `Parameters` struct already has `float4 history`.
- The D3D11 `RenderReflection` keeps upstream's ping-pong members (`reflectionLum[2]`, `reflectionTr[2]`, `reflectionIndex`, `reflectionFrame`, `reflectionFlags`), its 125/126 binds and the `ClearShaderCache` reset `reflectionFrame = UINT32_MAX`. It computes validity and passes the weight.
- Validity compares flags. ORG has `ReflectionFlags::Bits()`; compare the words' flags or `Bits()`.

### ORG port (src/Features/ViewAtmosphere/ORGViewAtmosphereReflection.cpp)
- Shader list (Reflection.cs.hlsl `VIEW_ATMOSPHERE_REFLECTION_HEADER_RESOURCES`): change `ViewAtmosphereLuminance 125` and `ViewAtmosphereTransmittance 126` from UNREAD to EXTERN. Update `kCommonWords`, now 4 + 1 + 1 + 18. It is currently 16 header entries.
- Resources: today `luminance` and `transmittance` are single persistent, published textures that DCLF's face draws read in the same frame. Keep the published ids pointing at the current output, so readers do not change. Two options:
  - (a) Recommended: add a persistent history pair (`ViewAtmosphere::ReflectionLuminanceHistory`, `…TransmittanceHistory`; R16G16B16A16_FLOAT 32³, born zero and one), bound as the EXTERN 125/126 to the medium, plus a gated copy pass (current → history) after `medium` in the same builder. Cost: 2 × 256 KB and two tiny copies.
  - (b) Bind the published output itself as both the history SRV and the UAV. Not valid: same-resource SRV and UAV in one dispatch.
  - (c) Real ping-pong with republishing each frame: no, because published ids are one version.
- History weight in `Commit()`:
  - valid = this run is the frame after the last run (`ranFrame` holds `FrameClock::BeginFrame()`; keep the previous value before overwriting);
  - and no graph history reset: use the same reset ORG's shared volume uses for `ParametersFor(…, a_continuous)`, i.e. `ViewAtmosphere.cpp` around line 365 and its ORG counterpart in ORGViewAtmosphere.cpp;
  - and `FlagsOf(*held).Bits()` equal to the last run's;
  - and the last run was a medium run, not a clear.
  - Then `words = ReflectionParameters(FlagsOf(*held), valid ? clamp(settings.historyWeight.Adopted(), 0, 0.99) : 0)`. Use the adopted revision's value, as the other ORG reads do.
- Test: exterior, sunrise or sunset with fog, water reflection view. Look for reflection fog flicker against d3d11 mode with consecutive shots.

## Port: #3181 (1bd3f69cd), Effects11 adaptation published to the engine (batch-17 open item, not done)

Upstream, after the ENB effects, writes ENB's adaptation value (broadcast of texel 0's `.x` into all channels, `CopyPS.hlsl` `BROADCAST_FIRST_TEXEL`) into the engine's adapted-luminance target of this frame. That target is the one `ImageSpaceEffectHDR::Render` last wrote. When adaptation does not run, upstream writes neutral 1.0. It also re-points `luminanceHistory`, so the engine's next adaptation and every engine/CS reader of the luminance see ENB's value.

In ORG:
- ORGFxRuntime runs the adaptation (`Technique(Fx::Adaptation, "Draw", "Adaptation", …)` and the copy to `AdaptationHistory`, around line 1467) but publishes nothing.
- On the graph, the engine luminance pair is CS's `ImageSpace::AdaptedLuminance0/1` (ChainSteps.inl `kAdaptedIds`). DCLF's draws find it through `ImageSpace::AdaptedLuminanceOf/AdaptedLuminanceIds` (DrawcallLimitFix/Core/Extensions/FrameBindings.cpp ~546).
- So with an ENB preset on the graph, effects, sky and others read the vanilla adaptation, which is the bug #3181 fixed.

Work:
1. ImageSpace (`ImageSpace.h` + `ChainSteps.inl`): an accessor for the adapted id the HDR step wrote this frame (the parity the held build uses). The pair's parity is known in ChainSteps (`chain.adapt[]`).
2. ORGFxRuntime: after the adaptation step, add a raster pass that writes `Adaptation`'s texel 0 `.xxxx` into that published target. Compile `Effects11/CopyPS.hlsl` with `BROADCAST_FIRST_TEXEL` for DXC, or use a 1-line CS.
   - When `run(Fx::Adaptation)` is false, add a clear to {1,1,1,1}. This matches upstream's neutral value.
   - The FX chain must be ordered after the HDR adapt step. It is, since FX replaces the tonemap.
   - The write must also be what next frame's adapt reads as "previous". Check that the adapt step reads the other parity's published id, which gives the same effect as re-pointing `luminanceHistory`.
3. No downsample-walk replay and no #3225 guard. Do not use `GetEngineAdaptedLuminanceTarget` on the graph.

Size M (about 80-120). Test: an ENB preset with adaptation. Toggle the ENB adaptation and compare Effect-shader and sky brightness against d3d11 mode.

## Decision: #3199 (15be229eb), fused Composite + Grading and shared targets (batch-17 open item, not done)

Upstream draws Composite with `COMPOSITE_APPLY_LUT` straight into Color Grading's target, which saves the grade pass. With grading off and nothing after it, upstream uses `COMPOSITE_CONVERT_OUTPUT` and draws straight into the output conversion target, which saves the final copy's shader work. Both apply only with linear lighting and an R32G32B32A32 composite output. The shared targets (RasterPass and ColorGrading texColor reuse) are D3D11 pool details; the graph's transient aliasing already covers them, so that half is **none**.

The ORG chain runs ORGComposite, ORGColorGrading and the output copy as separate passes. That gives the same image, without the saving.

Question: "Upstream #3199 fuses Post Processing's Composite with Color Grading (and with the output conversion when grading is off) to save one full-screen pass. The ORG graph chain still runs them as separate passes, with the same image. Should the graph chain get the same fusion?"
- A: port both fusions into ORGPostProcessing's build order. ORGComposite gets the Graded and Converted program variants and binds the LUT/grade constants or the copy constants; the grade pass and copy are dropped from the order when fused. M-L, about 200 lines.
- B: port only Composite + Grading, the common case with linear lighting and grading on. M, about 120 lines.
- C: leave the graph unfused, record it as a known perf difference, and revisit with a GPU-time measurement.
- Recommendation: B, after the correctness items. Measure the saved pass first: one RGBA32F full-res read and write, about 0.1-0.3 ms at 4K. If it is under 0.1 ms in native, take C.

## Proposed chunks (no file overlap)

- **Chunk VL (blocker, first):** cd2260cba both parts.
  - Files: package/Shaders/ISVolumetricLightingGenerateCS.hlsl, package/Shaders/ISCompositeLensFlareVolumetricLighting.hlsl, src/Features/VolumetricLighting/ORGVolumetricLighting.cpp/.h, src/RenderGraph/Engine/ImageSpace/ImageSpace.cpp (composite effect binds only).
  - Also checks the Hooks.cpp / VolumetricLighting.cpp resolution of #3282 and #3216.
- **Chunk VA reflection:** 5d8afb0af (and the #3227 resolution).
  - Files: src/Features/ViewAtmosphere.cpp/.h, src/Features/ViewAtmosphere/ORGViewAtmosphereReflection.cpp, features/Atmosphere and Fog/Shaders/ViewAtmosphere/Reflection.cs.hlsl.
- **Chunk FX adaptation:** #3181 port.
  - Files: src/Features/Effects11/ORG/ORGFxRuntime.cpp, src/RenderGraph/Engine/ImageSpace/ImageSpace.h, src/RenderGraph/Engine/ImageSpace/ChainSteps.inl (accessor), features/Effects11/Shaders/Effects11/CopyPS.hlsl (DXC check only).
  - Does not touch ImageSpace.cpp; Chunk VL owns that file. Put the accessor body in ChainSteps.inl next to `AdaptedLuminanceIdOf`.
- **Chunk PP fusion (only if decision A/B):** src/Features/PostProcessing/ORG/ORGComposite.cpp, ORG/ORGColorGrading.cpp, src/Features/PostProcessing/ORGPostProcessing.cpp/.h.
- Verify only, no lead: #3257 TAA history format log line in graph modes.

## User decisions (2026-11-29)
- D1 (moon texture measurement, #3250): async job keyed by path; upstream's fallback until ready; no frame waits.
- Q1 (SSS face rect, #3276): native/DCLF mark SSS full screen for now; add the missing face rect to docs/development/dclf-open-defects.md "Graph-mode port gaps".
- Q2 (FXC skip-optimization for Lighting PS, #3196): take it, then one guest Release A/B of Lighting GPU time; gate off under DXVK if guest is slower.
- D4 (PP fusion, #3199): port both fusions (Composite + Grading, and Composite + Conversion when grading is off) to the graph.
- D5 (default preset auto-apply, #3269): accept the new defaults everywhere; regenerate cs-test references and perf baselines once after the merge.
