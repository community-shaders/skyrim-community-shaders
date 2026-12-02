# focusshadow2: focus shadows in the graph modes

Continues [focusshadow.md](focusshadow.md). User decision (2026-12-02): make focus shadows visible first; the switch ships with
that.

## What the graph modes were missing

Both guest and native draw the shadow masks with `ShadowMaskNative` (the masks' draws computed from the shadow lights). For a focus
technique (descriptor bit 0x100) it filled none of the focus inputs the engine's setup gives the shader:

- **FocusShadowFadeParam** (PS b0 row 4). SetupTechnique (AE 0x1414fa160) writes one per focus target, for every technique: 1 near,
  `(far^2 - d) / (far^2 - start * far^2)` once the target's squared distance `d` (the first float of its 16-byte entry in the
  focus target array) passes `start * far^2`. `far` and `start` are settings (AE 391768 / SE 513779, AE 391765 / SE 513777).
- **FocusShadowMapProj** (PS b2 c4-c15). FUN_1414fbd30 projects each focus descriptor (`focusShadowmapDescriptors[i]`, light
  +0x160) like a cascade, for a light with `drawFocusShadows`.
- **t6 and s6.** FUN_1414fbab0 binds kSHADOWMAPS's depth view (the focus maps from slice 4) at t6 with a comparison sampler.
- **t5, the stencil.** The engine binds kMAIN's stencil view. The ORG build of Utility.hlsl read no stencil at all.

So in guest the focus branch only ran on frames whose mask program was still building (the engine drew the mask): the
intermittent difference focusshadow saw.

## Changes (the read side, done)

- `LightSet`: the light's focus descriptors (`ShadowLight::focus`) and the fade values (`MaskSettings::focusCount`, `focusFade`),
  read where the other mask values are read.
- `ShadowMaskNative`: writes the fade row and the focus projections, binds kSHADOWMAPS at t6 with a comparison sampler at s6, and
  kMAIN's stencil view at t5.
- `ShadowMaskDraws`: the mask pass also declares kMAIN's stencil plane view (`SRVViewType::Texture2DStencil`, a subresource of its
  own on D3D12) and resolves its index (`ReadMainStencil`). It reads kMAIN by id, not t2's export: with Terrain Blending t2 holds
  `TerrainBlending::BlendedDepth`.
- `PublishedResources::StencilResourceIndex`: the published texture's stencil view index.
- `Utility.hlsl`: the ORG build reads t5 too: `.x` under SPIR-V (BasicRHI's Vulkan stencil view, no swizzle), `.y` otherwise
  (D3D11, DXVK and D3D12's X24_TYPELESS_G8_UINT). The convention is DepthCopy.hlsl's.

No BasicRHI or ORG change was needed: both backends already honour `planeSlice = 1` (BasicRHI 26a604c), and ORG makes a
stencil SRV for every 2D depth-stencil texture. org-extension-api-notes.md's "A stencil view of a depth-stencil image" is out of
date.

Evidence the read side works: guest with the ORG shader forced to stencil 1, focus-on vs focus-off on the player crop: 39.4
(run 1202-130652-ish, label fs2-guest5) against 0.9 normally. Diagnostic logs (removed) showed the stencil index (113), t6 (130),
three focus maps and fades of 1 on every sun mask.

## What is left: the marks (guest and native)

With the read side in place the stencil is still 0 at mask time in guest, so no pixel takes the focus maps.

- **Guest, cause confirmed:** the engine's marks are its re-draws of each target (FUN_1414b2280, SE 99925 / AE 106569, called at
  RenderDepth +0x1D8 / +0x337, then StartAccumulating at +0x25D / +0x3BB), and the registration withholds them for DCLF's actors.
  Tried: a thread-local scope that lets those registrations through (and exempts them from the leak tap). The engine then drew
  the marks (logged: passes kept, StartAccumulating per target every frame), but the stencil still read 0 (runs fs2-guest4,
  fs2-guest6: reading `.x` or `.y`). The engine's re-draws do not pass the depth test against DCLF's depth: RenderDepth draws
  them with depth test on and no write, and DCLF's depth comes from its own vertex path and camera (late look), so it does not
  match. Reverted: the marks have to come from DCLF.
- **Native:** `RenderGraph/Engine/Native/RenderDepth.cpp` draws no marks.

Design for the marks (one implementation for guest and native, both pipelines):

1. A focus-mark view in the depth epoch, after the main view's depth (both phases) and before first person, as the engine
   orders them. Faces = the focus targets (at most 4). Each face is the main camera's latch with `focusRoot` = the target's
   root + 1 (`roots.Find(target)`, as ShadowEpochs does for focus shadow views), frustum cull on, no visibility stamping.
   BuildDrawsCS and the CPU cull (`Cull.cpp`) already filter by `focusRoot` for any view.
2. Pipelines: each main depth pipeline's variant with stencil on: func Always, pass Replace, write mask 0xFF, depth test
   LessEqual, no depth write. The same vertex path as the Z-prepass, so the depths match.
3. Recording: `SetStencilRef(face + 1)` before each face's buckets (BasicRHI `CommandList::SetStencilRef`, abi 9).
4. GPU-driven frames: a view kind beside Reflection and FirstPerson (`Core/Render/Views/ViewSlots.h`, `ViewEpoch*.cpp`, the
   schedule in `Schedule/Frame.cpp`). CPU frames: the depth site culls it as a `ViewType::Main` CullView with `focusRoot` and
   `noStamp`, recorded after the main lanes.
5. Native `RenderDepth.cpp`: its comment becomes the view's point; nothing else.

Estimated size: a new view kind and pipeline variants across about ten files, plus both pipelines' tests. Exteriors are GPU-driven
by default, so both are needed.

## Runs (Opt, stage fs2)

| run | config | result |
| --- | --- | --- |
| 1202-125649 fs2-d3d11 | d3d11+focus-shadow | on/off 2.35, on/on-again 0.75: works |
| 1202-125609 fs2-guest3 | guest+focus-shadow | on/off 0.89: no marks |
| fs2-guest5 | guest, stencil forced to 1 (experiment) | on/off 39.4: read side works |
| fs2-nvk | native-vulkan+focus-shadow | passed, no difference (no marks) |
| fs2-guest (first) | guest with the engine marks let through | tap error: engine leak (MaleHeadNord, depth) |

hlslkit (FXC, 446 Utility variants): 0 errors, 0 new warnings. The ORG build compiles at runtime (no errors logged).

## Tooltip

While the marks are missing in the graph modes: "Gives the player and nearby actors their own high-resolution shadow maps, so
their shadows stay sharp. When off, they cast shadows from the regular shadow maps only. Applies immediately. With the render
graph on (guest and native), focus shadows are drawn but not yet shown, so turning this off only saves their cost."

## Proposed decision line

focusshadow2: the graph modes' shadow masks now give the focus branch everything the engine's setup does (fades, focus
projections, kSHADOWMAPS at t6, kMAIN's stencil plane at t5 via ORG's existing stencil SRV; Utility's ORG build reads it, `.x`
on SPIR-V). Still invisible in guest and native: the stencil marks. The engine's re-draws cannot mark DCLF's depth (tried,
reverted), so DCLF must draw them: a focus-mark view per target (main camera, focusRoot, stencil Replace pipeline variants,
SetStencilRef per face) in both pipelines.
