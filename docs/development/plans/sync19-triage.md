# Upstream sync batch 19: ORG follow-up triage

Range: `7e53d43e8..upstream/dev`, 50 first-parent commits (#3293-#3369, plus Weblate #2689). `sync/vulkan-base` has the merge
(`81c1f24b8`). The ORG tree was read at `org_integration` HEAD `5a520db25`. The in-progress integration merge was read in
`org-port-worktrees/sync19` where noted (merge base `c58b10fc3`). Read-only: nothing was built or run.

Sizes: S < 50 lines, M 50-200, L > 200.

## Counts

Primary class per commit (the table is the source of truth; several mirrors also carry conflict-risk):

| Class | Count | Commits |
| --- | --- | --- |
| none | 6 | #3293 #3294 #3296 #2689 #3322 #3334 |
| shared | 28 | #3295 #3298 #3307 #3308 #3311 #3312 #3313 #3314 #3315 #3319 #3330 #3332 #3333 #3336 #3337 #3338 #3339 #3340 #3345 #3346 #3347 #3349 #3351 #3352 #3355 #3356 #3357 #3369 |
| mirror | 11 | #3305 #3309 #3317 #3321 #3326 #3329 #3331 #3335 #3350 #3354 #3359 |
| port | 0 | (the one new behaviour that needs an ORG port, #3166, sits under decision D1) |
| decision | 1 | #3166 (D1) |
| conflict-risk | 4 | #3310 #3316 #3320 #3360 |
| **total** | **50** | |

Mirrors that also carry conflict-risk (UU files in the sync19 worktree): #3305 (Water.hlsl auto-merged), #3317, #3321, #3329,
#3331, #3350. #3166's CloudShadows half is folded into the #3331 mirror.

Batch-18 carry-over: every "Ports and mirrors noted" item and every triage chunk (C1-C9) and decision (D1, Q1, Q2, D4, D5) is done
or settled, except the SSS face rect (Q1 B, recorded as a graph port gap, not scheduled). Four lead open items carry over as checks or
known gaps (see the batch-18 section).

## Urgent (before or right after the merge commit)

1. **Graph cloud reflections break with #3335** (blocker, chunk C1). Upstream split the cubemap trace: `renderCubemap` now writes
   only the low layer to a new structured buffer, and a new `renderCubemapUpper` dispatch adds the middle layer and writes the cube
   textures. The merged `CloudReflection.hlsli` (sync19 worktree, line 22) declares
   `RWStructuredBuffer<CloudReflectionLayer> RWCloudReflectionLower : register(u4)` with no `ORG_HEADER_UAV`, so the graph's
   bindless cube programs either fail to build or write an unbound UAV, and the graph never runs the upper pass, so `cubeTraceTr/Lum/Aux`
   are no longer written at all. Fix in C1 (detail below).
2. **ORG's own 64-entry define arrays** (#3316, sync lead, then a grep check). Upstream widened every `std::array<D3D_SHADER_MACRO, 64>`
   in ShaderCache.cpp to `kMaxShaderDefines` (128) because the per-type writers do not bounds-check and many-feature Lighting
   permutations overflow 64. ORG has four more arrays upstream never had, at `org_integration` ShaderCache.cpp:
   `SetNextDxvkShaderName` (~2736), `GetDefinesString` (~2861), and both `GetCompileDefines` overloads (~2891, ~2898). The two
   `GetCompileDefines` feed every graph and DCLF program build (`ImageSpace::LiveDefinesOf`, DCLF families), so an overflow there is
   memory corruption, not a compile error. `GetDefinesString` passes its array to the widened `MergeDefinesString` and will fail to
   compile until widened. After the merge: `git grep "D3D_SHADER_MACRO, 64" -- src` must be empty.
3. **Graph water with the HorizonFix plugin** (#3305, chunk C3, interim gate now). The merged `Water.hlsl` (sync19, line 1094) now
   includes `Common/ViewMedium.hlsli` and calls `ApplyFarWaterMedium` under `HORIZON_FIX && (PHYSICAL_SKY || EXP_HEIGHT_FOG)`. The
   water family builds with `CS_ORG_BINDLESS` + `ORG_HEADER_RESOURCES` but without `VIEW_ATMOSPHERE_ORG_HANDLES`, so
   `ViewAtmosphere::Luminance/Transmittance/Data` resolve to `ResourceDescriptorHeap[0]` (a wrong or mistyped descriptor) and
   `TexMediumCloudDepth` falls to a bare `register(t116)`. Only users with the HorizonFix plugin hit it, but there it is a likely device
   fault. Interim (sync lead, one line each): add `&& !defined(CS_ORG_BINDLESS)` to both `#if` lines (include at ~1094, call at ~2183).
4. **No live sky read on the render thread** (#3329, sync19-sky resolving `PhysicalSky.cpp` / `SkySync.cpp`). Upstream's
   `PhysicalSky::Reset` now calls `skySync.GetComputedDirection(sky, ...)` and `GetDirectionalLightBlend(sky)`, which read
   `sky->root->world.rotate`. ORG's `Reset` is render side and reads `SkySync::Block`. The resolution must take the directions from the
   block (fields below), not from `globals::game::sky`. Chunk C2 picks up whatever the merge leaves.

## Table

| Commit | PR | Title | Class | ORG files | Work | Size |
| --- | --- | --- | --- | --- | --- | --- |
| 91d176e2c | #3293 | Nexus feature list to changelog | none | - | CI and `feature_version_audit.py`. | - |
| feaf48138 | #3294 | Effects11 Nexus mod ID | none | - | ini metadata. | - |
| 7bd46202b | #3295 | presets: washed out IMODs | shared | - | Default pack data. May move cs-test refs (D5 policy: regenerate). | - |
| 064adb0b0 | #3296 | icon fonts in the core zip | none | CMakeLists.txt | Packaging; merge only. | - |
| 8b7bc8161 | #3298 | interior auto exposure range | shared | - | Default pack data; interior refs may move. | - |
| e04c8e0d2 | #3305 | HorizonFix far water like game water | mirror + conflict-risk (urgent 3) | ORGViewAtmosphere.cpp `CompositeDesc`, Water.hlsl, DCLF water family | Composite gets `HORIZON_FIX`; water family needs the view-medium handles or the gate. ImageSpace DoF/SSR get the define through `LiveDefinesOf` (ShaderCache ImageSpace defines). | M |
| 2e4796248 | #2689 | Weblate translations | none | - | Merge regenerated the locales. | - |
| 891f1cb3a | #3320 | upload shared data in menus | conflict-risk | Hooks.cpp `MenuManagerDrawInterfaceStart`, Upscaling.cpp `PostDisplay` | Base took the move. In ORG, call `UpdateSharedData(false)` (ORG's one-argument form) after the `Scaleform::OwnsUiPoint()` early return, so D3D11/guest get it and native's UI replay keeps the frame's latched constants. ORG's `PostDisplay` call can stay (it runs after the resize steps). | resolve |
| b59620509 | #3321 | disable features while FWMF map is open | mirror + conflict-risk | PhysicalSky.cpp `Reset` (~840), ORGScreenSpaceGI.cpp, State.cpp | Sky: add the flat map to ORG's snapshot menu test. SSGI: the graph has no per-frame skip (detail). State.cpp reorder is merge only. | S-M |
| 8c950bb52 | #3166 | render the reflection cubemap outdoors | decision (D1) + port | WaterReflectionCubemapFix.cpp/h, Native/WaterEffects.cpp, DCLF Reflection/ReflectionFaces.cpp; CloudShadows part -> #3331 | CS-owned `TESWaterReflections` updated each sky-lit exterior frame with no other face render. Native never calls `Main::RenderWaterEffects`; guest's direct `UpdateActor` bypasses DCLF's call-site `Update` hook. See D1. | L |
| 7ea7eac15 | #3322 | flesh out translations | none | - | Locales. | - |
| 4a633f39e | #3326 | honour cast shadows flag | mirror | DCLF Core/Handoff/ShadowViews.cpp `ShadowCasterReject` | DCLF ports `GetRenderPasses_ShadowMapOrMask` and still lets a non-caster through with shadow global 0 and into the VL copy with global 2. With the fix installed, `!(flags & Bit(9))` must return `NoCastShadows` for every global (sun cascades, VL, local shadows). | S |
| 9f290c5b4 | #3316 | widen the define arrays | conflict-risk (urgent 2) | ShaderCache.cpp | Widen ORG's four extra arrays too; keep the 32 user-define cap where user defines are written in front. | S |
| 8aa7fc058 | #3310 | lock renderer for flowmap build | conflict-risk | UnifiedWater/Flowmap.cpp, Utils/D3D.cpp/h | Keep ORG's CPU compose (no command list, no lock). `MultithreadScope` has no ORG caller, so take its removal and `RendererLock`. `SaveTextureToFile` (now locking) has no ORG caller. | resolve |
| a93b86f80 | #3312 | timed location rules indoors | shared | SceneSettingsResolve.cpp | ORG resolves from the captured context; the hour gate is shared. | - |
| e73294505 | #3313 | reuse the retained Graphics tab | shared | NativeMenu/Vendor/VanillaSettingsEngine.cpp | Menu, no ORG divergence. | - |
| 0b881715b | #3307 | shader worker startup crash | shared | ShaderCache.cpp/h | `TryTakeNext(ShaderCache&, ...)`; merge only. | - |
| a3f6a56fa | #3308 | repair stale water materials | shared | UnifiedWater.cpp/h | Game-side `AddWater` detour under the water system lock. Writes `entry->waterMaterial` directly (no property event), which DCLF's water scene feature does not track; nothing to mirror. | - |
| 27af045be | #3311 | preserve regional light emittance | shared | EngineFixes/RegionLightEmittanceFix | Game-side byte patch. | - |
| f9de624ca | #3317 | cache unchanged atmosphere LUTs | mirror | ORGPhysicalSky.cpp `Impl::Commit` | Open gate entries 0 and 1 (transmittance, multiscatter) only when the LUT key changed. Detail below. | S-M |
| d74950885 | #3315 | skip unchanged skin uploads | shared | Skin/Runtime/Renderer.cpp | D3D11 CB only; DCLF's skin reads its records. ORG already keeps `lastGeometryData`; merge both. | - |
| 511ed2993 | #3319 | keep lightning overhead | shared | SkySync.cpp/h | Game-side; `directionalFlashActive` replaces `flashWeight` in ORG's `workingColors` path. | - |
| 2795a1b5e | #3334 | correct locale strings | none | - | Locales. | - |
| f8806b636 | #3338 | whitelist DLC1HunterHQWorld | shared | PhysicalSky.h, pack data | Default. | - |
| 805195c0f | #3333 | skip hidden vanilla cloud layers | shared (check) | Sky.hlsl | VS culls hidden clouds by `InWorld && !InReflection`. DCLF's sky family must set both bits as the engine does, or Cloud Shadows' reflection faces lose their clouds. | check |
| 97ba390fd | #3336 | split vertex AO | shared | PBRMath.hlsli, Lighting.hlsl, RunGrass.hlsl | No ORG-only copy of the formula. | - |
| 05783805f | #3339 | skylighting skip uncovered loads | shared | Skylighting.hlsli | Branch nesting only. | - |
| 49da22d04 | #3340 | IBL split diffuse terms | shared | IBL.hlsli | New overloads with default arguments; all callers are shared. DXC check. | - |
| c2125d9f7 | #3345 | screen-space shadows one ray per texel | shared | bend_sss_gpu.hlsli | No ORG branch in the file. | - |
| f914fad75 | #3347 | share the hidden clouds check | shared | Sky.hlsl | Refactor of #3333. | - |
| 6ab1e4d5b | #3346 | align dispatch bounds with rays | shared | bend_sss_cpu.h | `BuildDispatchList` is shared by the D3D11 and graph paths. | - |
| 75f03f87c | #3351 | optional back-half local shadow | shared | LightLimitFix.hlsli (UU) | Default-1.0 parameter; no caller passes it yet. Merge only. | - |
| de4b72e4f | #3352 | water specular pow NaN guard | shared | Water.hlsl | Shared lines. | - |
| a7d4ae895 | #3332 | measure JSON on its open stream | shared | Utils/FileSystem.cpp | - | - |
| 6c4982fc7 | #3337 | scene-light only LIGHTING effects | shared (check) | Effect.hlsl | Reverts most of #3278's non-LIGHTING scene lighting. Auto-merged over ORG's 41 bindless lines; DXC build of DCLF's Effect family and `EFFECT_ORG`. Particle looks may move refs. | check |
| 6b254115f | #3335 | split the cloud reflection trace | mirror (urgent 1) | ORGVolumetricClouds.cpp, ORGVolumetricCloudsPasses.cpp, CloudReflection.hlsli, CloudTableList.hlsli | New `renderCubemapUpper` program, low-layer buffer, ORG UAV entry. Detail below. | M |
| ce5b29992 | #3331 | hide stale cloud occlusion after a gap | mirror + conflict-risk | CloudShadows.cpp/h (UU), CloudCaptureWindow.h, ORGCloudShadows.cpp, DCLF CloudShadowsIntegration.cpp | `captureWindow.Record` must also run for graph faces; readers get null while not current; copy only on change. Detail below. | S-M |
| 470ae336d | #3349 | rain refraction off by default | shared | RainRefraction.h | Default; rain refs may move. | - |
| 8b83f0805 | #3350 | aurora skips Sovngarde and realms | mirror + conflict-risk | ProceduralAurora.cpp/h (UU) | `inOtherRealm` is set game side and read render side through an atomic. Put it in ORG's `ProceduralAurora::Block`; wrap the player worldspace read in `CS_ENGINE_READ`. | S |
| b0056cac1 | #3354 | grass canopy occlusion on flat meshes | mirror | DCLF Features/Grass/GrassMirror.cpp | ORG's copy of the canopy rule at ~53 must call `GrassLighting::GetCanopyHeight`, and ~418 must use `std::abs(row.canopyHeight[0])`. Shaders shared. | S |
| a3a953663 | #3355 | Disable Preset removes Baseline part | shared | Presets, Menu | - | - |
| 2365ab12b | #3314 | overlapping rain impacts | shared | WetnessEffects.hlsli | - | - |
| 6ab1abd3a | #3309 | survive window minimize | mirror | ORGScreenSpaceGI.cpp, ORG/ORGCODBloom.cpp | Graph SSGI makes `kMips = 5` mips and bloom `kMips` mips from the display size; clamp with `Util::MipChainLength` and stop the mip loops there. Only matters if graph modes ever plan targets under 32 px (check minimize in guest and native first; if not, close as none). | S |
| cbc113a45 | #3329 | world-space sky bodies and moonlight | mirror + conflict-risk (urgent 4) | SkySync.h/.cpp `Block`/`Capture`, PhysicalSky.cpp `Reset` (~873) | Capture world-space computed directions, the world-space blend, and `active`. Shader part (`GetDirLightBodyDir`) shared. | S-M |
| 5a75356e0 | #3330 | clamp on resolve, ease region changes | shared | SceneSettingsResolve.cpp etc. | ORG already captures `regionId`. | - |
| 3e69a24ea | #3356 | non-ASCII preset paths | shared | SceneManager, UnifiedPresetCatalog | - | - |
| a9355dfe4 | #3357 | stretch march steps in empty space | shared | Volumetrics.cs.hlsl | Auto-merged; `stormRay` exists in ORG's file. | - |
| 5f60eb1bf | #3359 | cloud shadow volume at half rate | mirror | ORGVolumetricClouds.cpp (Stage), ORGVolumetricCloudsInternal.h | Gate the shadow-volume march entries every other frame unless the key changed. Detail below. | S-M |
| 0a5d91c78 | #3360 | grass culls with the PerFrame eye | conflict-risk (check) | GrassOptimizations.cpp/h, GrassBucketCulling.cpp (UU), Utils/WorldCamera.* | D3D11 path. `GetWorldCameraData` reads `graphicsState` live, so it stays out of graph code. Check that DCLF's grass cull uses one camera (the snapshot frame camera) for both its CPU frustum and GPU view-projection. | check |
| 14f1c5fe3 | #3369 | grass canopy gamma, SSS mip bias | shared | RunGrass.hlsl (UU) | `SampleBias(..., SharedData::MipBias)` on DCLF's function-returned textures; DXC check. | - |

## Decision question

**D1. Should graph modes render the reflection cubemap outdoors when no water does (#3166)?**
Upstream now keeps a CS-owned dynamic `TESWaterReflections` and calls its `UpdateActor()` after `Main::RenderWaterEffects` on any
sky-lit exterior frame where no cube face rendered, because Dynamic Cubemaps and IBL read that cube every frame outdoors. In ORG:
- Native never calls `Main::RenderWaterEffects`. Its game half (`Native/WaterEffects.cpp`) runs `TESWaterSystem::Update` in the capture
  and records the faces. Upstream's hook never fires, so native keeps a stale cube outdoors away from dynamic water.
- Guest fires the hook, but `UpdateActor` reaches `TESWaterReflections::Update` directly, around DCLF's call-site hook (`ReflectionFaces.cpp`
  `Update`, which decides which LOD and tree roots DCLF draws). The faces then go through DCLF's `FaceRender` with roots the engine
  also adds: duplicate or missing LOD in the cube.
- The "did a face render this frame" test is a third `write_vfunc<0x35>` on `BSCubeMapCamera` (Deferred and DCLF already hook it).
  In native no face renders on the engine side, so it would read "never".

Options:
- A. Port to both graph modes. Native: in the WaterEffects capture, after `TESWaterSystem::Update` and under its lock, update the CS
  reflection when the update recorded no face, so its faces are recorded like the water's. Guest: run the CS update through the same
  root-skip logic as DCLF's `Update` hook (a shared helper), and take "a face rendered" from DCLF's face count, not a new vfunc hook.
  L (about 250 lines over three files).
- B. Guest only now (the root-skip helper, S-M); native later with a recorded port gap.
- C. Neither: D3D11 only, recorded as a graph port gap. Graph modes keep today's cube (correct near dynamic water, stale elsewhere).

Recommendation: A, native first. Native is the main mode and Dynamic Cubemaps/IBL outdoors are visible everywhere; the native side
is the cleaner half (the capture already owns the update and its lock). Until it lands, `Main_RenderWaterEffects` must not run the
new update in guest without the root-skip helper (sync lead: keep upstream's call behind `!DCLF graph mode`, the conservative choice).

## Detail

### #3335 cloud reflection split, chunk C1 (blocker)
- Shader: in `CloudReflection.hlsli` declare the buffer as an ORG header UAV, as `Volumetrics.cs.hlsl` does its textures
  (`ORG_HEADER_UAV(RWStructuredBuffer<CloudReflectionLayer>, RWCloudReflectionLower, 4)`), and add the slot to `CloudTableList.hlsli`
  so `CloudTable` has a `Slot::RWCloudReflectionLower`.
- Program list (`ORGVolumetricClouds.cpp`, the desc table ~95-140): add `{ L"renderCubemapUpper", { L"CLOUD_REFLECTION" } }` and a
  `CloudProgram::CubeUpper`. Upstream runs one upper dispatch after whichever trace variant ran (plain, volcanic or voxel).
- Passes (`ORGVolumetricCloudsPasses.cpp` `DeclareCubemap`): a transient structured buffer of
  `(kVolCubeSize/4)^2 * 6` elements of 60 bytes (`PhysicalSky::CloudReflectionLayer`, static_assert 60). The three trace dispatches bind
  it as `RWCloudReflectionLower`; a new `"cube.upper"` dispatch (groups `kVolCubeSize/4, kVolCubeSize/4, 6`) binds it plus the
  trace targets `cubeTraceTr/Lum/Aux`, `lightningCubeTrace` and `cubeStormMotion` as the old trace did. Its gate entry opens with the
  cube trace's entry in `Stage`.
- `PhysicalSky::ShadersOK` now needs `csVolCubemapUpper` and `cloudReflectionLower`; ORG's graph shaders-ok check must not require
  the D3D11 buffer when the graph runs (same pattern as the batch-18 history volume).

### #3359 half-rate shadow march, chunk C1
- Shadow-volume entries `kShadowVoxel/Columns/Weather/Volcanic/Volume` open in `ORGVolumetricClouds.cpp` `Stage`. `texShadowVolumeRaw`
  is an imported D3D11 texture (`ImportTargets`), so it persists across frames and can be reused.
- Keep a `ShadowVolumeKey` in the impl (cell from the snapshot frame camera's posAdjust and `shadowRangeGu / kShadowVolW`, march axis,
  `shadowVolumeBottom/Top`, range, and the chosen variant entry in place of the shader pointer). Open the march entry only when
  `!volMainHistoryValid || key changed || !marchedLastRun`; the resample and mean entries open every run as now.
- Runs, not render frames: a repeated snapshot that re-runs the graph should count as a run (the gate already works per run).

### #3317 LUT cache, chunk C2
- `ORGPhysicalSky::Impl::Commit` opens entries 0..3 whenever `luts` is set. Keep a `PhysicalSkyLut::AtmosphereLutCache` in the impl:
  open 0 (transmittance) and 1 (multiscatter) only when `Update(MakeAtmosphereLutKey(cbData))` says so; 2, 3 and the disk phase LUT
  as now.
- Invalidate on every new registration of the LUT client (program reload, revision that remakes the LUT textures) and when the
  published LUT textures are new versions, since a new version is born zero.

### #3329 world-space sky bodies, chunk C2 (if the merge leaves it)
- `SkySync::Block`: add `computed` (three world-space directions, `GetComputedDirection` without fallbacks), make `blend` the
  world-space `GetDirectionalLightBlend(sky)`, and add `active`. `SkySync::Capture` fills them on the game thread.
- `PhysicalSky::Reset` (~866-880): `allGood` adds `skyBlock.active`; sun/Masser/Secunda directions come from `skyBlock.computed`; the
  new-moon floor and "hidden moon lights nothing" use `computed[i].SqrLength()`.

### #3321 flat world map, chunks C2 (sky) and C6 (SSGI)
- Sky: ORG `PhysicalSky::Reset` (~840) `inMainLoadingMenu` becomes `!frame || menus.main || menus.loading ||
  (menus.map && globals::state->flatWorldMapLoaded)`. `flatWorldMapLoaded` is set once at load, so reading it is safe.
- SSGI: the graph has only revision-level enables (`Config::For` reads `settings.Enabled`). Add a per-run skip: when the snapshot's
  map menu is open with `flatWorldMapLoaded`, close the SSGI gate, publish the cleared outputs (AO zero, IL zero, specular zero) and
  raise `historyResets` once on entry, as the D3D11 path's `queuedResetHistory = true` does.

### #3331 (+ #3166 CloudShadows half) capture window, chunk C4
- `CloudShadows::NoteGraphCloudLayer` (the graph's stand-in for `SkyShaderHacks`'s bookkeeping) must also call
  `captureWindow.Record(globals::state->frameCount)` and set `occlusionChanged`; check what the merge put there first.
- `ORGCloudShadows::QueueOcclusionCopy`: open the copy gate only when `std::exchange(occlusionChanged, false)` and the window is
  current, as D3D11's `EarlyPrepass` and `ReflectionsPrepass` now do.
- DCLF `CloudShadowsIntegration.cpp` `Bound()`: add `cloudShadows.captureWindow.IsCurrent(frameCount)`, so t25 is null while the
  occlusion is older than one cube or the first cube after a gap is still being redrawn. The integration registers t25 with
  `capturedWhenNull`, so a null view is already handled.
- Frame counter: the window counts render frames. Native records faces from the game half, so `Record` and `IsCurrent` must use the
  same clock (the render frame that drew the face). Note it if they differ.

### #3305 HorizonFix on the graph, chunk C3
- `ORGViewAtmosphere::Impl::CompositeDesc`: add `HORIZON_FIX` when `globals::features::horizonFix.loaded`, as `CompositeEnabled` now
  does on D3D11. `HorizonFix.hlsli` adds no resources; `SharedData::horizonFixSettings` comes through the shared constants.
- Water family: replace the interim gate with the real bindings. Define `VIEW_ATMOSPHERE_ORG_HANDLES` and list the three
  `ViewAtmosphere*` entries plus `TexMediumCloudDepth` (and Physical Sky's handles `ViewMedium.hlsli` pulls in) in the water family's
  push block (`DrawcallLimitFix/Features/Water/WaterDraws.cpp`, block size 112 asserted there), bound from `ORGViewAtmosphere`'s
  published ids. `ViewMedium.hlsli` needs a `CS_ORG_BINDLESS` branch for `TexMediumCloudDepth` (today only `MEDIUM_COMPOSITE` and
  `DCLF_BINDLESS` have one). Check `LinearSampler` exists in the water family's build.
- Lab check needs the HorizonFix plugin installed; without it this code is not compiled.

### #3320 shared data in menus (sync lead)
- Conservative resolution as in the table. Open question for the main session, not the user: native's UI replay draws menu 3D
  (inventory models) from latched constants; if a menu-scene draw in native shows stale shared data, the native fix is in the UI
  snapshot, not this hook.

## Checks (whoever validates the merge)
- Full shader build: FXC startup, DXC (`cs.shader_dxc=.*`, guest) and DCLF precompile. Targets: IBL overloads (#3340), Effect.hlsl
  auto-merge (#3337), RunGrass `SampleBias` on DCLF texture functions (#3369), Volumetrics/CloudReflection after C1, Water.hlsl
  with and without the interim gate.
- `git grep "D3D_SHADER_MACRO, 64" -- src` empty (#3316).
- DCLF sky family sets `InWorld` and `InReflection` in `ExtraShaderDescriptor` for world and reflection-face sky draws (#3333,
  #3347); a cloudy exterior's Cloud Shadows must still show (reflection faces keep their clouds).
- cs-test refs: default pack changes (#3295, #3298), rain refraction off (#3349), particle lighting (#3337), moonlight floor
  (#3329). Per D5, regenerate once after the merge and the chunks.
- cs-test schema: ProceduralAurora gains `DisabledWorldspaces` (a list setting); run `check-schema` against the new switch dump.
- Native and guest: moonlit night with one moon below the horizon (#3329: a hidden moon lights nothing).

## Chunk plan (one implementing agent each, no file overlap)

Order: C1 first (blocker). C3's interim gate is the sync lead's; C3 proper can run any time. D1 gates C7.

| Chunk | Items | Files (exclusive to the chunk) | Size | Depends on |
| --- | --- | --- | --- | --- |
| C1 Physical Sky clouds (blocker) | #3335 upper pass, #3359 half-rate shadow march | `src/Features/PhysicalSky/ORGVolumetricClouds.cpp`, `ORGVolumetricCloudsPasses.cpp`, `ORGVolumetricCloudsInternal.h`, `features/Physical Sky/Shaders/PhysicalSky/{CloudReflection.hlsli, CloudTableList.hlsli, Volumetrics.cs.hlsl}` | M-L | merge |
| C2 Physical Sky atmosphere, Sky Sync, aurora | #3317 LUT cache, #3329 leftovers, #3321 sky half, #3350 aurora block | `src/Features/PhysicalSky/ORGPhysicalSky.cpp`, `src/Features/PhysicalSky.cpp/.h`, `src/Features/SkySync.cpp/.h`, `src/Features/ProceduralAurora.cpp/.h` | M | merge (uses no C1 file; `ShadersOK` in PhysicalSky.cpp is C2's, C1 tells C2 what it needs) |
| C3 HorizonFix on the graph | #3305 composite define, water family view-medium handles (replaces the interim gate) | `src/Features/ViewAtmosphere/ORGViewAtmosphere.cpp`, `package/Shaders/Water.hlsl`, `package/Shaders/Common/ViewMedium.hlsli`, `src/Features/DrawcallLimitFix/Features/Water/WaterDraws.cpp` (+ `Draw/WaterDraw.cpp` if the bindings live there) | M | merge |
| C4 Cloud Shadows capture window | #3331, #3166 CloudShadows half | `src/Features/CloudShadows.cpp/.h`, `src/Features/CloudShadows/ORGCloudShadows.cpp/.h`, `src/Features/DrawcallLimitFix/Integrations/CloudShadows/CloudShadowsIntegration.cpp` | S-M | merge |
| C5 DCLF small mirrors | #3326 cast-shadow flag, #3354 canopy height, #3360 grass cull camera check | `src/Features/DrawcallLimitFix/Core/Handoff/ShadowViews.cpp/.h`, `src/Features/DrawcallLimitFix/Features/Grass/GrassMirror.cpp` (+ DCLF grass cull file if #3360's check finds a split) | S | merge |
| C6 SSGI and bloom | #3321 SSGI flat-map skip, #3309 mip clamp | `src/Features/ScreenSpaceGI/ORGScreenSpaceGI.cpp/.h`, `src/Features/PostProcessing/ORG/ORGCODBloom.cpp` | S-M | merge |
| C7 Exterior reflection cube (only if D1 = A or B) | #3166 | `src/EngineFixes/WaterReflectionCubemapFix.cpp/.h`, `src/RenderGraph/Engine/Native/WaterEffects.cpp/.h`, `src/Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.cpp/.h` | L (A) / S-M (B) | D1, merge |

Notes on the split:
- C1 and C2 share no file. C1 must not edit `PhysicalSky.cpp/.h`; if the upper pass needs a `ShadersOK` change for graph mode, C2
  makes it.
- `State.cpp`, `Hooks.cpp`, `ShaderCache.cpp`, `Upscaling.cpp`, `Flowmap.cpp`, `GrassOptimizations*` and `Skin/Runtime/Renderer.cpp`
  are merge resolution only; no chunk edits them.

## Batch-18 items, checked against `org_integration` 5a520db25

"Ports and mirrors noted" (end of sync18.md):

| Item | State | Evidence |
| --- | --- | --- |
| SSGI resolved AO + sky mask (#3253, #3265) | done | gi-va, decision 302 |
| VL generate/composite fog and sky occlusion (#3282) | done | fog-vl, decision 302 |
| Cloud shadow volume history t38 (#3279) | done | 72cd261ec |
| View Atmosphere reflection history (#3275) | done | fa24486a9 |
| SSS dispatch rect from skin bounds (#3276) | **not done, deferred** | Q1 = A; recorded in `dclf-open-defects.md` "Graph-mode port gaps". Carried as a perf item, no chunk. |
| HDR: float TAA history on the graph (#3257) | done | bad9f65c6 |
| PSky water sampler hooks, native check (#3243) | done, no change needed | misc18 item 5 |
| DCLF reads EHF graph volumes | done | fog-vl (read by published id); the black far field was clouds, ea5412c7c |
| Moon photometry native check (#3250) | done | psky18 (async job, w2/w3 runs) |

Triage open items (sync18-triage.md): C1-C9 all landed (decision 302; 56c2f62b7 FX adaptation, d3f37123f PP fusion, 72cd261ec/f58f92186
clouds and storms); Q2 measured and kept (misc18 item 6); D5 refs regenerated (5bb5d3f3d, d26d59d75); #3233 and #3251 done by the
merge (misc18); #3289 done (misc18); batch-17 #3200, #3181, #3199 done.

Lead open items, carried into this batch:
- Storms (#3214) never checked in game (no reachable storm in the lab modlist). Check, no chunk.
- Physical Sky's ambient transport volumes stay eagerly allocated on the graph (about 30 MB; upstream is lazy). Known gap.
- Effects11 presets cannot run in native (FX11 needs `CreateClassLinkage`). Known gap.
- Reflection medium history at sunrise/sunset against d3d11 (gi-va). Check, no chunk.

Done since and dropped: native sun glare (48ed22816, decision 379), scene resolver's game hour (f4a740128), guest/native near-black
Effects11 image (decision 307), the junk root file, the black far field (ea5412c7c), Tree Wind on the background arena (23a436e5c).
