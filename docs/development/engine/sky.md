# P5.3: the sky on the render graph

The BSSkyShader draw family drawn by ORG through Drawcall Limit
Fix, in the main view and the water reflection's faces, with Cloud Shadows' fourth render target (its layers) an output of the ORG pass.
Reverse engineered with GhidraMCP on SE 1.5.97 and AE 1.6.1170 (2026-11-10). IDs are Address Library IDs. The code is
`src/Features/DrawcallLimitFix/Features/Sky/`.

## RE

### The shader

`BSSkyShader` (SE vtable `0x141865c70`). Its slots: 2 SetupTechnique, 3 RestoreTechnique, 4/5 the base (empty) SetupMaterial and
RestoreMaterial, 6 SetupGeometry, 7 RestoreGeometry. Renamed in Ghidra (SE): `BSSkyShader::SetupTechnique`, `SetupGeometry`,
`GetTechniqueIndex`. The AE renames did not take (the server answered success but the names did not change).

| Function | SE ID / addr | AE ID / addr |
| --- | --- | --- |
| SetupTechnique | 100639 / `0x1412fa900` | 107402 / `0x1414e5d00` (the technique index is inlined) |
| SetupGeometry | 100640 / `0x1412fabb0` | 107403 / `0x1414e6030` |
| GetTechniqueIndex (pass id to raw index) | `0x1412fb440` | inlined |
| RestoreTechnique | `0x1412fa810` (no Ghidra function; read from the bytes) | |

The pass ids and raw indices (`FUN_1412fb440`; CS's `ShaderCache::SkyShaderTechniques` is the raw index):

| Pass id | Raw | Technique | CS defines |
| --- | --- | --- | --- |
| `0x5C00005D` (any other) | 0 | SunOcclude | OCCLUSION |
| `0x5C006072` | 1 | SunGlare | TEX DITHER |
| `0x5C00005F` | 2 | MoonAndStarsMask | TEX MOONMASK |
| `0x5C000060` | 3 | Stars | HORIZFADE |
| `0x5C000062` | 4 | Clouds | TEX CLOUDS |
| `0x5C000063` | 5 | CloudsLerp | TEX CLOUDS TEXLERP |
| `0x5C000064` | 6 | CloudsFade | TEX CLOUDS TEXFADE |
| `0x5C000061` | 7 | Texture (sun, moons) | TEX |
| `0x5C00005E` | 8 | Sky (the dome) | DITHER |

**SetupTechnique** (shadow state offsets from RSS, SE `0x143027eb0`): `BSShader::BeginTechnique` with the technique's vertex and pixel
descriptors, then depth mode 1 (test, no write) for every technique, then per raw index: 0 write mode 0 (no colour); 1 depth off,
blend 2 (SRC_ALPHA, ONE), write mode 11; 2 alpha test on, write mode 0, depth mode 3 (write), depth bias mode 3 (the moon masks write
depth only, so the stars behind a moon fail); 3 blend 2; 4-7 blend 1 (SRC_ALPHA, INV_SRC_ALPHA), depth bias mode 2; 8 blend 1. Every
technique binds PS t2 = the noise gradient (`DAT_14302c928`), WRAP, POINT.

**RestoreTechnique** (`0x1412fa810`, decoded from the bytes): blend 0, write mode 1, depth mode 3, alpha test off, depth bias 0, then
`BSShader::EndTechnique`. So each technique starts from write mode 1 (RGB) and no bias.

**SetupGeometry** maps the vertex stage's PerGeometry (the current vertex shader's group 2, RSS+0x348 then +0x38) and the pixel
stage's (RSS+0x350 then +0x30), writes them through the shaders' constant tables, unmaps, and binds both at b2:

- `WorldViewProj`: the geometry's world (`+0x7c`, less the posAdjust; the first-person accumulator's offset when `acc+0x128`) times
  the camera's view-projection (RSS+0x430), transposed. `World` the same without the projection; `PreviousWorld` from the previous
  world (`+0xb0`) with the previous posAdjust.
- `EyePosition`: the accumulator's eye (`acc+0x16c`) less the posAdjust. `VParams`: the float `DAT_141e0df6c` (AE `DAT_1420330fc`).
- `TexCoordOff`: clouds only (sky object 3), the cloud layer's offset from `DAT_143233710[usCloudLayer]` (AE `DAT_14338cb10`).
- `BlendColor[3]`: zero, then `kBlendColor` (+0x88) for objects 0, 1, 3, 5, 6, 7; the atmosphere (2) takes the sky's three colours
  (`DAT_1432336d8`); the sky quad (4) zero with `[0].w = 1`.
- PS `PParams.x`: clouds' `fBlendValue` (+0xb8), `1 - x` for CloudsFade unless `bFadeSecondTexture`; `.y` the sky scale times
  ImageSpaceManager+0xe4, 0 for the sun glare and the moons.
- Textures: t0 the base (+0x98) or a default (`DAT_14302c900` for 0 and 3, `DAT_14302c920` for the others), WRAP, LINEAR (filter 1);
  CloudsLerp t1 = the blend texture (+0xa0); CloudsFade's t0 is the blend texture when `bFadeSecondTexture`.
- Blend 2 for the sun (0) and the moons (6).

Every offset and global is the same in AE (`DAT_14202aeb8`/`aec0` are the shader pointers, `DAT_14202afa0` the view-projection).

### The draws

The sky's passes register through `BSBatchRenderer::RegisterPass` like any other (push-front into the technique's group), and are
drawn by **`BSShaderAccumulator::FinishAccumulating`** (SE 99938 `0x1412cacd0`, AE 106583 `0x1414b2d90`), render mode 0's function
for every accumulator (FUN_1412cac20 dispatches by render mode), at one call:

| Call (SE / AE) | What |
| --- | --- |
| +0x8E / +0x84 | `RenderBatches(1 .. 0x5C00002F)`: the opaque batches (CS's `Main_RenderWorld_Start`) |
| ... | the opaque persistent lists (hints 9, 8, 1, 0) and techniques 0x30-0x5C |
| **+0x247 / +0x237** | **`RenderBatches(0x5C00005D .. 0x5C000064)`: the sky**, with alpha test on and its reference 128/255 |
| ... | write mode 11 |
| **+0x284 / +0x274** | **`RenderPersistentPassList(geometry group 13)`: the cloud layers** (SE `0x1412caf54` calls `0x141306240`, AE `0x1414b3004` calls `0x1414f19d0`, ID 100840 / 107630), when the group is a pass list (`+0x26 & 1`); else `RenderBatches(1 .. 0x5C006074, group 13)` |
| ... | write mode 1; decals (`BSShaderAccumulator::RenderDecals`, SE `0x1412cbb20`) |
| +0x319 / +0x308 | blended decals (`RenderBlendedDecals`, SE `0x1412cbcc0`); CS's `Main_RenderWorld_BlendedDecals` and DCLF's colour epoch are here |

**The cloud layers are not in the sky batch.** `BSSkyShaderProperty::GetRenderPasses` (AE `0x1414e6fd0`) gives a cloud pass (sky object
3, techniques `0x5C000062`-`64`) accumulation hint `0x11`; every other sky object gets none (the batch). The accumulator's registration
(AE `FUN_1414b2330`) puts hint `0x11` into geometry group 13 at its tail (`FUN_1414f17f0(group, pass, 0)`: appended, in registration
order) and hint `0x12` (BSEffectShader sky objects) at its head. So the clouds are group 13's pass list (`GeometryGroup::passList`,
linked by `BSRenderPass::passGroupNext`), drawn by `RenderPersistentPassList` right after the sky batch with write mode 11: each pass
through `RenderPassImmediately` (BeginPass, SetupGeometry, `DrawTriShape`), with the cull mode set per pass. This is why the probes of
round 2 and later never saw techniques 4-6 in the batch, and why the faces' Cloud Shadows overrides stayed on D3D11.

So the sky is drawn **after** the engine's opaque groups and **before** the decals and DCLF's colour epoch, into the GBuffer (CS's
deferred pass binds 8 targets; the sky writes the first three: `kMAIN`, `kMOTION_VECTOR`, `NORMALROUGHNESS`) with the Z-prepass copy
as its depth target. The sky draws at `z = w`, so it only covers pixels at the far plane; DCLF's opaque draws are on other pixels.

Inside the batch, `BSBatchRenderer::RenderTechniqueGroup` (SE `0x141308030`) sets the cull mode, alpha test and alpha-to-coverage per
group (0 and 4 back-face culled, 2 and 3 two-sided; 1, 3 and 4 alpha tested; group from `FindTechniqueGroup` `0x141308bb0`: two-sided
and alpha test bits, 4 for property flag bit 54), then `RenderPassImmediately` per pass: `BeginPass` (SetupTechnique), SetupMaterial,
SetupGeometry, and the geometry dispatcher's draw, **`DrawTriShape`** (SE 75477, AE 77263) for the sky's static TriShapes.

The reflection faces: `BSCubeMapCamera::RenderFaces` (100780 / 107564) clears the face (`kREFLECTIONS`, slice per face) and the
cube depth (`kCUBEMAP_REFLECTIONS`, slice 0, shared by every face) and submits the face's accumulator with render mode 0, which
reaches the same FinishAccumulating, so the same +0x247 call draws each face's sky after its opaque groups. DCLF's face draws come
later, in the depth epoch, loading the face (`reflection/view.faces`).

What is not in the batch: the **sun occlusion query** (SunOcclude) is drawn by `Sun::SubmitOcclusionQuery` (SE 25799, `0x1403bbf20`;
its draw SE 99958) from `Main::RenderWorld`'s end into the sun's own accumulator (Sun+0x50) with an engine occlusion query, read back
by `Sun::UpdateOcclusionQueries`; the **sun glare** (0x5C006072) is outside the range. The glare is the `cs.sky.glare` client's; the query is
CS's own ([occlusion-queries.md](./occlusion-queries.md)).

**The depth bias viewport offsets** (`BSGraphics::CreateDepthBiasViewportOffsets`, SE 75829 `0x140d891f0`, AE `0x140e65d10`, renamed
in SE): the table is a constant, `{0, 1.5e-5, 0, 0, 0, 0, 2.6e-5, 1.5e-5, 2.8e-5, 1.7e-5, 3e-5, 1.9e-5}` (SE `0x141794530`, AE
`0x1419db270`). The sky takes nothing off the viewport's depth range: the graph's sky with the offset of the shadow state's bias mode
wrote its far-plane depth short of 1, and the deferred pass lit and fogged it as geometry (grey overcast sky, darker exposure, clouds
over the moons). The family's viewport takes mode 0.

### Cloud Shadows on D3D11

Cloud Shadows hooks SetupGeometry (slot 6). For a cloud layer it finds the layer (`Sky::clouds`), and inside a face render it sets
`overrideSky`. At the draw's state flush (`State::Draw`, from `SetDirtyStates`) `SkyShaderHacks` then clears the face's first layer on
the face's first cloud draw, copies the previous layer into this one, binds the occlusion of last frame at t26, the face depth at t17
and its 4th target (the layer's face RTV), with its own blend state (SRC_ALPHA, INV_SRC_ALPHA on every target, no independent blend)
and no depth target. The last layer is copied into the occlusion cubemap at the next reflections prepass (t25, t26).

## The family

CS draws the sky in both graph modes. The engine's sky batch never runs: `SkyNative.cpp` computes the draws the engine's
BeginPass, SetupTechnique and SetupGeometry would make, from what the game half took, and the shared pieces in `SceneRenderer/EngineAccess/Family`
run them (render-graph.md, "Shared helpers for engine families"; programs, setup and the published inputs' rule are in
[primary-path.md](./primary-path.md)).

- **Where it runs** (`SkyBatches.cpp`). The main view's sky, the sun's occlusion query and the sun glare run at the frame driver's points
  inside RenderWorld. A water reflection face's sky runs when the reflection epoch draws the face (`PrepareFace`, `SubmitFace`).
- **The draws.** The game half takes the sky root's objects into the frame ticket (`TicketPart::SkyRoot`): per pass the property's
  values, its textures (held, since a weather change can release them) and its geometry. `BuildMain` makes the main view's, the sky's,
  then the sky-object effects', then the cloud layers', in the engine's order; `BuildFace` makes the passes the engine's face cull would
  register, with the face's camera. A draw whose program still builds or whose texture streams in is
  left out until it is ready, and a load hold waits for it. A batch, a face or a pass that cannot be drawn is a tap error that names it
  (`[DCLF] sky: ...`, `[DCLF] reflection faces: a face is not drawn`).
- **Sky-object effects.** A `BSEffectShaderProperty` with flag bit 45 under the sky root (the storm skies' nebulae in Azurite Weathers'
  `HeavyStormSky.nif`, for one) gets accumulation hint `0x12`: each registration is put at geometry group 13's head, so they
  draw newest first, after the sky batch and before the clouds, in the main view and the faces. The game half takes what its draw
  reads (`Scenes::Native::EffectFactsOf`: the descriptors with `SkyObject`, bit 24, which puts the vertices on the far plane; the
  material; the transforms). The draw is Effect.hlsl's ORG build, with the menu scenes' constants (`Scenes::Native::ComputeEffect`),
  its bytes latched after the run's sky constants. Its states are `RenderPersistentPassList`'s cull and alpha test, then
  `BSEffectShader::SetupGeometry`'s (AE `0x1414eab10`): depth mode from the depth flags, depth bias mode 2, the alpha property's blend
  (`FUN_14150bc80`). The main view's pixel stage is the `Deferred` form, as in CS's deferred pass. An effect under the sky's aurora
  root (the weather's aurora model: vanilla ribbons, or a storm's nebulae) carries CS's `IsAurora` bit, so Procedural Aurora hides it
  in the shader and Effects11 grades it, as `State::UpdateEffectShaderPermutation` does in the engine's draw.
- **Physical Sky's storm replacement.** Geometry the replacement owns (`PhysicalSky::IsReplacedSkyGeometry`) never reaches the
  engine's pass lists (its `AppendVirtual` and `GetRenderPasses` hooks). The capture leaves it out the same way.
- **No sky.** In a cell without one the engine keeps the sky root and hides it, with the sun glare's node, for the whole stay (the sky
  mode's setter, AE `0x14040a2e0`, called as the cell is entered). Its culls then register nothing. The part says so
  (`RootObjects::shown`), and the main view and the faces draw no sky. The sun's occlusion query does not depend on the root: the Sun
  has no query geometry in such a cell, and without it neither the engine nor CS submits a query.
- **The latch.** Everything per draw is in the draw's latch region (`SkyOrgDraw`, 352 bytes): the constants, the geometry, the heap
  indices of t0-t2 and their samplers, and t26. The push block (52 bytes) holds only what a client's pass declares (the shared
  constants, t17, t25, the headers) and the latch handle, so a recording is kept while textures, buffers or constants change.
- **The pass** (`SkyDraws.cpp`). The anchor (`Sky` for the main pass, `SkyReflections` for a face) draws the run's draws in the
  engine's order, one RasterProgram draw each, with CS's `Sky.hlsl` built for ORG. The vertex stage pulls the geometry
  (`DCLFVertexPull.hlsli`).
  - Main: the three GBuffer targets, the depth target read and written (the moon masks write depth), t17 the scene depth CS binds.
  - Faces: two passes. The draws that write no occlusion, on the face with the cube depth. Then the cloud draws Cloud Shadows
    overrides, on the face and their Cloud Shadows layer (below), without a depth target and with the cube depth at t17.
  - Every draw's index count is a run gate entry the client's commit opens for its run only.
- **Cloud Shadows' layers.** Cloud Shadows keeps per-layer occlusion: layer L of a face holds the occlusion of the face's layers up to
  L. The main pass's clouds read their own layer at t26 for their self shadowing, and Cloud Shadows' copy reads the last layer into
  the occlusion cubemap. A face's cloud draw writes its layer through an import of it (`ORGCloudShadows::ImportLayer`; the copy
  imports the last layer the same way, so one graph resource serves both). A layer starts cleared (`CloudShadows::NoteGraphCloudLayer`)
  and each cloud draw also draws its occlusion into the face's later layers (its face target write-masked,
  `ProgramKey::maskedTargets`), so a layer holds the occlusion of every layer up to it. The cloud layers must come in rising order. No
  clear runs outside the gate: a replayed recording only loads.
- **Self shadowing (t26).** A main pass cloud layer reads its own layer (`texCloudShadowLayers[currentLayerForDraw]`, by heap
  index); everything else reads the occlusion cubemap (t25's, `SKY_ORG_OCCLUSION`). Binding the whole occlusion to the main clouds
  darkens every layer by all of them.
- **Inputs.** The headers (t76, t77, t30, t31) resolve through `Family::ResolveHeader`. t17 is first matched against the engine's
  depth targets: an engine depth is imported once as a target (`FrameAnchors::EngineDepth`), which publishes it, so it must be matched
  before the published ids. A D3D11 view (Terrain Blending's D3D11 depth, a header CS binds as a D3D11 view) is read by heap index; an
  empty register reads a null view of its declared kind (`GpuTextures::NullOf`: a cube for t25, t30 and t31). A 2D null read as a cube
  is undefined on the GPU; AMD loses the device on it. t25 is Cloud Shadows' occlusion, declared by id while the feature is loaded.
- **Graph rebuilds.** The clients register at setup. Nothing in play registers, refreshes or imports again: the published inputs are a
  fixed list whose newly published ids join the declared reads at the rebuild their first Publish causes for every graph.

### Accepted differences

- **A face's cloud layer Cloud Shadows does not find** (not in `Sky::clouds`) is drawn with the face's other draws, before the
  overridden cloud layers.
- **Up to seven anchor runs a frame** (the main pass and six faces), each an epoch.
- **The face clouds' layers are drawn again** into every later layer: n(n-1)/2 extra occlusion-only draws a face for n layers.
- **The moon masks' depth** is written into the Z-prepass copy as on D3D11, by the anchor's pass at the same point.
- **The sun glare** is drawn by the `cs.sky.glare` client at the EngineDraws anchor, built from the frame ticket after the world's
  blended draws. The engine's own draw is at the post-resolve's last RenderBatches (SE 99939 +0x616, AE 106584 +0x605).
