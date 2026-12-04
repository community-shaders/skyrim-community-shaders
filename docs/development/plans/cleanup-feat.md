# cleanup-feat: code-quality pass over features and top-level src (2026-12-04)

Lead `cleanup-feat`, branch `chore/cleanup-feat` from `f373594d2`. Source: `_notes/survey-cleanfeat.md` (outside git).
The work covers batches A, G, C, H and B. D (shared D3D11/native plans), E (diagnostics compile-out) and F (one switch
reader) are not part of it. VR is dropped on this branch, so the D3D11 halves will be deleted later, and no shared plans
were built for them.

## Commits

- `83db4ff6a` A: dead code and conventions.
  - [FGTEST] logs only in test runs (`Testing::Configured()`). cs-test still parses those lines.
  - FSR-FG's present queue depth is one constant, `kFsrPresentQueueDepth`. `CS_FSRFG_QDEPTH` was overwritten by
    `BeforePresent` on every present, so the switch is gone.
  - Removed functions that nothing calls, four PhysicalLens headers that nothing includes (Aperture, Diffraction,
    GhostDiffraction, Microstructure), `gpu_noise_lib.hlsl`, the unused `Phase::` functions, the shader defines nothing sets,
    the `#if 0` in HDROutputCS, and PostProcessing's `DrawBeforeUpscaling` path.
  - `Util::Button` everywhere and names for the unnamed D3D11 resources. `Util::SetResourceNameIfUnnamed` replaces two raw
    GUID writes.
  - The auto exposure histogram moved into the Debug section.
- `f3790baf9` G: removed `CS_REFLEX_RENDER_SIM`, `CS_REFLEX_PRESENT_ON_SUBMIT`, `CS_REFLEX_SLEEP`, `CS_PP_FUSION`,
  `CS_ORG_SSGI_DEBUG` and `CS_ORG_VIEW_ATMOSPHERE_DEBUG`, with their registry rows, switches.json rows and docs. The
  `pp-fusion` config now compares against d3d11.
- `fa69e82b6` H: over-defensive code.
  - Streamline and DXVKInterop no longer wrap calls in SEH, so an access violation crashes with a dump. The VkResult checks,
    the ring quarantine and its recovery stay.
  - PostProcessing, DoF and Physical Glare fail target creation once and stay off. They used to retry every 5 seconds.
  - GrassOptimizations and HiZPyramid let creation failures throw. They used to catch them and log every frame.
  - ViewAtmosphere compiles its volume shaders once per shader cache.
- `9ae9399de` C: helpers shared by the ORG ports.
  - `PublishedResources::Publish` is fatal by itself.
  - `RenderGraph::MakeLatch` (Fatal.h).
  - `AnchorPasses::Builder::TakeOrFatal`.
  - `FrameAnchors::RevisionOf`, `FrameAnchors::EngineDepthOf` and `FrameAnchors::ImportDepthView`.
  - `Util::DivideRoundUp`.
  - `RunGate::Current` in the features.
  - The dead RunGate and latch null checks are gone.
  - The `src/RenderGraph` edits only add functions, except that Publish now returns void. The director allowed this.
- `69baf32ee` B: comments describe the code as it is now.
  - Removed: "B2's interim", "(decision 6a)", "(Q4)", the step numbers, pointers to plan docs, and lead labels in the
    switch registry descriptions.
  - Upscaling's measurement narratives now state the reason for the current behaviour.
  - Stale names fixed (NvPerfTrace.h, CS_ORG_UPSCALING).

## Deferred

- Switches left whole because readers outside this scope still read them:
  - `CS_PACING_EXTERNAL_LIMIT`: RenderThread.cpp, cleanup-rg's area.
  - `CS_NATIVE_D3D11`: Native.cpp and DCLF's Capture.cpp.
  - `CS_ORG_FOG_DEBUG`: DCLF's fog integration. The permission classifier blocked the DCLF edit.
- Not done from C:
  - The duplicated "latch the directional shadow light" block (5 copies).
  - Replacing single-dispatch custom passes with `AnchorPasses::Dispatch`.
  - Hand-built `PassDesc` to `Builder::Add`.
  - The builder-failure sites in PostProcessing's own effect builder, Effects11 and Volumetric Lighting, which have their
    own failure contracts.
- Not done from B: the measurement narratives in Streamline.cpp and PerformanceOverlay.cpp. They sit next to
  presentation-interpolation's area.
- Possible visual defect, not chased: DoF's focus algorithm differs by path. D3D11 uses `TexPreviousFocus`. ORG uses
  `OrgResetFocus` with `RWFocus` (dof.cs.hlsl 198-209 and 404-407; DoF.cpp:829 against ORGDoF.cpp:384).
- `Utils/D3D.h` is in the PCH, so `DivideRoundUp` and `SetResourceNameIfUnnamed` there make every change to them a full
  rebuild. A smaller header would avoid that.

## Evidence

Build: `build\Opt` through lab-build, Dev-Fast preset (optimized, no Aftermath or Tracy), links clean at `9078d9219`. Stage
`cleanup-feat`. The shader edits (Extended Materials' parallax core, Physical Sky's Common.hlsli and others) make the first load
compile for about 330 s. Quick runs need a warm cache: two guest+boot runs warmed it (the first run's copy was "not kept").

| Run | Result | Shots |
|---|---|---|
| `1204-130933-cleanup-feat-guest-quick-cleanfeat` | passed | start: normal |
| `1204-131143-cleanup-feat-native-vulkan-quick-cleanfeat` | passed | start: normal |
| `1204-131222-cleanup-feat-native-d3d12-quick-cleanfeat` | passed | start: normal |
| `1204-131517-cleanup-feat-native-vulkan-pp-dof-cleanfeat` | passed | dof-off sharp, dof-on and dof-wide blur |
| `1204-131614-cleanup-feat-guest-upscalers-cleanfeat` | passed | dlss, fsr, taa and xess all normal |

The logs' error lines match cleanup-rg's runs on the same base, with no new kinds. The Streamline load line now reads "Reflex
and PCL loaded, and DLSS-G".

`1204-131828-cleanup-feat-guest-fg-cleanfeat` (guest+fg, FSR-FG) passed and its shots look normal. Once FSR-FG is switched
on, the [FGTEST] lines read about 106 rendered and 196-200 FSR-FG presents a second, x2. One `slEvaluateFeature ... (result
38)` appears at the switch frame: the frame is presented without generation, and later frames generate. No guest+fg run on the
base was available to compare. DLSS-G was not run (it needs the foreground).
