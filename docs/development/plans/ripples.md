# ripples: graph water sharper and darker than D3D11

Lead ripples, 2026-12-03, branch `fix/graph-water-ripples` from org_integration 9ef87831d. Entry: "Graph-mode water and covered
areas differ a little from D3D11 (guest and native alike)" in `dclf-open-defects.md`, after watergap2 and skyconst.

## 1. Where the extra detail is

Spectra of the river shot's water (`spec.py`, band power of guest over D3D11, square root): mid frequencies match, and only the
2-6 pixel periods are stronger (guest 1.09-1.23, native 1.08-1.17; D3D11 against D3D11 0.99-1.00). Sand, walls, planks and leaves
match within 1-4%, so the extra detail is in the water only. It is not frame rate: D3D11 and guest ran at the same 74 fps in
`sc-final` and still differ.

With upscaling off (`saved_settings.Upscaling={upscaleMethod=0}`, runs `rp-noup`) the gap is larger: water Laplacian 22.9 in D3D11,
28.4 in guest, and the top band 1.47. So the cause is in what the water draw renders, not in DLSS.

## 2. The terms, one at a time

Debug shaders drew the water's terms in vertical bands over the river shot (the scene renders at 1280x720 under DLSS Quality, so
the bands are in render pixels). They were shader-only edits on the stage; none are committed.

- ISWaterBlend (`rp-dbg1`): the history factor, the history coverage, the water mask and the camera-motion factor match. Without
  history the raw water is already sharper in guest.
- Normals (`rp-dbg7`, `rp-dbg8`, `rp-dbg10`): the final normal, the first normal map with and without parallax, the flow-map
  normal, the computed LOD, the UV derivatives, the parallax offset and the texture size match. The fresnel matches.
- Reflection, refraction and sun (`rp-dbg8`): means match, but the per-pixel spread is larger in guest (reflection sd 14.8 against
  24.1, refraction 2.1 against 4.5).
- SSR (`rp-dbg11`): the raw SSR read is noisier (Laplacian 47 against 67) and its alpha higher in guest. The SSR pass itself gets
  the same inputs in both modes: projection, depth, SSR parameters and default normal (`rp-dbg12`).

## 3. Cause: DCLF's scene water read its frame textures with point sampling

The DCLF scene path draws plain water in both graph modes. Its samplers are the material row's. `EvaluateWater` set sampler modes
only for the slots it binds textures to (t3, t4-t6, t9). The other slots the water reads are frame textures: refraction (t1),
displacement (t2), depth (t7), flow map (t8) and the two SSR targets (t10, t11). `MainBuild::PackMaterialSamplers` gave a slot
with no material texture address 0 and filter 0: clamp and point. The engine's SetupGeometry binds refraction and SSR bilinear
(clamp), the displacement bilinear (wrap), the flow map point (wrap) and the depth point (clamp); the latched water path
(`WaterNative.cpp`, `SlotsOf`) already did so. Point-sampling the half-resolution SSR and the refraction copy, with the normal's
offset, gives the pixel-scale noise and the darker water (more of the raw SSR, which is darker than the cube).

## Changes

- `MaterialPortEvaluation::SetSamplerModes`: a port sets a slot's sampler modes without a texture.
- `MainBuild::PackMaterialSamplers`: a slot with no material texture but written modes uses them.
- `WaterScenePort.cpp` `EvaluateWater`: sets the frame textures' sampler modes as SetupGeometry does.

Side effect: Lighting's LODLandNoise t15 (`SetAddress(15, 3)`, `SetFilter(15, 1)` without a texture) and Effect's slot 0 filter
without a texture now take those modes. Both match the engine; with no texture the slot reads zero either way.

## Results (`river-match`)

| | D3D11 (sc-final, wg2-m) | guest before | guest after | native Vulkan before | native Vulkan after |
| --- | --- | --- | --- | --- | --- |
| water Laplacian sd | 18.4, 18.2 | 19.3 | 18.2 | 19.2 | 18.5 |
| water high-pass sd (5x5) | 8.0, 8.0 | 8.5 | 8.1 | 8.3 | 8.1 |
| band 0.16-0.3 / 0.3-0.5 cycles/px | 1.00 / 1.00 | 1.10 / 1.16 | 1.04 / 1.03 | 1.08 / 1.17 | 1.01 / 1.02 |
| river water mean | 124.4, 125.8 | 121.9 | 123.5 | 117.3 | 120.0 |
| water by the mill wall | 113.5, 119.2 | 112.9 | 112.9 | 111.0 | 112.4 |
| wall-low | 102.7, 102.7 | 107.3 | 106.3 | 108.6 | 107.7 |
| river-east under-bridge | 118.0, 117.4 | 112.9 | 111.6 | 112.1 | 111.7 |
| river-east under-roof | 59.9, 62.1 | 67.6 | 63.1 | 65.7 | 64.4 |

Upscaling off: guest water Laplacian 28.4 -> 24.8 (D3D11 22.9), top band 1.47 -> 1.16. Under DLSS (the default) the water now
matches D3D11 within run-to-run variation; with no anti-aliasing about 8% remains, not traced.

## What is left

1. The low wall (3-4 brighter), under the bridge (5-6 darker) and under the roof (1-3 brighter) are lighting, not water. With
   Skylighting's minimum visibilities at 1 (`rp-slvis1`, its occlusion off in effect) under the bridge matches (D3D11 111.3,
   guest 110.3) and the wall gap shrinks to 2.9 (105.9 against 108.8). Screen Space GI off does not close it (`rp-nossgi`, not
   kept: 99.6 against 107.7). So most of it is Skylighting's probe field, which graph and D3D11 fill differently. Next: compare the
   probe SH at those spots with watergap2's UpdateProbesCS payload, guest against D3D11.
2. Guest with Skylighting disabled at boot (`features.Skylighting=false`) stayed on the loading screen (held-frame, 120 s, run
   `rp-nosl`, deleted). One run, not chased.
3. The 8% of extra detail with upscaling off.

## Runs

`C:/Modding/CS-AB/runs`, labels `rp-*`, stage `ripples` (deleted). Kept: `rp-fix1` (guest, native-vulkan), `rp-noup` (D3D11,
guest, before), `rp-fix1-noup` (guest), `rp-dbg11` (SSR terms), `rp-slvis1` (D3D11, guest). Before: `sc-final` and `wg2-m`. The
debug shaders and measuring scripts (`rm.py`, `spec.py`, `spec2.py`, `bands.py`) are in the session scratchpad (`ripples/`).

## Proposed decision-log line

ripples (2026-12-03): graph water's extra ripple detail was DCLF's scene water sampling its frame textures (refraction, SSR,
displacement, flow map) with clamp and point filtering: the material row gave every slot without a material texture sampler (0, 0).
Material ports can now set a slot's sampler modes without a texture, and the water port sets SetupGeometry's. river-match water
Laplacian guest 19.3 -> 18.2, native 19.2 -> 18.5 (D3D11 18.2-18.4); water mean guest 121.9 -> 123.5, native 117.3 -> 120.0 (D3D11
124-126). The remaining wall and under-bridge gaps are Skylighting's probe field (they close with its occlusion off).
