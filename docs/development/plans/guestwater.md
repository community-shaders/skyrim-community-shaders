# guestwater: guest's open water brighter than D3D11 and native

Lead guestwater, 2026-12-03, branch `fix/guest-open-water` from org_integration a6fa50bca. Entry: "Guest's open water is about 4
brighter than D3D11 and native, with or without SSR" in `dclf-open-defects.md`, after ssrgap (decision 400).

## Result: narrowed to Skylighting's probe field, no code change

The gap is real and comes from Skylighting. With its minimum visibilities at 1 (its occlusion off in effect) guest and native
match on the open water and on the low wall. Every other input of the water draw and every pass after it matches.

## Reproduced (`river-match`, Dynamic Cubemaps' SSR off, DLSS as configured)

| run | guest | native Vulkan | D3D11 |
| --- | --- | --- | --- |
| `gw-base` | 129.7 | 124.7 | 126.1 |
| `gw-base2` | 129.1 | 126.2 | |
| `gw-base3` | 129.6 | 125.5 | |
| `gw-slvis` (Skylighting min visibilities 1) | 125.7 | 125.4 | |

wall-low in `gw-slvis`: 107.9 against 108.0 (base runs: guest 102.7-106.7, native 105.6-107.1).

## What was ruled out

Shader-only edits on the stage, upscaling off for the views. Debug terms were drawn in 8-pixel stripes over the water (one term per
stripe, cycling through 8). Terms written into the target without `PreExposure::Encode` compare between modes directly: a raw
constant reads the same in both (`gw-raw2`: 109.6 against 109.8), because the post chain divides by the same pre-exposure.
Encoded debug stripes go through eye adaptation, which drifts run to run by up to 4, so the early encoded views were noisy.

- **Post chain**: the post-water composite writing a constant everywhere gives the same image in both modes (`gw-cconst`, within 1
  everywhere). The composite's depth, distance, transmittance and medium luminance at the water match.
- **Exposure and pre-exposure**: a constant patch the composite writes reads 115.5 against 116.1 (`gw-patch`); the pre-exposure the
  deferred composite, the water and the post-water composite see is the same in each mode.
- **ISWaterBlend**: history off everywhere keeps the gap (`gw-nohist`: 131.4 against 126.8). The history ratio, distance factor and
  coverage match.
- **Local Exposure** off keeps the gap (2.0, one run).
- **Water draw inputs** (raw stripes): material colours (shallow, deep, reflection, sun colour), the sun and depth terms, refraction
  copy, opacity, fresnel, reflection weight, aerial perspective, the global cube, Dynamic Cubemaps' env and reflection cubes, Light
  Limit Fix's specular, shadows and Skylighting's constants (min visibilities, PosOffset, ArrayOrigin, zenith flags; `gw-dbg14`)
  match.

## Where it is

The gap is in the upper water band, y 630-800 of the river shot, where the water reflects the mill (`gw-dbg13`, raw stripes):
Skylighting's specular visibility at the water is higher in guest (raw stripe 130.3 against 127.9, constant 108.9 against 108.4), so
the reflection mixes in more of the sky-visible cube (spec 191.6 against 186.6) and the final water is 7.6 brighter there. Below
y 800 the visibility, the shadows and the reflection match and the final water is within 2. Averaged over three base runs per
mode the guest-minus-native map is +5 to +20 in that band and within 2 below it.

The constants match, so the difference is in the probe SH itself near the mill. skyprobe compared guest's probes with D3D11's
(same zenith cadence, same zenith occluders, SH within the r2 noise); guest against native was not compared, and the sky-direction
occlusion map (not the zenith capture) was not compared at all.

Guest's water ripples land in a different phase each run (water pixel difference between guest runs 14, between native runs 4-7),
but every guest run is 129-131, so the phase is not the cause.

## Next

Compare Skylighting's per-direction occlusion map (`RenderSkyOcclusionMap`'s random-direction captures, not the zenith one) and the
probe SH at the mill, guest against native: does guest's map miss the mill's occluders, or draw them later on some frames? The low
wall's 1-3 has the same cause (it closes in `gw-slvis` too).

## Runs

`C:/Modding/CS-AB/runs`, labels `gw-*`, stage `guestwater` (deleted). Kept: `gw-base`, `gw-base2`, `gw-base3`, `gw-slvis`,
`gw-cconst`, `gw-raw2`, `gw-patch`, `gw-nohist`, `gw-dbg10`, `gw-dbg13`, `gw-dbg14`. The debug shaders and `stripes.py`/`rm.py` are in
the session scratchpad (`guestwater/`).

## Proposed decision-log line

guestwater (2026-12-03): guest's open water, 4 brighter than native and D3D11 with SSR off (129.1-129.7 against 124.7-126.2 over
three runs each), is Skylighting: with its minimum visibilities at 1 guest and native match (125.7 against 125.4; low wall 107.9
against 108.0). The water draw's inputs, its pre-exposure, ISWaterBlend and the post chain match. Skylighting's constants match too,
so it is the probe SH near the mill: guest's specular visibility there is higher and the reflection takes more sky cube. No code
change; next is the sky-direction occlusion map guest against native.
