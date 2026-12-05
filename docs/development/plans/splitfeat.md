# splitfeat: feature file splits (survey-cleanfeat batch I)

Pure refactor on base 8f0a4e221. Bodies were moved unchanged and run in the same order. Long functions were cut into
named steps that the original function calls in its old order. Shared file-scope helpers went into internal headers in
named `*Detail` namespaces. Code used by one file stays in an anonymous namespace (or `static`). Sources are globbed, so
CMake needed no edits. None of these directories is in a unity batch (`SC_UNITY_DIRS` is DrawcallLimitFix and
RenderGraph), so the Opt build already compiles every changed file on its own.

## What moved where

### Upscaling/Streamline.cpp (2742 -> 662)
- `Streamline.cpp`: log callback, preload and init, hardware probes, device setup, render-frame tokens.
- `StreamlineReflex.cpp`: sim frame ids, Reflex report and update, render sleep, PCL markers, present markers.
- `StreamlineUpscalers.cpp`: constants, `cs_EvaluateFeatureAsPass`, `cs_ClassifyEvaluation`, DLSS/XeSS/FSR evaluate.
- `StreamlineInterop.cpp`: guarded `cs_` calls, image wrapping, views, barrier, present tags, `cs_EvaluateFeatureCore`
  (ring path, interop view set 1).
- `StreamlineFrameGen.cpp`: load reconcile, swap chain teardown, DLSS-G and FSR-FG inputs, modes and options,
  `TagDLSSGResources` (interop view set 2), tag clear/ensure, load getters.
- `StreamlineInternal.h`: sl includes, `StreamlineDetail` (shared `g_sl` state, load flags, `cs_SetOptions`, cross-file
  helper declarations).

### Upscaling.cpp (2225 -> 1533)
- `Upscaling/UpscalingPacing.cpp`: Reflex choice, refresh rate, frame-rate divisor, present mode, target and limiter
  rates, `PresentWithFrameGeneration`, `GetRefreshRate`.
- `Upscaling/UpscalingTestHooks.cpp`: upscale/frame-gen test requests, plus `ApplyTestRequests` and
  `LogFrameGenTestStats` cut out of `BeginRenderFrame`.
- `Upscaling/UpscalingWindowState.cpp`: minimized/unusable window state and its notifications.
- `Upscaling/UpscalingFrameGenInputs.cpp`: hudless selection and copy, `PrepareFrameGeneration`.

### PhysicalSky
- `PhysicalSky.cpp` (2963 -> 1586): UI moved to `PhysicalSky/PhysicalSkyUI.cpp` (DrawSettings, General/Celestials/
  Atmosphere tabs, aerosol picker, DrawDebugSection) and `PhysicalSky/PhysicalSkyCloudsUI.cpp` (Clouds and Weather
  Effects tabs, cloud presets). Shared helpers in `PhysicalSky/PhysicalSkyInternal.h`. The scene settings catalog output
  is byte-identical (its body scan covers all of src).
- `PhysicalSky/VolumetricClouds.cpp` (2215 -> 1210): `RenderVolumetricClouds` (951 lines) moved to
  `VolumetricCloudsRender.cpp` and cut into 16 steps (Begin, ResolveFrame, FillConstants, BindInputs, AmbientSH,
  BindLocalInputs, ShadowVolume, MainBounds, AmbientTransport, MainTrace with VoxelTrace/UpperTrace, CompositeLightning,
  Cubemap, CommitHistory, Unbind). Values passed between steps live in `PhysicalSky::VolumetricCloudRenderState`.
  Shared helpers in `VolumetricCloudsInternal.h`.
- `PhysicalSky/ORGVolumetricClouds.cpp` (1606 -> 778): `Impl::Make` (470 lines) moved to `ORGVolumetricCloudsPasses.cpp`
  as a file-local `CloudPassBuilder` with one member per pass group, declared in the same order. `Stage` (274 lines) cut
  into nine steps in place. Shared code and `Impl` in `ORGVolumetricCloudsInternal.h`.

### LightLimitFix.cpp (2635 -> 1285)
- `LightLimitFix/LocalShadows.cpp`: shadow mask assignment, caster finding, scheduling, tracking, copy, DCLF shadow-view
  follow, and the shadow-caster/first-person/UpdateCamera hooks.
- `LightLimitFix/ParticleLights.cpp`: particle light config store, queueing, checks, buffer fill, `BSGeometry_Destroy`.
- `LightLimitFix/LightLimitFixInternal.h`: presentation-blend helpers used by both lights and shadows (`LLFDetail`).

### PostProcessing
- `DoF::Draw` (364 lines): nine steps (UpdateFocus, CalculateCoC, Downsample, GatherReduce, CoCTiles, Gather,
  GatherPostfilter, Combiner, PostSmoothing). Shared locals in `DoF::DrawPass`.
- `PhysicalLens::SetupResources` (300 lines): GhostWave, Diffraction, GhostTracing, GhostTargets, PipelineStates steps.

## Not done
- Effects11 and RemoteControl: the survey lists no batch I item there, and they have no function over 250 lines. Files
  over 1.5k remain (FxParser 2401, ORGFxRuntime 2074, Effects11Editor 1823, GpuCountersTrace 1687, Effects11 1681).
- Merging Streamline's two interop view-set copies into one RAII `InteropViewSet` (a behaviour-level dedup, left for a
  cleanup batch).
- Other batch I functions outside this scope (CSEditor RenderUI, Testing RegisterGeneric, ShaderCache, RenderDoc,
  ExponentialHeightFog, PhysicalSky::Reset at 275, SetupVolumetricResources at 373).
