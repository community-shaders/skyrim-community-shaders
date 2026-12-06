# Upstream sync batch 19

Upstream `dev` #3293-#3369 (50 commits) into the Vulkan base, then the base into `org_integration`, then the ORG ports and
mirrors (chunks C1-C7). Rule from earlier batches: code the base removed resolves to the base. Triage: `sync19-triage.md`.

## Merge commits

- Base: `81c1f24b8` Merge upstream dev (sync batch 19: through #3369) into the vulkan base, on `sync/vulkan-base`.
- Integration: `651ad3d79` Merge sync/vulkan-base (sync batch 19) into org_integration, on `sync/batch19` (from `org_integration`
  5a520db25). Submodule pins unchanged.

## Base merge (10 conflicts)

- Nine locale files: three-way key merge, then `extract-i18n.py --write` and `sort-i18n.py --write --prune-extra`. Clashing keys took
  upstream's translation.
- `Upscaling.cpp`: the base (no D3D12 swap chain or frame limiter), with #3320's removal of `UpdateSharedData` from `PostDisplay`.

## Integration merge (23 files)

"Ours" is ORG, "theirs" upstream.

- Physical Sky
  - `Common.hlsli`: upstream's `GetDirLightBodyDir()` relight (#3329).
  - `PhysicalSky.cpp`: UI stays in `PhysicalSkyUI.cpp`. #3317 LUT cache invalidation added. `ShadersOK` lists `csVolCubemapUpper`
    (D3D11 programs) and `cloudReflectionLower`. `Reset` reads Sky Sync's snapshot block: `usable` includes `skyBlock.active`,
    directions are world space (#3329), the new-moon floor uses `NewMoonIntensity.Adopted()`, and the flat-map test reads the adopted
    menus (#3321).
  - `VolumetricClouds.cpp`: `cloudReflectionLower` is created in every mode. Upstream's `RenderVolumetricClouds` changes went into
    ORG's `VolumetricCloudsRender.cpp`: #3335's lower-layer buffer and upper dispatch, #3359's half-rate shadow march keyed on the
    frame camera.
- Sky Sync: `Util::WorldspaceListEditor` posts the list to the game thread. `Block` gains `active`, and `rawDirections` hold world
  space directions.
- Cloud Shadows (#3166, #3331): ORG's graph occlusion copy plus upstream's `occlusionChanged`, capture window and `BindOcclusion`.
  The EarlyPrepass copy runs only off the graph. `NoteGraphCloudLayer` records the capture window.
- Procedural Aurora (#3350): ORG's once-a-frame pack, with the realm check.
- CODBloom (#3309): ORG's `Constants`/`UsedMips` helpers with the mip clamp.
- `WaterReflectionCubemapFix.h` (#3166): ORG's `installed` flag with upstream's exterior reflection members.
- Light Limit Fix (#3351): ORG's `GetLocalShadowLookup` with the back-half shadow for unsampled hemisphere lights.
- `RunGrass.hlsl` (#3369): ORG's `GRASS_CULLED_INSTANCES` with upstream's `grassBrightness`.
- Grass Optimizations (#3360): upstream's eye position, through `Snapshot::FrameCamera::Main()` and ORG's engine-read wrappers.
- Skin (#3315): ORG's material resolve with upstream's skip of unchanged per-geometry uploads.
- Unified Water flowmap (#3310): ORG's CPU compose. Upstream's renderer-locked GPU submit has nothing to apply to.
- ShaderCache: #3307 does not apply (ORG has no management thread). #3316's define limits taken, and ORG's own 64-entry define
  arrays widened to `kMaxShaderDefines`.
- `State.cpp` (#3321): ORG's. Menu flags are adopted at frame begin, before `Reset`.
- `Utils/D3D.h`: both includes.
- `Hooks.cpp` (auto-merged): `UpdateSharedData(false)`, ORG's one-argument form.

## User decisions

- D1 (#3166, the reflection cube outdoors): ported to both graph modes, native first (chunk C7).
- #3320 (shared data upload): upstream's removal from `PostDisplay`, plus the upload at native's UI point, which skips the menu
  interface hook.

## Design-choice hunks

1. Cloud Shadows on the graph copies occlusion only at the ReflectionsPrepass anchor, not also at EarlyPrepass. The main pass reads
   occlusion one frame older than D3D11. A second copy is needed only if faces are drawn on a path that skips ReflectionsPrepass.
2. Physical Sky `usable` includes Sky Sync's `active`, so Atmosphere and Fog do not expect a sky that will not render. Upstream
   checks only its own resources.
3. CODBloom's first upsample takes the built mip count as an argument, so the graph follows the chain it built.
4. Grass distance in DCLF uses the latch's cull eye, the same eye as the frustum test.
5. The graph shadow-march half-rate decision is made at commit, counting graph runs, and a neutral clear forces a march.
6. Cloud Shadows' capture window counts render frames that adopt a new snapshot, so repeated renders under presentation
   interpolation are not gaps.

## Follow-up commits

- `a524308a2` fix(water): gate HorizonFix medium off the graph (replaced by C3)
- `979a963a9` fix(native): shared data upload at the UI point
- C1 `354db20f4` graph cloud reflection upper pass (#3335), `c0e788077` half-rate graph shadow march (#3359)
- C2 `54af5cbae` graph atmosphere LUT cache (#3317), `fd8f919de` aurora realm check through the snapshot (#3350), `3f8904057`
  engine-read mark in the worldspace editor, `61f18eb3b` new-moon floor in the moon hint (#3329)
- C3 `851a912d4` HorizonFix in the graph composite, `7fafcbfc8` + `b568b5603` HorizonFix far water on the graph (#3305). The water
  family's cloud depth handle lives in the latch's `Medium.w`, and the medium resolves before the Physical Sky check.
- C4 `50b3b083f` graph occlusion gated on the capture window (#3331, #3166)
- C5 `235f192ef` cast shadows flag in DCLF shadow views (#3326), `1f527c17a` canopy height on flat grass (#3354), `a32b71d87` grass
  distance from the latch eye (#3360), `e8c1966e6` world camera engine reads
- C6 `707f31990` graph bloom mips clamped to size (#3309), `49097977e` graph SSGI flat-map skip and small mips (#3321, #3309)
- C7 `201051b07` native exterior reflection cube, `468d63191` guest exterior reflection cube (#3166)
- `06ff28cf6` cloud cube upper pass barriers (the native D3D12 defect below), `0d46280bb` cloud cube Physical Sky shots

## Checks

- Build: `Dev-Fast` preset in `build\Opt` (/O2, no Aftermath or Tracy) after the merge and after each chunk merge: clean, no
  warnings.
- `extract-i18n.py --check`, `sort-i18n.py --check`, `check-hardcoded-ui-strings.py --check`: pass.
- cs-test `check-schema` against this build's switch dump: 0 differences.
- `git grep "D3D_SHADER_MACRO, 64" -- src`: empty.

## Runs

Stage `sync19` (Opt build, base AIO `CS AB nfg`, DXVK unchanged since Dec 1). `CS_TEST_BACKGROUND=1`.

| Run | Outcome |
| --- | --- |
| guest+quick warm, before C1 | fatal: graph `renderCubemap` could not be built (the #3335 break C1 fixes) |
| guest+quick warm | reached the world; a stray autosave from that day loaded an interior instead (moved to saves-aside) |
| guest+quick | passed |
| native-vulkan+quick warm, quick | passed, passed |
| native-d3d12+quick warm, quick | passed, passed |
| clouds-water: guest, native-vulkan, d3d11, native-d3d12 | passed; native D3D12 showed the defect below in the shots |
| cloud-shadows: guest, native-vulkan, native-d3d12 | passed |
| window-resize: guest, native-vulkan | passed |
| clouds-water after `06ff28cf6`: native-d3d12, native-vulkan, guest, d3d11 | passed; D3D12 matches Vulkan |

## Native D3D12 defect: cloud cube upper pass

After C1, native D3D12 scene colour had a green ambient tint and coloured blobs on the water. Vulkan, guest and d3d11 were
fine. Readbacks of face 0 of the cloud trace cube (`CS_ORG_SHOT_PHYSSKY`, half floats logged as hex) traced it:

1. The lower trace, written straight to the texture, was clean. So was the lower layer buffer as the upper pass read it.
2. The upper composite carried red values in the hundreds. Neither the middle-cloud march nor the cirrus sheet ever ran in
   that scene, and each lane's upper segment was exactly zero before and after the trim.
3. Inside `ReduceCloudReflection`, every lane read its own slot back correctly after the first barrier, but lanes saw
   non-zero values in other slots, 22 of them in the other wave. Every lane had stored zero.

`renderCubemapUpper` synced its group under `if (hasUpper)`, a branch on groupshared data. On native D3D12 (NVIDIA) that
barrier did not hold the group, so the reduction read groupshared data left by earlier groups. The fix runs every barrier
unconditionally and skips only the march. After it, the D3D12 trace texels match Vulkan's range, and the scene shots match.
The same shader on D3D11 (FXC) and on Vulkan was not affected.

## Not checked in game

HorizonFix sea horizon, Sovngarde aurora, minimize and restore, the exterior cube away from water, cloud shadows under
presentation interpolation.

## Deferred

- DCLF dead code: `ShadowReject::VolumetricOnly` can no longer be returned (#3326). Its plumbing is in Walk.cpp, SunCandidates.cpp,
  Eligibility.h, Records.h, Tables.h, ViewBatchesInternal.h, Direct.h, Cull.cpp, ShadowBuild.h, ShadowEpochs.cpp, GpuLayouts.h
  and BuildDrawsCS.hlsl. `FrameGlobals::shadowGlobal` is read only by a diagnostic row.
- `DrawRow.eye` in DCLF grass is no longer read by any shader.
- The DXC path does not cap user Shader Defines at 32 as D3DCompile now does (#3316).
- Graph mode with DCLF off for a reason other than `CS_DCLF=0` has no face signal, so its outdoor cube stays stale.
- SSS face rect on the graph (batch 18), a performance item.
- Batch-18 open items: storms (#3214) not checked in game, Physical Sky ambient volumes allocated up front on the graph (about
  30 MB), Effects11 presets in native, reflection history against d3d11 at sunrise and sunset.
