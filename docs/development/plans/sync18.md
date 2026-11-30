# Upstream sync batch 18

Upstream `dev` #3231-#3297 (66 commits) into the Vulkan base, then the base into `org_integration`.
Lead sync18, 2026-11-29. Rule from earlier batches: code the base removed resolves to the base.

## Merge commits

- Base: `c58b10fc3` Merge upstream dev (sync batch 18: through #3297) into the vulkan base, on `sync/vulkan-base`
  (worktree `sync18-base`). Not pushed.
- Integration: `bb3e675e0` Merge sync/vulkan-base (sync batch 18) into org_integration, on `sync/batch18` (worktree `sync18`,
  from `org_integration` 824b2913f). Submodule pins unchanged.

## Base merge (4 conflicts)

- `en.json`, `ru.json`, `zh_CN.json`: both sides' keys, then `extract-i18n.py --write` and `sort-i18n.py --write --prune-extra`.
  The prune dropped the 11 keys no source uses any more (the old perf overlay "Position:", "Toggle with" and similar).
- `PerformanceOverlay.cpp`: upstream's card layout (#3209). The base's removal of `ResetFrameStats` and its renamed
  render/true frame-time graph labels stay.

## Integration merge (42 files)

Translations: a three-way key merge of all four locale files (no key had both sides changed), then regenerated.

Resolutions, by component. "Ours" is ORG, "theirs" upstream.

- Physical Sky
  - `CloudLighting.hlsli`: upstream's secondary-storm calibration blend, through ORG's `CLOUD_STORM_MS_CALIBRATION` loads.
  - `CloudStorm.hlsli`: upstream's per-storm density, albedo, phase and emission, with ORG's `CLOUD_STORM_PARCEL` load.
  - `Storm.cpp/.h`: upstream's scene-driven `Update` (selection, activation, transitions, `std::optional<NdfKey>`) with ORG's
    `NdfTextureManager`, `Replacement` (reset where upstream cleared its node/texture lists, published at the end) and
    `CurrentReplacement()` in place of `Replaces`. `ScreenRect` returns `Util::ScreenRect` and reads the frame camera.
  - `VoxelCloud.cpp/.h`: upstream's `Util::ScreenRect` body; ORG's accessors kept.
  - `VolumetricClouds.cpp`: ORG's graph twins for the shadow volumes. The new history volume (#3279 temporal shadow filter)
    exists only on D3D11 (no twin); the shaders-ok check needs it only off the graph.
  - `PhysicalSky.cpp`: tooltips and the volumetric clouds warning popup over ORG's `Util::Checkbox`; ORG's
    `d3d11Programs` check plus the history volume; upstream's moon disc radiance before ORG's snapshot billboard tangents;
    upstream's water sampler split (`ModifyWater` in SetupTechnique, `HoldWaterSampler` per draw) with ORG's
    `CS_ENGINE_READ` wrapper. The moon photometry read the live sky on the render thread; the capture now records each moon's
    bound and full-moon texture paths in the snapshot block, and Reset measures from those.
- SSGI (#3244, #3253, #3265)
  - Shaders: upstream's math (horizon cosines, folded constants, motion cap, edge test) with `SsgiFrame.` prefixes. Two new
    resources would need graph bindings, so they are D3D11 only for now: the resolved AO output (`outAoResolved`, u5) and the
    sky-excluded radiance (`srcNDCDepth`, t10). On `CS_ORG_BINDLESS` gi.cs resolves AO into its history as before
    (`SSGI_RESOLVED_AO_OUTPUT` off), the upsample writes AO unchanged, and radianceDisocc samples radiance without the sky mask.
  - `ScreenSpaceGI.cpp/.h`: the prefilter skip without GI, under ORG's `CS_GPU_ZONE`; ORG's out-of-line
    `GetOutputTextures` returns `texAoOutput` on D3D11.
- Subsurface Scattering (#3276): upstream's skin bounds and dispatch rectangle on the D3D11 path, under ORG's graph early
  return. `validMaterials` stays (DCLF and the graph port read it), set again in `SetupSkin`; DCLF's indirect skin draws mark the
  frame full screen (no bounds). `BuildBlurConstants` zeroes the origin; the D3D11 dispatch sets it. `skinBounds` clears in Reset
  (render side) instead of `ApplyCharacterLight` (game side in native).
- Effect.hlsl (#3278): upstream's scene-lit particles; ORG's `DCLF_BINDLESS` suppress-emittance branch kept.
- Volumetric Lighting (#3216, #3282): ORG's `EarlyPrepass` applies the engine's VL from the live or adopted settings every frame,
  so upstream's `ApplyIfChanged`/`SetupVL` is dropped. The generate shader's fog and Physical Sky occlusion is D3D11 only
  (`VL_FOG_OCCLUSION`, `VL_PHYSICAL_SKY_OCCLUSION`): the graph's push block lacks those headers' handles.
- Exponential Height Fog: upstream's tooltips over ORG's `Util::` setting widgets.
- Sky Sync: upstream's set-sun zero scale with ORG's `workingColors`.
- View Atmosphere: upstream's reflection history (#3275) on the D3D11 path, starting from ORG's `ReflectionParameters`
  words. The graph reflection port writes zero history, so the shader skips the history read there.
- Grass Collision (#3233, decision 297): ORG's body cache kept. The walk uses `Util::TraverseCollision` (null root, a
  reference on each visited node, the child-storage guard); `StillOf` holds each node it climbs and checks null objects;
  `BodiesOf` returns nothing for a null root.
- Tree Wind (#3234, #3238): ORG's plain-value `ShapeFacts`/`BuildBendData` split kept, with upstream's pairing grid in it.
  Upstream's async `BendWeights` (jobs, results, commit, retry, epochs) builds through `BuildBendData`.
- Unified Water: ORG's CPU flowmap compose kept; upstream's bounds clamp and load watchdog steps added (the save step names
  the file write only, as ORG has no GPU readback).
- CS Editor: `PauseTime` posts to the game thread, then upstream's stale-pause check. Scene location: upstream's
  key/description split with ORG's `CS_ENGINE_READ`.
- Menu: `RunTestConditions` and upstream's new `RunDevelopmentConditions` post to the game thread and use
  `CanRunConsoleCommands`. The overlay shows both DCLF's pipeline card and upstream's feature-shader card.
- ShaderCache (#3196): ORG's DXC/FXC store path; upstream's skip-optimization for FXC Lighting pixel shaders on the
  `FxcRequest` flags.
- HDR Display (#3257): the TAA accumulation targets join the D3D11 upgrade list only. On the graph TAA's history is
  `ImageSpace::TAAHistory0/1`, not those targets (see ports).
- Effects11 `EffectManager.cpp`: upstream's optional adapted-luminance target with ORG's `Tripwire::Unwrap` read.
- `VanillaBinding.cpp`: upstream's DSV-dependent depth pick, wrapped in `CS_ENGINE_READ` and `Unwrap`.
- `TruePBR.h`: upstream dropped `editorIDs` (now `Util::EditorIDCache`); ORG's `GlintsNoiseSRV` kept.
- `Utils/UI.cpp`, `XSEPlugin.cpp`: both sides.

The dropped-line check (every line a side added since the merge base, looked up in the result) lists only lines that were
replaced on purpose above.

## Design-choice hunks

1. SSGI resolved AO and sky-excluded radiance. Chosen: D3D11 takes upstream's behaviour, the graph keeps the old (AO
   resolved into the history, sky included). Other option: bind a resolved AO output and the scene depth in
   `ORGScreenSpaceGI` (a port: the published AO output changes from the history to a new texture at full resolution).
2. VL fog and sky occlusion (generate and composite) and the cloud shadow volume history: D3D11 only for now. Other option:
   list the headers' handles in the ORG push blocks and bind the history volume (follow-up lead C1).
3. VL settings application: ORG's per-frame `EarlyPrepass` comparison instead of upstream's `ApplyIfChanged` on load/reset.
   Both apply loaded settings at once; the per-frame one also follows the adopted revision.
4. Tree Wind builds: upstream's async design on ORG's builder split, with an ORG `JobLane` in place of `BS::thread_pool` and a
   steady clock in place of `State::timer`. Eviction and retry timing are real seconds, not game seconds.
5. SSS dispatch rect: D3D11 only; DCLF-drawn skin falls back to the whole area. The graph dispatches the whole area.
6. Moon photometry: texture paths captured on the game thread, measured on the render side (ORG's no-live-reads rule), instead
   of upstream's render-side sky read.

## Follow-up commits

- `9a7bf69e1` fix(utils): screen rects from the frame camera
- `a95da7785` fix(ssgi): graph path keeps AO resolved in gi.cs
- `b5d81abbb` fix(physical-sky): compile after upstream sync 18 (storm stride 1824 -> 1840, history read gate, moon capture)
- `aeda96dc7` fix(dclf): SSS skin draws take the whole area
- `a49b90908` fix(sss): read the dispatch origin from PerFrameSSS (#3276 read a bare `DispatchOrigin`)
- `677de727c` fix(vl): graph path skips the sky occlusion for now (composite shader; the generate shader was gated in the merge)
- `4bd5df43f` fix(tree-wind): build bend data on an ORG job lane (`BS::thread_pool` and `State::timer` are not in ORG)
- `006f0e16c` fix(physical-sky): screen rects in the graph clouds

## Checks

- Build: `Dev-Fast` preset in `build\Opt` with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF` (/O2), `-j 8`, below
  normal. Clean after the follow-ups, no warnings.
- `extract-i18n.py --check`, `sort-i18n.py --check`, `check-hardcoded-ui-strings.py --check`: pass.
- cs-test schema: `check-schema` against this build's switch dump (list-switches run): 0 differences, so `schema.toml`/`switches.json`
  need no regeneration (no new features in this batch).
- Shader builds: FXC startup compile 7494 requests, 0 failed; DCLF pipeline precompile 1310 keys, 0 failed; full DXC
  (`cs.shader_dxc=.*`, guest) 10765 requests, 0 failed, no "DXC could not build".

## Runs

Stage `sync18` (Opt build, base AIO `CS AB nfg`, DXVK and Streamline DLLs copied in, plus every `features/*/SKSE` folder so the
default preset packs, #3269, are installed and auto-applied as the user accepted). `CS_TEST_BACKGROUND=1`. Stage deleted after.

| Run | Outcome | Shots |
| --- | --- | --- |
| guest+quick warm (cold compile) | timeout at 300 s, then with 1500 s: shot not saved (cold programs) | none |
| native-vulkan+quick warm | shot not saved (cold), second warm passed the save | start |
| native-d3d12+quick warm | passed | start, fine |
| native-vulkan+quick | failed: lightness 145.9 vs ref 124.8 | brighter (defaults); black far field top right |
| guest+quick | failed: lightness 145.3 vs ref 124.2 | brighter (defaults); black far field top right |
| d3d11+quick | passed | brighter look, distance fine |
| native-d3d12+quick | passed (no ref) | matches d3d11, distance fine |
| native-vulkan+first-person-switch | failed: first-shadow lightness and tiles | black, corrupt first-person axe outdoors; black far field |
| native-vulkan+upscalers | passed | dlss/fsr/taa/xess fine; small black far patch in taa |
| guest+quick, full DXC | failed: lightness only | 0 compile failures |
| native-vulkan+first-person-switch, packs removed | passed | match refs |
| guest+quick, packs removed | passed | matches ref |

Reference shots that moved because of the default packs, not the merge (d3d11 on the same build looks the same, and with the
packs removed the same build passes against the old refs): `guest+quick/start`, `native-vulkan+quick/start`,
`native-vulkan+first-person-switch/*` (brightness and the post-processing look). They need new refs once the item below is fixed.

Defect the packs expose (not a merge error; gone with the packs removed): on Vulkan (guest and native Vulkan, not native D3D12)
the far field outdoors and the first-person weapon draw black or with corrupt blocks. The packs turn on Exponential Height Fog's
volumetric fog; DCLF's main opaque epoch then reads `ExponentialHeightFog::IntegratedLightScattering` and
`FarIntegratedLightScattering` as undeclared D3D11 resources "made without data" (log: undeclared access, FrameRecords.cpp:228),
so it samples unwritten memory. D3D12 happens to read zeros. Needs the fog volumes bound from the graph port in DCLF's records.

Other checks: no `NoView` lines in any run (#3278); the engine-draw drop errors in guest runs match pre-merge guest runs (5-7).
Cold first boots churn the Physical Sky cloud-map step sets (input twins not registered until the cold programs finish); a warm
boot makes 15 step sets, as before.

## Ports and mirrors noted (not done here)

- SSGI graph port: resolved AO output and scene depth for the sky mask (#3253, #3265).
- VL generate/composite graph port: fog and Physical Sky occlusion handles (#3282).
- Cloud graph path: shadow volume temporal history (t38).
- View Atmosphere graph reflection: history weight and ping-pong volumes.
- SSS graph port: dispatch rectangle from skin bounds.
- HDR on the graph: whether `ImageSpace::TAAHistory0/1` should be float under HDR (#3257).
- Physical Sky water sampler hooks moved to SetupTechnique/RestoreTechnique (#3243); check the native water port.
- DCLF on the graph: bind Exponential Height Fog's graph volumes (near and far integrated scattering) where its records read them;
  the default packs turn volumetric fog on (see Runs).
- Moon photometry (#3250): the capture now sends texture paths; a native-mode check of the moon disc is still to do.

## Proposed decision line

300 (or next). Sync batch 18 (#3231-#3297) merged: upstream's behaviour on D3D11 and the shared shaders; where upstream added
resources the graph does not bind (SSGI resolved AO and sky mask, VL fog/sky occlusion, cloud shadow history, reflection history),
the graph keeps its previous behaviour behind `CS_ORG_BINDLESS` until the mirrors land. Tree Wind builds on an ORG job lane;
moon photometry reads captured texture paths.
