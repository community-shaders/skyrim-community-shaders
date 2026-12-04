# cleanup3: texture shapes, port helpers, shared shader code

Lead cleanup3, 2026-12-04, base 646167740 (decision 422), branch `chore/cleanup-3`. Sources: the cleanrg and cleanfeat surveys
(`_notes/survey-cleanrg.md`, `survey-cleanfeat.md`, not in git) and what cleanup-rg, cleanup-feat, failloud and diagcut deferred.

## 1. One texture description and one exported-texture path

- `RenderGraph/TextureShape.h`: `TextureShape` is the one description of a texture as D3D11 describes it (dimension, size, slices or
  depth, mips with 0 for the whole chain, samples, format, usage, bind, CPU access, misc, array views). `DescribeTexture` (the
  graph's `org::TextureDescription`, per slice and mip or per mip), `ImageDescOf` (the BasicRHI image) and `WrapOf` (the D3D11
  wrap) build from it.
- GraphResources' `Shape` and the public `ExportDesc` are gone; `ShapeAt` gives a `TextureShape`. The engine textures' `CreateInfo`
  and native's `TextureRequest` derive from `TextureShape` and keep only their extras (contents, SRV description, name).
- `MakeExport` in GraphResources is the one path an exported version takes, a twin's first and every later one: native-owned (an ORG
  texture under a native handle) or a BasicRHI image that DXVK or native wraps. `ExportTexture`, `MakeExportedTexture`,
  `CreateExportedTexture`, `CreateNativeOwnedTexture` and `PrepareNativeOwned` are gone; `Texture2D`/`Texture3D::Create` share
  `MakeTexture`. The only order difference left inside it: a first version wraps before it makes its graph texture (the wrap names
  the resting layout), a later version makes the graph texture first (the layout is known).
- Behaviour change: a guest twin's first wrap now carries its graph texture (`AttachGraphResource`), as later versions did.
- A first version lost `Options::array` in the first commit (graph build refused the Texture2DArray view, guest and native quick
  failed at held-frame); fixed in the next commit.

## 2. Port helpers

- `Deferred::LatchDirectionalShadow`: the sun shadow light and its map (null without a light) for passes that latch them; Physical
  Sky's AP shadow, the clouds, View Atmosphere's volume (two reads) and the height fog use it. The clouds' key names the map only with
  a light, which `GetDirectionalShadowMap` already required (it is null unless this frame's light data was written).
- `AnchorPasses::Dispatch` replaces six single gated-dispatch pass classes: Volumetric Shadows' downsample and blur, Subsurface
  Scattering's extraction and blur, IBL's projection, Skylighting's probe update. Not converted, because they do not fit a Dispatch:
  LLF's cluster build and cull (buffer slots, own constant layout), Screen-Space Shadows' raymarch (up to eight dispatches in one pass
  with no barriers between them), Dynamic Cubemaps' gated pass (a dispatch list), the fog's dispatch pass.
- Height fog and Volumetric Lighting add custom passes through `Builder::Add(name, kind, make)` instead of local `PassDesc` lambdas.

## 3. Shared shader code

- `Common/DirectionalShadowLightData.hlsli`: the struct, once (ShadowSampling, View Atmosphere's and the fog's light scattering,
  Skylighting's probe update, Physical Sky's AP shadow had copies).
- `Random::Rand4DPCG32` in `Common/Random.hlsli` (two copies removed).
- `Common/OrgSceneDraw.hlsli` (frame rows and palettes types) and `Common/OrgSceneDrawBindings.hlsli` (`ORG_SHARED_FRAMEBUFFER_AT`,
  `OrgBoneRow`; Water defines `ORG_SCENE_DRAW_NO_BONES`) replace the four copies in Lighting, Utility, Water and Effect.
- Not shared: the fog's Henyey-Greenstein and Physical Sky's Cornette-Shanks are different phase functions.
- Proof: `tools/verify-shader-refactor.ps1` (FXC DXBC, base HEAD) identical for both fog/atmosphere light scattering shaders,
  UpdateProbesCS, Volumetrics, Lighting, Effect, Utility, RunGrass, DistantTree, ISVolumetricLightingGenerateCS and
  RaymarchVolumetricRaysPS; ShadowAccum differs only in the reflection's struct name (`AtmosphereShadow::` dropped). The ORG builds
  of Lighting, Utility (scene and shadow mask), Water (scene and SIMPLE) and Effect compiled with DXC to SPIR-V and DXIL, base
  against work: 30 cases identical. The verify script now gives the base tree the configure-made `package/Shaders/ORGModuleServices`
  copy, without which every ORG-aware shader failed on the base side.
- `tools/check-dual-target-shaders.py` passes locally (its four default shaders) and runs in the shader-validation CI job with DXC
  v1.9.2609 from Microsoft's release (not run in CI yet). Coverage: 4 of 148 push-block shaders; run over all of them with default
  defines most fail on missing permutation defines, so a per-shader define manifest is the next step.

## 4. Small items

- `Snapshot::FrameCamera::WorldToScreen` (NiCamera::WorldPtToScreenPt3 over a camera view's worldToCam); lens flares use it. DCLF's
  `SunCamera::WorldToScreen` (an NiCamera) is left (DCLF internals).
- AnchorPasses' depth copy formats come from `DxgiFormats::DepthFormatsOf` over `kTypelessDepthFormats`.
- `CodeCheck::FollowJumps/ModuleAt/OwnModule/InModule`; ImageSpace's foreign-hook checks and DCLF's HookSites use them (HookSites'
  Resolve now also follows short jumps and up to eight hops; its checked report walker stays).
- EngineZones checks the runtime with `Util::Runtime::Checked`.

## Evidence

Build: build\Opt (lab-build, unity), every commit's file set built. Stage cleanup3 (1b2097e47). All passed, shots looked at:
guest+quick (1204-175024), native-vulkan+quick (175254), native-d3d12+quick (175508): the fight scene as before;
native-vulkan+physical-sky (175634) and guest+physical-sky (180229): sky and clouds on, off and back; native-vulkan+clouds-sky
(175741); native-vulkan+fog (175843); native-vulkan+focus-shadow (175948): shadows normal; native-vulkan+pp-dof (180043);
guest+ibl (180135): IBL modes. Before the array-view fix, guest and native quick stopped at held-frame (runs deleted).

Left: a dual-target manifest with per-shader defines; the four dispatch passes that do not fit Dispatch; DCLF SunCamera's own
WorldToScreen.
