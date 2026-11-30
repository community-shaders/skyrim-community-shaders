# pp-fx: Post Processing fusions, Effects11 adaptation publish, TAA history format (sync 18)

Lead pp-fx, branch port/pp-fx, based on org_integration 6ce57542e. Triage chunks C7 and C9, and the #3257 check.

## Per upstream PR

### #3199 (15be229eb): fused Composite + Color Grading, and Composite + output conversion (C9, user decision D4)

Ported both fusions to the graph chain (`ORGPostProcessing.cpp`, `ORG/ORGComposite.cpp`, `ORG/ORGColorGrading.cpp`,
`ORGPostEffect.h`) and gave the shared shader ORG bindings.

- `ORGPostChain::Fusion` (None, Graded, Converted) is decided in `BeforeTonemap` from the chain order, as
  `PostProcessing::PreProcess` decides it. It needs linear lighting (Composite's own output is RGBA32F there) and Composite in
  the chain.
  - Graded: Color Grading in the chain and `skipLUT` off. Color Grading moves to just before Composite in the build order. It
    bakes its LUT, draws its curve preview, and publishes the LUT (`ImageOf` its 3D twin) and its `ColorCB` latch region
    (`Published::kColorGradingLUT`, `kColorGradingConstants`). It draws no image. Composite builds the `COMPOSITE_APPLY_LUT`
    program and writes an RGBA16F image, the grading's format.
  - Converted: no grading and nothing after Composite. Composite builds `COMPOSITE_CONVERT_OUTPUT` and writes kMAIN in its
    format, with `OutputConversion(false, true)` in its own latch region. The chain's "main" output copy is dropped. In guest
    mode kMAIN_COPY gets kMAIN with an identity copy, as PreProcess's second `CopyToRenderTarget`.
  - The fusion is in the observed chain key (`ChainSeen::fusion`, and its word), so it builds with the next revision.
- Shaders (`composite.ps.hlsl`, `ColorGrading/Apply.hlsli`, `colorgrading.hlsl`):
  - The fused entries follow Composite's resource list in the push block: `TexLUT` and the `ColorGradingFrame` latch, or the
    `Conversion` latch. The grading under ORG samples with Composite's `LinearSampler` (the same linear clamp as Color Grading's
    sampler), so the lens permutation fits: 29 + 3 = 32 words, the limit.
  - The conversion constants use the `ORG_GLOBAL_LATCH` macros, so the FXC cbuffer is unchanged.
  - The removed `#error`s said the fusions were D3D11 only.
  - The fused grading now skips neutral stages as `PSColorGrading` does (#3185): `NeutralGradingControls`, `GradeInput` and
    `GradeOutput` moved into Apply.hlsli and both shaders use them. Before this, the fused shader always ran the cinematic,
    pow and tint/fade math, which is not exactly identity. This also changes D3D11's fused image, to the unfused one.
- `CS_PP_FUSION=0` (`cs.pp_fusion=false`; SwitchRegistry, render-graph.md, switches.json regenerated) keeps the separate
  passes, for the A/B. `tools/cs-test/configs/pp-fusion.toml` shoots Dragonsreach held still with grading on (Graded), with
  Skip LUT (no fusion) and with grading off (Converted).

### #3181 (1bd3f69cd): Effects11 adaptation published to the engine (C7)

- `ImageSpace::AdaptedLuminanceTargets()` (ImageSpace.h; body in ImageSpace.cpp next to `AdaptedLuminanceIds`, helpers in
  ChainSteps.inl next to `AdaptedLuminanceIdOf`): the adapted pair's twins, their format, and the engine target this frame's
  parity stands in for. That is the only ImageSpace.cpp change: a new entry of mine, no other line touched.
- `ORGFxRuntime`: after the post pass, the plan draws `Effects11/CopyPS.hlsl` with `BROADCAST_FIRST_TEXEL` from `Adaptation`
  into both twins of the pair. Without the adaptation it draws a new `NEUTRAL_LUMINANCE` variant (1.0), as upstream's clear.
  The pair's twins are registered in the FX client, and the pair's format is in the shape key.
- When the held plan publishes, `PrepareFrame` re-points the engine's luminance history (513464 / 391302) to the target the
  frame's parity stands in for, with the fields upstream sets. DCLF's character light finds the pair through it
  (`AdaptedLuminanceOf`).
- No downsample-walk replay and no #3225 guard: the pair is CS's own.
- Found while testing: on D3D11 the merged `EffectManager::CreateCopyShaders` compiled the broadcast variant without the
  include handler (ORG's CopyPS.hlsl includes `Common/OrgResources.hlsli`), so it always logged "Failed to create broadcast
  pixel shader" and published a neutral 1.0. Fixed (commit 76d09d127).

### #3257 (03f777158): TAA history in float targets

Mirrored. `kTEMPORAL_AA_ACCUMULATION_1/2` are back in `kLDRTargets` as upstream has them, so graph modes plan them RGBA16F
in `PostPostLoad`, and `ImageSpace::TAAHistory0/1` (made like kTEMPORAL_AA_ACCUMULATION_1) take that format. The D3D11
upgrade reads the same array. Graph modes plan these unconditionally, as the other LDR targets: about +66 MB at 4K
(2 x 3840 x 2160 x 4 more bytes), also with HDR off.

## Decisions

1. Fusion in the chain order: Color Grading moves before Composite when Graded, so its gated LUT bake is recorded before the
   fused draw reads the LUT (the chain records passes in build order). It publishes the LUT and its constants region.
2. Converted writes kMAIN directly and drops the "main" output copy, since that is the pass the fusion saves on the graph
   (D3D11 keeps a direct CopyResource there). Guest's kMAIN_COPY gets kMAIN with an identity copy, as PreProcess.
3. The fused grading reuses Composite's linear-clamp sampler under ORG, so the Physical Lens permutation fits the 32-word push
   block exactly (29 + LUT + latch).
4. The fused shader got the standalone pass's neutral-stage skips (#3185) on both paths, so fused equals unfused on D3D11 too.
5. `skipLUT` is read live in BeforeTonemap's observed key, as the tonemapper is. A toggle builds at the next revision; the one or
   two frames before it run the old build.
6. #3181: write both parities of the pair (the HDR effect does not run while Effects11 owns the tonemap, so neither holds
   anything else) and re-point the luminance history at this frame's parity, as upstream re-points it.
7. #3257: mirrored by putting the TAA accumulation targets back in `kLDRTargets`. Graph modes plan them always (formats are fixed
   for the session), so TAAHistory0/1 are RGBA16F also with HDR off. That is about +66 MB at 4K (2 x 3840 x 2160 x 4 bytes) and a
   finer SDR TAA history than D3D11's 8-bit one. The unbacked-target log line now prints the format: "(format 10)".

## Runs

Stage pp-fx (Opt, this branch). All in the shared lab, background.

| Run | Result |
| --- | --- |
| native-vulkan+quick (warm, final) | passed; chain log "color-grading, composite (composite grades)"; image as d3d11 |
| guest+quick, native-d3d12+quick (warm) | passed; mean lightness 63.1 / 63.4 against d3d11's 62.5 and native-vulkan's 62.6 |
| d3d11+quick | passed |
| native-vulkan+pp-fusion: fuse, nofuse (`cs.pp_fusion=false`), fuse2 | passed. Both fused variants build ("composite converts into kMAIN" for grading off). Shots compared below |
| native-d3d12+pp-fusion, guest+pp-fusion | passed (Graded and Converted programs build under DXC for D3D12 and guest) |
| native-vulkan+perf-quick, fuse and nofuse, `CS_GPU_EVENT_TIMERS` | post stage 0.728 ms fused, 0.750 ms unfused (RX 6600, 1080p, one sample each): about 0.02 ms saved |
| d3d11+effects11 with a test preset | passed; the broadcast shader now builds |
| native-vulkan+effects11 | FX11 cannot create effects in native mode (the tripwire device has no CreateClassLinkage), so no preset runs there; not a graph issue |
| guest+effects11 (twice) | the FX chain built with "its adaptation goes into ImageSpace's adapted pair", then the game stayed in the main menu until the 420 s timeout (60 fps, not hung). Cause not found; no earlier guest+effects11 run exists to compare |
| native-vulkan+cadence-still, list-switches | used for the schema and the first A/B attempt |

Fusion image check. The lab gives no bit-exact A/B: two runs of the same build and settings differ (grain, TAA, exposure;
mean channel difference 1.6 to 1.8 in Dragonsreach held still). Within that floor:
- Graded: fuse2 against nofuse, mean 1.03, signed mean (-0.03, -0.05, -0.07). Fuse against fuse2 (same settings): mean 1.76.
- Converted: fuse2 against nofuse, mean 1.70, signed (0.73, 0.65, 0.55). Skip LUT, unfused in both runs: mean 1.61, signed
  (1.00, 1.05, 0.97).
So the fused images differ from the separate passes no more than two identical runs do, with no bias. The math is the same
(fp32 intermediate in both, the same neutral skips), so the only possible difference is compiler contraction across the old
pass boundary.

Effects11 test preset: no plain-text preset is installed (Picta Aurbis' and Silent Horizons' .fx files are encrypted, which the
graph cannot parse). A minimal preset (enbadaptation.fx averaging luminance with a 5% blend, enbeffect.fx exposing by it) was
written to the stage only, from the session scratchpad.

## Open items

- guest+effects11 stays in the main menu (above). Next: run it on a build without 56c2f62b7, or with the publish skipped, to see
  whether the luminance-history re-point is involved.
- Effects11 presets cannot run in native modes (FX11 needs CreateClassLinkage). Pre-existing.
- Pre-existing: turning Color Grading back on mid-session re-imports its curve ramp outside a revision start, which is fatal
  ("the import cs.d3d11.PostProcessing::ColorGrading::CurveRamp took a new texture ... outside the frame's adoption point"),
  with or without fusion. pp-fusion.toml turns grading off last to avoid it.
- Pre-existing: cadence-still's Dragonsreach shot shows an empty world (the free camera stays at the exterior position).
- The fusion GPU saving is small at 1080p on the RX 6600 (about 0.02 ms, one sample).
- A tracked junk file `ersmatthsourcereposSARPexternal_refscs-org-dxvk` (git branch output) sits at the repo root of
  org_integration.

## Proposed decision-log line

pp-fx (sync 18): the graph chain fuses Post Processing's Composite with Color Grading's LUT, or with the output conversion into
kMAIN when grading is off (#3199, D4); Color Grading then builds first and only bakes its LUT, and `cs.pp_fusion=false` keeps the
separate passes. The fused grading skips neutral stages as the standalone pass does, on both paths. Effects11's graph chain
publishes its adaptation (or a neutral 1.0) into both parities of ImageSpace's adapted pair and re-points the engine's
luminance history (#3181); D3D11's broadcast shader compile was fixed on the way. TAA history is RGBA16F in graph modes
(#3257, about +66 MB at 4K, also with HDR off).
