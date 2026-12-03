# ssrgap: graph water's SSR against D3D11

Lead ssrgap, 2026-12-03, branch `fix/graph-ssr-raymarch` from org_integration cdca5e829. Entry: "Graph-mode water under
structures is darker than D3D11: the water's SSR" in `dclf-open-defects.md`, after skyprobe (decision 397) and ripples (394).

## Cause: DCLF's water mask did not write depth, so SSR rays started at the river bed

The engine draws the water in two passes: the mask (Stencil technique, depth mode 3, test and write), then the surface (mode 1,
test only). Between them, `ISReflectionsRayTracing` reads kMAIN's depth as each water pixel's ray start (AE 107146, ray march
0x1414d54b0). DCLF's mask only tested depth (a4d58a5e6, 2026-11-21): its mask and surface pipelines land a depth step or two
apart, and the surface failed in bands. That commit's note said no pass between the two epochs reads kMAIN's depth; the ray
march does. So in guest and native the march started at the bed below the water. The reflections were stretched, and more
water pixels hit something.

## What was checked

Shader-only debug edits on the stage (not committed; in the session scratchpad `ssrgap/`), upscaling off for the views.

- **Samplers and inputs** (Ghidra, 0x1414d54b0): t0 normals point clamp, t1 kMAIN bilinear clamp, t2 depth 0 point clamp,
  t3 kMAIN_ONLY_ALPHA bilinear clamp, t4 none (CS binds the cube), output kSSR_RAW. The graph's `ssr.raymarch` step matches.
  The blur (0x1414d40b0) reads t0 point clamp, as the graph does.
- **Constants** (bit-encoded into the shot, `bits.py`, `sg-dbg4`): SSRParams (0.4, 0.001, 1, 2.5), DefaultNormal
  (0, 0.978, -0.208) and CameraProj (no jitter) are identical in D3D11 and guest.
- **kMAIN_ONLY_ALPHA** (`sg-dbg2`): rgb 0 and alpha 1 at the water in both modes, so the history term adds nothing there.
- **Hit mask** (raw SSR alpha drawn over the water, `sg-dbg3`): guest's reflections reached further down and solid where D3D11
  showed thickness stripes (under the bridge).
- **Depth** (bit-encoded samples, `sg-dbg5`): at two water pixels D3D11 0.98125 and 0.97192, guest 0.98593 and 0.97733 (farther:
  the bed). Off the water the samples match.

## Change

- `WaterDraw.h`: the mask's depth mode is 3 again; the surface stays 3.
- `Water.hlsl` (DCLF_BINDLESS Stencil only): the mask writes SV_Depth 2.5e-7 behind the water (about four D24 steps; SSR's
  thickness is 1e-3), so the surface passes LESS_EQUAL where the two pipelines disagree. SV_DepthGreaterEqual failed DXIL
  validation on native D3D12 (it needs centroid positions), so it is plain SV_Depth; the mask shader is cheap.

## Results (`river-match`, DLSS as configured)

| | D3D11 | guest before | guest after | native Vulkan after | native D3D12 after |
| --- | --- | --- | --- | --- | --- |
| river water | 124.2, 124.5 | 119.3 | 128.2, 129.1, 131.7 | 124.2, 125.7 | 126.5 |
| water under the bridge | 87.2, 88.4 | 81.2 | 84.9, 86.2, 86.6 | 85.3, 86.6 | 84.2 |
| SSR alpha in the water (debug) | 97.9 | 110.3 | 97.3 | 98.3 | |
| SSR alpha noise (Laplacian sd) | 23.1 | 22.8 | 23.7 | 23.3 | |

skyprobe's native before: river water 120.9, under the bridge 81.6. Water Laplacian stays 17.8-18.9 (D3D11 18.2). No bands in the
shots. Lake Ilinalta (pswx's `clouds-water`, copied in for one run): the dark blotches every graph mode drew are gone in guest
and native Vulkan (`sg-cw`); the d3d11 run of that config crashed 204 frames after world-ready (one run, not chased).

## What is left

Guest's open water is about 4 brighter than D3D11 and native, with SSR off too: guest 131.2, D3D11 126.6, native Vulkan 123.9
(`sg-nossr`). SSR's hit mask now matches in all three modes, so this is outside the ray march; the darker SSR hid it before.
Native matches D3D11. Next: band the water's non-SSR terms (cube reflection, refraction, sun, fog) guest against native.
skyprobe's `sp-nossr` (D3D11 135.8) does not reproduce today (126.6), so compare only runs from one session.

## Runs

`C:/Modding/CS-AB/runs`, labels `sg-*`, stage `ssrgap` (deleted). Kept: `sg-base`, `sg-base2`, `sg-fix1`, `sg-fix2`, `sg-fin`, `sg-nossr`, `sg-dbg3`,
`sg-fdbg3`, `sg-dbg5`, `sg-cw`.

## Proposed decision-log line

ssrgap (2026-12-03): graph water's darker SSR was its ray start: the engine's water mask writes depth and the ray march
starts each water pixel there, but DCLF's mask only tested depth (a4d58a5e6), so rays started at the river bed (water depth
0.981 in D3D11 against 0.986 in guest). The mask writes depth again, 2.5e-7 behind the water so the surface still passes.
SSR alpha 110 -> 97 (D3D11 98), under the bridge guest 81 -> 85-87, native 82 -> 85-87 (D3D11 87-88); Lake Ilinalta's
blotches are gone. Guest open water is left 4 brighter with SSR off too, outside SSR.
