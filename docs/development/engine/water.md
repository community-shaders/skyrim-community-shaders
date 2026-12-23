# P5.4: the water on the render graph

The BSWaterShader draw family drawn by ORG through Drawcall Limit
Fix, like the sky ([sky.md](sky.md)). Reverse engineered with GhidraMCP on SE 1.5.97 and AE 1.6.1170 (2026-11-10). IDs are Address
Library IDs. The code is `src/Features/DrawcallLimitFix/Features/Water/`.

## RE

### The shader

`BSWaterShader` (SE vtable `0x141865360`). Renamed in Ghidra (SE): `BSWaterShader::SetupTechnique`, `SetupMaterial`, `SetupGeometry`,
`BSWaterShaderProperty::GetRenderPasses`, `GetStencilPass`, `GetStencilPassVertexColor`. The AE renames did not take (the server
answers success and keeps the old names, as the sky lane found).

| Function | SE ID / addr | AE ID / addr |
| --- | --- | --- |
| SetupTechnique (slot 2) | 100601 / `0x1412f6000` | 107362 / `0x1414e0df0` |
| RestoreTechnique (slot 3) | `0x1412f5df0` (no Ghidra function) | |
| SetupMaterial (slot 4) | 100602 / `0x1412f63d0` | 107363 / `0x1414e11c0` |
| SetupGeometry (slot 6) | 100604 / `0x1412f6a70` | 107365 / `0x1414e1890` |
| RestoreGeometry (slot 7) | 100605 / `0x1412f8030` | |
| BSWaterShaderProperty::GetRenderPasses | 100238 / `0x1412d7a70` | 106945 / `0x1414c02e0` |
| GetRenderPasses for the local map (LOD water) | 100239 / `0x1412d7ea0`, 100244 / `0x1412d8240` | 106946 / `0x1414c08e0` |
| The stencil pass (no vertex colours / vertex colours) | 100242 / `0x1412d8060`, 100243 / `0x1412d8150` | |

**Pass ids** (SetupTechnique's switch, the same in AE):

| Pass id | Raw descriptor | Technique |
| --- | --- | --- |
| `0x5C00006B`, `0x5C00006C` | `0x5800`, `0x5801` (+ Vc) | Simple (11) |
| `0x5C00006D`, `0x5C00006F` | `0x5000` | Stencil (10) |
| `0x5C00006E`, `0x5C000070` | `0x5001` (+ Vc) | Stencil (10) |
| `0x5C000071 + d` | `d` | `d >> 11 & 0xF`: 0-7 Specular with that many lights, 8 Underwater, 9 LOD |

GetRenderPasses makes, per water shape: the surface pass (`0x5C000071 + (technique << 11 | flags)`, technique 0, 8 underwater or 9
LOD), the stencil pass (`0x5C00006D/6E`, or `6F/70` with accumulation hint 13 for a vertex-coloured property), and, when lights touch
it and it is not underwater, a lights pass (technique = light count - 1, at most 7, flags Vc, NormalTexCoord, Wading only).

**SetupTechnique** (RSS offsets from SE `0x143027eb0`): BeginTechnique, cull mode (+0x9C) none; a specular light technique (1-7) blend
mode 2 (SRC_ALPHA, ONE: the lights add); passes `0x5C00006B..70` write mode 9 (RT0 blue and RT1 RGB: the mask's normal and motion
vectors); the other passes write mode 1 and **RT0 = kMAIN, or kRAW_WATER (88) when `DAT_143233639`** (the water drawn for ISWaterBlend
to composite), or kLOCAL_MAP_SWAP in render mode 0x12. Then maps VS and PS b0 (PerTechnique: VPOSOffset, PosAdjust, CameraDataWater
with the camera's near and far from `DAT_1431d0e68+0x160/164`, SunDir, SunColor) and binds both at b0.

**SetupGeometry** maps VS and PS b2 (World, PreviousWorld, WorldViewProj, ObjectUV, CellTexCoordOffset; TextureProj, ReflectPlane,
ProjData, and per light pass NumLights, LightPos, LightColor from the pass's scene lights), and sets the **stencil**:

| Pass | Depth mode | Stencil mode, reference |
| --- | --- | --- |
| `0x5C00006F/70` (hint 13) | 1, bias 1 | technique 0: modes 32-38 (EQUAL on the water type's bit, INCR), ref 0xff; lights: 14-20 (EQUAL on the bit), ref 0xff |
| Stencil technique, not wading | 3 (write) | modes 2-9: write the water type's bit (`water+0x8c`, 2..0x80), ref = the bit |
| other techniques, not wading | 1 | mode 30 (NOT_EQUAL on bit 0), ref 1 |
| wading | 1, bias 1 | modes 14-20 with refs 3, 5, 9, 0x11, 0x21, 0x41, 0x81 |

Textures (PSTexture slots, RSS +0x140): t1 refraction (Refractions), t2 displacement (Wading: kWATER_DISPLACEMENT), t3 the cubemap
(Reflections: the property's or `DAT_14302c8f0`), t4-t6 the normal maps, t7 depth (Depth), t8/t9 the flow map and its normals, t10/t11
the SSR targets; Unified Water and the cubemap fix change some of them before the draw (they hook the same slot).

### The draws

The water is drawn at **two batches of the main camera's accumulator**, both through `BSShaderAccumulator::RenderBatches` and
`DrawTriShape` (R1) for the water's TriShapes:

| Batch | Call (SE / AE) | What |
| --- | --- | --- |
| The mask | `FinishAccumulating` 99938 `+0x4A6` / 106583 `+0x492` | `RenderBatches(0x5C00006D .. 0x5C000070)` after `ClearDepthStencil(STENCIL)`, clear colours 0, RT0 = `NORMAL_TAAMASK_SSRMASK` or its swap (the getter alternates by frame), RT1 = kMOTION_VECTOR, RT2-4 none. Draws the Stencil technique: the water's normal mask (blue), its motion vectors, and each water type's stencil bit. After DCLF's colour epoch and the blended decals. |
| The water | `FinishAccumulatingPostResolveDepth` 99939 `0x1412cb2e0` `+0x164` / 106584 `0x1414b3390` `+0x161` (renamed in SE) | `RenderBatches(0x5C000071 .. 0x5C006071)`: the surface, underwater, LOD and light passes, after the under-water blended draw (`+0x54`) and hint 10's group, before ISWaterBlend (`FUN_1412f05b0`, ImageSpaceManager +0x200, from kRAW_WATER into kMAIN when `DAT_143233639`) and DCLF's forward epoch (`+0x551`). |

FinishAccumulating also copies the main depth into kPOST_ZPREPASS_COPY again when water passes exist and flags bit 7 is set (SE
`0x1412cb07e`): the water's t7. FinishAccumulatingPostResolveDepth is vtable slot 0x2B (SE 99937 dispatches render mode 0 to it).

**Not BSWaterShader:** waterfalls and rapids are BSEffectShader meshes (DCLF's effect families); the underwater mask
(ISUnderwaterMask, Water.hlsl's UNDERWATERMASK) and ISWaterBlend are ImageSpace effects (P5.6).

**Main::RenderWaterEffects** (35561 / 36560) runs before the main pass: the water system's update (TESWaterReflections::Update 31383,
the displacement simulation through ImageSpaceEffectWaterDisplacement, 31385 and 99025) and the flow copies Unified Water patches out.

### The displacement simulation: ImageSpace's

ImageSpaceEffectWaterDisplacement (ImageSpace slot 31, shaders 86-94) runs the wading and rain ripple simulation into
kWATER_DISPLACEMENT and its swap. The water family does not draw it. Its nine shaders are in ImageSpace's covered list
(`ISWaterDisplacement*`, the `waterdisplacement` group, `ImageSpace.cpp`; built from `ISWaterDisplacement.hlsl`), so with
`CS_ORG_IMAGESPACE=1` it is a graph pass. It runs from the water system's update, before the main pass, and the water's draws read
kWATER_DISPLACEMENT at t2 as the engine binds it, through GpuTextures. In native the game half only plans the steps
(`Native/WaterEffects.h`); the render side draws each once, in order, and owns which texture of the pair is newest
(`WaterEffects::DisplacementTarget`).

## The family

CS draws the water in both graph modes; the engine's two water batches never run. The shared pieces are `SceneRenderer/EngineAccess/Family`
(render-graph.md, "Shared helpers for engine families"; programs, setup and the published inputs' rule are in
[primary-path.md](./primary-path.md)).

- **The batches** (`WaterBatches.cpp`, at the frame driver's two water points inside RenderWorld). Each first submits DCLF's water epoch
  for the water its scene path claims (`Indirect::ReachBatch`). The tracked water shapes the epochs do not draw (the wading displacement
  mesh, and any water the scene path refuses) are computed in `WaterNative.cpp` from the frame ticket's water shapes
  (`TicketPart::WaterScene`), GetRenderPasses' port and the water port's constants (`Features/Water/Port`). A batch that cannot be
  computed is not drawn and logs why once (`[DCLF] water: a batch is not drawn`).
- **What changes by frame.** DCLF classifies a water shape once and keeps its key, so GetRenderPasses' frame inputs reach the draw
  another way (`Port/WaterPasses.h`, `FrameDescriptors`; `WaterPassesTests.cpp` in `tests/DrawcallLimitFixCPU` toggles every one).
  With the camera under water the surface range draws the key's second pipeline, technique 8 of the same shape, which is built with
  the first. The Interior bit comes from the frame row. The water type's stencil bit is a frame value too: `TESWaterSystem::Update`
  clears `water+0x8c` and hands the bits out again in every update, to the waters in view with a displacement. DCLF's mask therefore
  leaves the stencil alone, and while a wading mask is in view the batch draws the plain mask again over DCLF's water of the same bit
  (a stamp: depth test only) to write it, before the wading passes that test it.
- **The pass** (`WaterDraws.cpp`). Each view has a client (`cs.water.mask`, `cs.water.surface`) at the EngineDraws anchor whose pass draws
  the run's draws in the engine's order, one RasterProgram draw each, with `Water.hlsl` built for ORG: the defines are ShaderCache's for
  the vertex descriptor (the pixel stage reads Wading at run time), and `DrawDesc::stencilReference` sets the draw's reference. Targets:
  the mask's two (kNORMAL_TAAMASK_SSRMASK, its swap, kMOTION_VECTOR imported once; each draw names the ones its state holds), the
  surface's one (kMAIN or kRAW_WATER), and kMAIN's depth-stencil read and written.
- **Per-draw latch** (2656 bytes): the constant groups, descriptors, texture and sampler indices and geometry (`WaterOrgDraw`), Light
  Limit Fix's strict lights and the directional shadow record (t98, from Deferred's CPU data,
  `Deferred::GetDirectionalShadowLightData`). The push block (112 bytes): the shared constants, three latch regions (the draw, the
  strict lights, t98) and 18 header handles.
- **The headers.** Water.hlsl's pixel stage includes Skylighting, the fog, Cloud Shadows, Dynamic Cubemaps, Light Limit Fix, IBL,
  Terrain and Volumetric Shadows, Wetness Effects and the shadow sampling header. Each resource is an `EXTERN` entry. A published
  graph resource is read by its id's index, which the client's pass declares (its writes are ordered before the water; "Published
  inputs" below); a D3D11 texture is read by heap index (GpuTextures, resolved per batch, no graph declaration); nothing reads a null
  view of the header's declared kind (`GpuTextures::NullOf`: 2D, 2D array, 3D, cube or a buffer). A D3D11 buffer (Light Limit Fix's
  D3D11 local shadows) cannot be read, and the batch says so (turn on its feature's ORG path).
- **What the mask reads.** The mask's pixel stage (the Stencil technique) samples no material slot and no header: it writes the normal
  mask from its positions' derivatives and the motion vectors. So its slots and headers are null views (`HeadersRead`). The surface
  never samples t0 (ReflectionTex), which is null the same way.

### Published inputs

A client's published inputs are fixed when the client is made (`Family::PublishedInputs`, `ListInputs` in `WaterDraws.cpp`): every id
the view's draws can read. An engine target is published once a graph reader asks for it, which can be after the first batch, so the
list cannot come from what is published at setup.

- **The surface:** the ids DCLF's registry lists at the headers' registers (the ported features' frame textures and frame graph
  buffers: Light Limit Fix's lights and local shadows, the fog's volumes, Cloud Shadows, Dynamic Cubemaps, Skylighting, Terrain
  Shadows, IBL, Volumetric Shadows' copy, Terrain Blending's depth at t17), the engine depths CS binds at a header
  (`Engine::Depth::kPOST_ZPREPASS_COPY`, `kMAIN_COPY`, `kPRECIPITATION_OCCLUSION_MAP` at t70), and the engine targets the material
  slots hold (`Engine::kMAIN_COPY`, `kREFRACTION_NORMALS`, `kWATER_DISPLACEMENT` and its swap, `kWATER_FLOW`, `kSSR`, `kSSR_RAW`,
  `kSSR_BLURRED0`, `Engine::Cubemap::kREFLECTIONS`).
- **The mask:** none.

At each build of the EngineDraws graph the client's pass declares a read, for order only, of every listed id that every graph
registers (`PublishedResources::IsRegistered`). Every id is published before the first graph build, so the client is never registered
again for one. DCLF's frame textures follow the same
rule (`Extensions::DeclareGraphTextures`).

A header or slot bound to a published export is read by its id's index (`PublishedResources::ShaderResourceIndex`) once a build
declared the id; the pass re-records when a header's index changes (the run's revision). A published input not listed
is an error that names the id; it belongs in `ListInputs`.

**Not the water's:** the engine's Utility draws into `kREFRACTION_NORMALS` (vs `0x61b`) are Lighting objects' refraction pass, DCLF's
refraction class.

### Accepted differences

- **Light Limit Fix's strict lights** are copied into each draw's latch (1232 bytes a draw).
- **First-person water and the local map's water** are other accumulators' and other ports'.

## Shader checks

`Water.hlsl`, `BloodSplatter.hlsl` and the headers they changed (ShadowSampling, Volumetric Shadows, Exponential Height Fog, Wetness
Effects, Light Limit Fix): `verify-shader-refactor.ps1` IDENTICAL for Water (vs, ps: the specular, light, underwater, LOD, stencil and
simple techniques with their flag sets, with and without every feature define), Sky, Lighting and Effect. `check-dual-target-shaders.py`
(FXC, SPIR-V, DXIL, spirv-val, push block 112 bytes) for 82 Water permutations with every feature define (`CLOUD_SHADOWS
DYNAMIC_CUBEMAPS ENABLESSR EXP_HEIGHT_FOG EXTENDED_HORIZON IBL LIGHT_LIMIT_FIX SCREEN_SPACE_SHADOWS SKYLIGHTING TERRAIN_SHADOWS
UNIFIED_WATER VOLUMETRIC_SHADOWS WATER_EFFECTS WETNESS_EFFECTS TERRAIN_BLENDING EFFECTS11 ENABLE_LL ENABLE_ACESCG CS_GAME_GAMMA=2.2
TRUE_PBR GRASS_LIGHTING EXTENDED_MATERIALS SSS SCREEN_SPACE_GI POSTPROCESS REAL_RAIN LOD_BLENDING TERRAIN_VARIATION
TERRAIN_HELPER CS_SKIN CS_HAIR`), each with no binding outside the heap in its DXIL. SIMPLE with REFLECTIONS or FLOWMAP and the light
techniques with REFRACTIONS fail on FXC before and after (the engine never builds them). The light techniques' pixel stage under
LIGHT_LIMIT_FIX reads nothing (no push block). Sky's ORG build still passes (its fog volumes take a zero handle).


