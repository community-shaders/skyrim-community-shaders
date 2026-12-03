# skyprobe: graph-mode covered areas against D3D11

Lead skyprobe, 2026-12-03, branch `fix/graph-skylighting-probes` from org_integration 04f4db74f. Entry: "Graph-mode covered areas
differ a little from D3D11 (guest and native alike)" in `dclf-open-defects.md`, after watergap2, skyconst and ripples.

## Result: Skylighting's probes match; no code change

Guest's Skylighting matches D3D11 in every part the entry named. The remaining gaps come from other places (section 3).

## 1. Skylighting compared, guest against D3D11

Shader-only edits on the stage, plus one temporary log line in `RenderSkyOcclusionMap`. Upscaling was off for the debug views. The
instrumentation was not committed.

- **Cadence** (log every 300 sky map renders): both modes take the zenith capture on 1 frame in 7 (D3D11 214 of 1500, guest 299
  of 2100). Guest's map is drawn by DCLF (`dclf` 2062 of 2100, 38 held frames at load). D3D11 has no DCLF: the engine draws the
  map. `ZenithValid` is set in both modes.
- **Occlusion map contents**: the zenith capture (straight down, 4096 units, the same occluder rule as the sky map), drawn as an
  overlay by the composite (`sp-zen`), is the same object set and depth in both modes. Mean absolute difference 2.0 of 255, 0.2%
  of pixels above 20 (one railing). So DCLF's occluder selection (BSX flags, radius over 32, grid floor, alpha test) and its depth
  match the engine's draw.
- **Probe SH** (composite view of L0, |L1| and up-facing visibility from `SampleNoBias`, `sp-sh`): wall-low 59/110/105 against
  59/109/104, ground 59/108/106 against 62/109/109, trunk 37/78/78 against 42/88/87. The differences are within what repeated debug
  runs give (up to about 5 either way; the r2 sky directions start from a random seed every run).
- **Sampling in Lighting.hlsl** (deferred pass output replaced): the probe-grid position of every pixel
  (`positionMS - PosOffset` over the cell size) is the same in both modes. Zenith coverage flags, the trilinear and the
  tangent-weighted samples match within the same noise (`sp-grid`, `sp-lcov`). Turning off the roof check in D3D11's water changes
  nothing (`sp-wnocov`, water under the bridge 88.2).

## 2. Two of the three region gaps are D3D11 noise

`under-bridge` and `under-roof` (river-east) sit behind the wind-blown oak leaves near the camera. D3D11's leaves land in a
different pose each run; guest's land the same way every run. Means over the plain `river-match` runs so far (`wg2-m`,
`wg2-m2`, `sc-final`, `rp-fix1`, `sp-base*`):

| region | D3D11 (6 runs) | guest (6 runs) | native Vulkan (5 runs) |
| --- | --- | --- | --- |
| under-bridge | 104.1-118.0 | 111.6-112.9 | 109.0-112.1 |
| under-roof | 59.9-65.8 | 63.1-67.6 | 64.4-66.4 |

Within-mode standard deviation over river-east (`stable.py`, three runs each): D3D11 9.4, guest 2.9. Neither gap is real.

## 3. What is left

Three runs each (`sp-base`, `sp-base2`, `sp-base3`), native one run:

| region | D3D11 | guest | native Vulkan |
| --- | --- | --- | --- |
| river water | 124.9-126.5 | 119.3-122.8 | 120.9 |
| wall-low | 102.5-103.9 | 104.8-107.2 | 106.2 |
| river-east water near | 89.5-91.7 | 89.1-90.3 | 90.3 |
| river-east water under the bridge | 87.0-87.4 | 81.3-81.5 | 81.6 |

- **Water under the bridge, 6 darker, and river water, 3-5 darker: the water's SSR.** With Dynamic Cubemaps' water SSR off
  (`sp-nossr`) under the bridge is 91.6 against 90.4 and water near 94.6 against 94.7. Without SSR, guest's open river water is
  *brighter* (140.1 against 135.8), so the SSR term pulls guest's water down more than D3D11's. This agrees with ripples'
  `rp-dbg11` (raw SSR noisier and its alpha higher in guest, with the same inputs). Suspects: the graph's `ssr.raymarch` step
  (`WorldSteps.inl`): its sampler modes (s0 and s2 left at the default, s1 and s3 bilinear clamp) against the engine's binds, and
  what kMAIN and kMAIN_ONLY_ALPHA hold when it runs. Next: a band view of `ISReflectionsRayTracing`'s output (alpha, hit colour)
  and the engine's sampler states for that pass (Ghidra, or a D3D11 bind log), then mirror them.
- **wall-low, 1.4-3.3 brighter** (ground in sun +1.8 in the burst means too). With SSR off it is 1.3. Small and partly global;
  not traced. Skylighting is ruled out (section 1); IBL off does not change it (`sp-noibl`: 102.9 against 106.3).

## Runs

`C:/Modding/CS-AB/runs`, labels `sp-*`, stage `skyprobe` (deleted). Kept: `sp-zen` (zenith overlays), `sp-sh` (probe SH view),
`sp-base`, `sp-base2`, `sp-base3` (d3d11, guest; native-vulkan `sp-base`), `sp-nossr`. Debug shaders and scripts (`diffmap.py`,
`burstdiff.py`, `stable.py`, `chan.py`) are in the session scratchpad (`skyprobe/`).

## Proposed decision-log line

skyprobe (2026-12-03): guest's Skylighting matches D3D11's on `river-match`: same zenith cadence (1 in 7), the same occluders
and depth in the zenith capture, and the same probe SH and sampling positions within run noise. The under-bridge and under-roof
gaps were D3D11's wind-blown foliage (104-118 over 6 runs; guest 112-113). The real remaining gap is the water's SSR (under the
bridge 87 against 81 closes to 92 against 90 with SSR off); the wall's 1-3 is untraced. No code change.
