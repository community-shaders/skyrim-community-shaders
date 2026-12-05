# splitrg: oversized render graph and simulation files split

Lead splitrg, 2026-12-04, base 8f0a4e221 (decision 433). Batch 8 (file splits) of the cleanrg survey and its PR-blocker
list. Pure refactor: no behaviour change.

## Rules followed

- Function bodies moved unchanged. The cuts were scripted from line ranges of the HEAD files. A line-multiset check of
  old against new files shows only signatures, namespace braces, forward declarations and top comments missing.
- File-local code stays in anonymous namespaces. Code shared by several of the new files moved to a named `detail`
  namespace declared in one internal header per group, with `using namespace detail;` so lookup is as before. Those
  functions now have external linkage; shared globals are `extern` in the header with one definition.
- Default arguments moved from definitions to the internal-header declarations where a function became shared
  (`CloseWindow`, `FollowMovedImage`, `Rebuild`, `RequestDeclared`).
- Static init: every moved namespace-scope global is constant-initialized, or its initializer reads no other global.
  Function-local statics keep one definition each. Struct member order is unchanged everywhere.
- CMake globs `src/**` (CONFIGURE_DEPENDS); no list edits.

## What moved where

### src/RenderGraph/Engine/Native/NativeDevice.cpp (5626 lines)

- `NativeDeviceInternal.h`: includes (volk order kept), shared types, `NativeState` and its parts, shared declarations.
- `NativeDevice.cpp`: device and queues (BasicRHI device creation, FeatureHook, Streamline, queue lock, DxgiDevice,
  `g_device`), public `Active`/`Device`/`CreateDeviceAndSwapChain`/`AdapterLuid`/`RunOnGraphicsQueue`/`Shutdown`.
- `NativeDeviceResources.cpp`: records and registry, format helpers, texture/staging/buffer creation, first contents,
  moved-image following, `FollowRelocations`.
- `NativeDeviceContext.cpp`: format/feature support, D3D11 context emulation (`Context*`), copies and clears, graph
  waits, annotation, queries, mip programs.
- `NativeDevicePresent.cpp`: labels, swap chain, back buffer, `Present`, `PacePresent`, `EmitCommands`.
- `NativeDeviceInterop.cpp`: `DescribeFacts`/`DescribeResource`, immutable/promoted textures, `Wrap*`, graph texture
  wraps, stream shells, `ImageViews`.
- `NativeDevicePresenter.cpp`: `FrameGen::NativePresenter`.
- `NativeState`: data members grouped into five base structs in the original member order (`NativeStateDevice`,
  `NativeStatePresentation`, `NativeStateHandles`, `NativeStateResources`, `NativeStatePresentStats`), so member names
  and construction/destruction order are unchanged. Methods are out of line in the file of their job (only `Rhi()` stays
  inline); `Immediate` stays in the header.

### src/RenderGraph/FrameAnchors.cpp (3931)

- `FrameAnchorsInternal.h`: constants, anchor table (`kInfo`, now `inline constexpr`), declared-segment table, state
  types, shared helper declarations.
- `FrameAnchors.cpp` (980): tables and keys, `Anchors()`, `Guard()`, publish/rebuild, register, names, `Attach`.
- `FrameAnchorsImports.cpp`: engine texture imports, `Texture`, `EngineTexture`, depth views, `ShareImage`.
- `FrameAnchorsOwner.cpp`: main thread and render owner (`IsRenderOwner`, `ClaimRenderOwnership`, ...).
- `FrameAnchorsStages.cpp`: per-frame stage work: scheduling, recording requests, build keys, taps, submit, `Run`.
- `FrameAnchorsRevision.cpp`: `RevisionRecordings` (Frame/RevisionRecordings.h; its comment now names this file).
- `FrameAnchorsPlace.cpp`: `Stage`, `Place`, `PlaceInStage`, `MayLag`.

### src/RenderGraph/RenderGraphRuntime.cpp (3508)

- `RenderGraphRuntimeInternal.h`: `Impl` definition (declarations only, data members and order unchanged),
  `FaultIsFatal`, the `RecordStreamEventLocked` template.
- `RenderGraphRuntime.cpp` (909): feature negotiation, `CreateOrgRuntime`, `Initialize` and its steps, shutdown,
  accessors.
- `RenderGraphRuntimeSubmit.cpp` (submission hooks, `ComputeSubmitter`, stream order), `...Stream.cpp` (deferred
  epochs, external commands, in-stream queries), `...Timing.cpp` (GPU timestamps, reports), `...Epochs.cpp`
  (`TryExecuteEpoch`/`ExecuteEpoch`, epoch hooks and failures), `...Frame.cpp` (frame pacing, submission thread,
  releases), `...Shaders.cpp` (shader compiler, pipeline registry, reloads), `...Resources.cpp` (describe/wrap).
- `Initialize` (482 lines) is now 71 lines calling private steps in the original order: `DescribeNativeDevice` (24),
  `ResolveGuestDevice` (75), `AdoptGuestDevice` (109), `MakeGraphHost` (82), `InstallHostCallbacks` (34),
  `ConfigureAsyncEpochs` (41), `MakeBuildManager` (28), `Activate` (22), `StartShaderCompiler` (27, DXC only). Statements
  unchanged; each `return disable(...)` still ends Initialize at the same point; `state` is still owned by Initialize.

### src/RenderGraph/Engine/Targets/EngineTargetSet.cpp (2409)

- `EngineTargetSetInternal.h`: records, set state, field templates, constants.
- `EngineTargetSet.cpp` (318): state, engine field accessors, names, queries.
- `EngineTargetShapes.cpp` (formats, descriptions, shape table), `EngineTargetObjects.cpp` (per-version objects,
  tripwire handles, accumulation volumes), `EngineTargetSizes.cpp` (`SizesFor`, `CheckSizes`, INI sizes, `Resize`),
  `EngineTargetDetours.cpp` (create detours, `Install`, `BeginSet`/`EndSet`), `EngineTargetDeclare.cpp` (declare and
  plan targets, `DeclareSet`, `InstallHandles`, `CheckFields`).

### src/RenderGraph/Frame/Revision.cpp (1911)

- `RevisionInternal.h`: slot constants, request/value structs, `PreparedRevision`, coordinator.
- `Revision.cpp` (225): coordinator, `Install`, adoption entry points, stats.
- `RevisionFragments.cpp` (fragment sources and API), `RevisionPrepare.cpp` (lane, inputs, `StartPreparation`,
  `PublishBuffer`/`PublishTexture`), `RevisionAdopt.cpp` (`Adopt` whole, supersede, polling, `ReportStuck`),
  `RevisionMemory.cpp` (sizes, retired graphs).

### src/Simulation/Lane.cpp (2443) and Physics.cpp (1531)

- `LaneInternal.h` (`Simulation::Lane::detail`, `detail::Tail`).
- `Lane.cpp` (468): state, the player's main iteration, lane time, `SyncPoint` (publication glue), public API.
- `LaneSites.cpp` (Main::Update and frame-job call-site hooks, `Install`, `OnDataLoaded`), `LaneTail.cpp` (tail state,
  job hooks, `RunHead`, `Join`, `Tail::Install`), `LaneTailReads.cpp` (read-site tables, code caves, `PatchReads`),
  `LaneWindows.cpp` (gate word, plugin windows), `LaneDiagnostics.cpp` (watch, probes, stats lines).
- `PhysicsInternal.h`; `Physics.cpp` (522: state, world word, ticks, public API), `PhysicsHooks.cpp` (hook structs,
  `Install`, `OnDataLoaded`), `PhysicsProbes.cpp` (thread classes, site table, CS_HAVOK_WATCH, dumps).
- Every per-runtime offset, relocation ID, byte pattern, cave layout, runtime check and install order moved whole.

## Evidence

- Opt (unity) build and link: see the commit and report.
- Every new and changed .cpp compiled alone in `build\NoUnity`: no warnings of their own.
- One native-vulkan+quick smoke run at the end.

## What is left

- `src/Features/Upscaling/NativePresenter.h:10` still says the presenter lives in NativeDevice.cpp (now
  NativeDevicePresenter.cpp); left for lead splitfeat (src/Features is theirs).
- Hot helpers now called across files (`Anchors()`, `Guard()`) can no longer be inlined without LTO.
- Not done here: `Engine/Scaleform/Renderer.cpp` (in the survey's table, not in this task) and the other survey batches.
