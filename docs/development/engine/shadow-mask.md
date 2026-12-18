# P5.13 residue: the shadow mask passes on the render graph

The engine's shadow mask passes, the residue census's `RT kSHADOW_MASK DS none` classes (1-2.5 draws a frame in the world, about 1.7 in
the inventory), drawn by ORG through Drawcall Limit Fix's engine draw family helpers
(`SceneRenderer/EngineAccess/Family`, render-graph.md "Shared helpers for engine families"). The code is
`src/Features/DrawcallLimitFix/Features/ShadowMask/` and `package/Shaders/Utility.hlsl`'s ORG build. RE done in Ghidra on 2026-11-11, SE 1.5.97 and AE 1.6.1170; AE 1.7.104 is not checked. IDs are Address Library IDs.

## RE

### The functions

| Function | SE | AE | Called from |
| --- | --- | --- | --- |
| Main::RenderShadowMasks (`FUN_1414cd600` on AE) | 100422 / `0x1412e3ac0` | 107140 / `0x1414cd600` | Main::Draw (AE `0x14064484c`), right after Main::RenderDepth (107139) |
| The world's shadow masks (`FUN_1414cd6a0` on AE) | 100423 / `0x1412e3b80` | 107141 / `0x1414cd6a0` | RenderShadowMasks, SE +0x90, AE +0x7E |
| A menu scene's shadow masks (`FUN_140972f70` on AE) | 51856 / `0x1408d2d70` | 52728 / `0x140972f70` | UI3DSceneManager::Render (51855 / 52727), SE +0x466, AE +0x461 |

**RenderShadowMasks** runs only when a light casts shadows (`_gLastFrameEnabledShadowCasterLightCount > 0`, or a flag): it sets the
clear colour (1, 0, 0, 0), or 0 in an interior, `SetCameraData` with the world camera, calls the world's masks, and restores the clear
colour.

**The world's masks**, in order:
1. `SetCurrentDepthStencilTarget(none)`, `SetRenderTarget(0, 0x12 kSHADOW_MASK, CLEAR)`: a deferred clear, issued at the next
   SetDirtyStates or ApplyState (skeleton.md, "What the engine does").
2. For each light of the shadow scene node's caster array (`ShadowSceneNode::GetShadowCasterLightArrayEntry`): a BSUtilityShader render
   pass on **ImageSpaceManager +0x48**, the screen quad TriShape, with the technique by the light's kind: directional (vfunc +0x30)
   `(cascades + 0x20) << 8 | 0x200002` (RENDER_SHADOWMASK, RENDER_DEPTH, TEXTURE; the cascade count in the filter bits), spot (+0x28)
   `0x400100` or `0x400000` (RENDER_SHADOWMASKSPOT, with or without the focus shadows' LOD_LANDSCAPE bit), parabolic (+0x40) `0x1000000`
   (DPB) else `0x800000` (PB), each `| 0x2002` and `+ 0x2B`. The alpha blend mode is the light's (a table indexed by light +0x520,
   AE `0x141aba740`; SE's not read), so the lights' masks combine in the target. `FUN_1414f3dc0` (AE; the pass's immediate
   render) runs BeginPass, SetupTechnique, SetupGeometry and `DrawTriShape` (the census's chain: 77263 <- 107637 +0x1A2 <- 107644 +0x31C
   <- 107141 +0x1C4 or +0x346).
3. The alpha blend mode back to 1.

**The menu scene's masks** are the same loop over the menu's own shadow scene node (`menuObjects`' node, UI3DSceneManager +0x30's
caster array at `0x142033068` on AE), with spot, PB and DPB lights only (no directional branch), its own blend table (AE `0x141905680`),
and `RestoreClearColors` at the end. UI3DSceneManager::Render calls it after the colour accumulator's cull and before its stencil and
`SubmitAccumulator` (menus.md, step 5 to 9): the census's `52728+0x1E5` chain, vs `0x1002002`, ps `0x1062002` (DPB) in the inventory.

**The shader** (Utility.hlsl, `RENDER_SHADOWMASK*` with `RENDER_DEPTH`): the vertex stage places the quad's position (`xy`; `z` from
VS b0 or b2, unread: no depth target). The pixel stage reads the scene depth (t2, s2), rebuilds the position with
`FrameBuffer::CameraViewProjInverse` and `DynamicResolutionParams2`, and tests the light's shadow maps (t3 with s3, t4 with the
comparison sampler s4; the focus shadows' stencil t5 and maps t6 with s6 under FOCUS_SHADOW) with PS b0 (VPOSOffset, the cascade
splits, the filter's parameters) and PS b2 (the projections: ShadowMapProj, FocusShadowMapProj, AlphaTestRef, ShadowLightParam), then
discards below the alpha test reference (b11). SharedData gives InInterior and the frame count (the noise).

## The family

The draws are computed from the shadow lights in both graph modes; the engine's mask passes never run.

- **Where it runs** (`ShadowMaskPoints.cpp`). The world's masks run when the frame driver reaches RenderPlayerView's call of
  Main::RenderShadowMasks, a menu scene's when CS draws the scene (menus.md). Each first clears kSHADOW_MASK (`Skeleton::ClearColour`),
  with the clear colour the engine's function sets, so the clear lands before the anchor's run.
- **The draws** (`ShadowMaskNative.cpp`, `Native::Build`). One screen quad per light of the light set the render half adopted (the
  sun's cascades, then the spot and parabolic lights), with the technique, the blend mode and the constants SetupTechnique and
  SetupGeometry would write: PS b0 (5 rows), b2 (28 rows) and the alpha test reference. The world's masks are fatal when they cannot
  be computed.
- **The pass** (`ShadowMaskDraws.cpp`). Each view has a client (`cs.shadow-mask.world`, `cs.shadow-mask.menu`) at the EngineDraws anchor,
  registered at setup, whose pass draws the run's draws into kSHADOW_MASK (`FrameAnchors::EngineTarget(18)`) in the engine's order, one
  RasterProgram draw each behind the client's run gate, with Utility.hlsl built for ORG and no depth.
- **Shared constants.** FrameBuffer and SharedData are the client's shared constants (`ClientDesc::sharedConstants`), which the anchor's
  epoch writes at its run, so a menu scene's run reads the menu camera's.
- **Published slots.** A slot holding a published graph texture (a depth or an engine target a graph pass writes) is read by
  the id's whole-resource index, and the pass declares the read so the graph orders the write first. The ids are fixed when the client
  is made (`Family::PublishedInputs`, `ListInputs` in `ShadowMaskDraws.cpp`: the engine depths `Engine::Depth::kMAIN`, `kMAIN_COPY`,
  `kPOST_ZPREPASS_COPY`, `kSHADOWMAPS`, `kSHADOWMAPS_ESRAM`, `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM`, `kFOCUS_NEO`, and the ids DCLF's
  registry lists at t17, `TerrainBlending::BlendedDepth` among them: Terrain Blending binds its blended depth at t2).
- **Slots read.** Utility.hlsl's ORG build reads t2, t3, t4 and, for a light with focus shadows, t5 and t6. The others are null views.
- **Per-draw latch** (640 bytes, `DrawConstants` / `UtilityOrgShadowMaskDraw`): the rows, the reference, the slots' indices, the
  geometry. The push block (24 bytes): the shared constants and the latch region.

### The focus shadows' stencil (t5)

The world's sun mask and the spot lights' masks are FOCUS_SHADOW techniques when an actor has a focus shadow (CS's descriptor bit
0x100 with RENDER_SHADOWMASK or RENDER_SHADOWMASKSPOT: `0x262102` for the sun, `0x462102` for a spot light). Their shader loads
t5, the main depth's stencil view (DXGI 47, X24_TYPELESS_G8_UINT), and takes the focus shadow maps (t6) where the stencil is not 0.

- **The view.** GpuTextures cannot import it (`rhi::helpers::ToRHI` has no X24_TYPELESS_G8_UINT, and BasicRHI's Vulkan views of a
  depth-stencil format take the depth aspect: `VkSampledImageAspectMaskForFormat`), so it is a view of the graph's own.
- **What the engine's draw reads.** The stencil from the view's green component (`.y`), where X24_TYPELESS_G8_UINT puts it in D3D11,
  DXVK and D3D12.
- **The ORG build** reads t5 as well: `ShadowMaskNative` binds kMAIN's stencil plane view (ORG's `SRVViewType::Texture2DStencil`,
  BasicRHI's `planeSlice = 1`), which `ShadowMaskDraws` declares and resolves by kMAIN's published id (t2 may hold Terrain
  Blending's depth). Vulkan returns that view's stencil in red, so the SPIR-V build reads `.x`. For a light with focus shadows it
  also writes FocusShadowFadeParam (SetupTechnique's distance fade), FocusShadowMapProj (each focus descriptor projected as a
  cascade) and binds kSHADOWMAPS at t6 with a comparison sampler at s6, as FUN_1414fbab0 and FUN_1414fbd30 do.
- **The marks.** DCLF redraws each focus target's members over the main depth and sets the stencil to the
  target's index + 1 (`MainPipelines.cpp`, the focus mark pipelines). The engine's own marks can't be used: they are redraws
  of its geometry, whose depth doesn't match DCLF's.

### The shadow map at t3 and t4

The shadow mask descriptors carry filter selector 3 (bits 17 and 18), which ShaderCache does not support: it logs
`Unsupported Utility shadow-filter selector 0x3` and builds SHADOWFILTER 0 for both builds (dclf-validation.md, "Bugs found by
parity"). SHADOWFILTER 0 samples the shadow map through its plain view, t3, and compares by hand; the other filters use the
comparison view, t4.

- **The ORG build** reads the plain view through t4's index (`TexShadowMapSampler` is `Textures[1].x`): t3 and t4 are views of the
  same shadow map, and every light type samples both at the same slice. t3 is no longer a read slot (`SlotRead`); its sampler, s3,
  still is (`SamplerRead`), since the filter-0 path samples through it.
### The shader's ORG build

`Utility.hlsl` under `CS_ORG_BINDLESS` (RasterProgram's builds only; DCLF's own Utility builds define `DCLF_BINDLESS` and are unchanged)
builds only the shadow mask techniques (an `#error` for any other): its PS constants, alpha test reference and slots come from the
latch (a column_major matrix rebuilt from its column registers), and the vertex stage pulls the quad's vertex (`DCLFVertexPull.hlsli`,
as Water.hlsl). `verify-shader-refactor.ps1`: IDENTICAL for 14 PS permutations (the four shadow mask techniques with SHADOWFILTER 0, 1, 2,
4 and 8 and FOCUS_SHADOW, depth, shadow map, alpha test, refraction normals, local map, parabolic shadow maps) and 8 VS permutations.
`check-dual-target-shaders.py`: FXC, SPIR-V, DXIL and spirv-val pass for RENDER_SHADOWMASK (filters 1 and 4, FOCUS_SHADOW),
RENDER_SHADOWMASKSPOT, PB and DPB, both stages, push block 24 bytes.

Known, not this family's: ShaderCache logs `Unsupported Utility shadow-filter selector 0x3` for every shadow mask descriptor (bits
17 and 18 of CS's descriptor are set) and builds SHADOWFILTER 0. CS's D3D11 builds take the same defines, so both builds agree.
