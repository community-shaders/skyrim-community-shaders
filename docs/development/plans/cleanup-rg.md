# cleanup-rg: code-quality pass, batches 1-4

Lead cleanup-rg, 2026-12-04, base f373594d2, branch `chore/cleanup-rg`. Source: the cleanrg survey (`_notes/survey-cleanrg.md`,
not in git). Scope: `src/RenderGraph`, `src/Snapshot`, `src/Simulation`, `src/Scheduling`. One commit per batch.

## Batch 1: dead and write-only code

Removed:
- FrameDriver's census: `SegmentCounts`, `frames`, `hosted`, lag buckets, `everPresent`/`absentAfterTotal`, `errorLines`, and
  `NoteHosted`, `NoteScheduled`, `NoteKeyBuild`, `NoteBuildSwitch`, `NoteLaggedWork`, `NoteAbsentTap`, `NoteLateRequest` with
  every caller (Skeleton, ImageSpace `.inl` files, FrameAnchors). FrameAnchors' `inBegin` (only fed `NoteLateRequest`). The
  driver's mutex stays for the log windows and `kindChanges`.
- PostChain's change census (`OnBegin` is `a_frame.post = Read()`); write-only fields in Recipe and Revision.
- GraphResources `ExportForEngine`, `EngineExport`, `Retire`, `KeepFailedExportImage`; `ExportTexture` is file-local.
- Unused: `StagesHoldingValues`, `GpuTimingSource::CompletedFrames`, `PublishedResources::DescribeIndex`,
  `Retirement::StateText`, `ImGuiBasicRHI::IsOwnTexture`, `Declare.h` `FirstFrame` x2, `Transients::Place`/`PositionOf`
  (`On` is file-local). `Texture::DeclaredResolver` stays: ORG's `SelfDeclaringResource` concept calls it.
- `Simulation/PoseBack` (817 lines) with `CS_POSE_BACK` and `CS_POSE_BACK_PROBE`.
- DXVK export null checks that `DxvkExports::Missing()` already guarantees in guest mode (they now test `native`); the "no
  build manager" branches; the second `CopyGroup::JoinAtUpdateEnd` per tick; ChainSteps' overwritten conditional sets; nits.
- Made file-local: `RunTonemapAnchor`, `Tripwire::NativeServicesInstalled`, SideEffects `EveryIteration`/`EveryCapture`;
  `EmitExternalCommands` and `RequestDefinesReload` are private.

Fixed on the way: StealthLights' stats are atomics (AI job threads); `CoveredEffect` is fatal for an effect not in `kEffects`
(was index -1); the TAA jitter has one home, `Snapshot::FrameCamera::Jitter()` (PostChain's copy and `NoteJitter` removed; one
line in `Features/Upscaling.cpp`).

## Batch 2: comments

Plan step tags (cleanup plan A/B, frame revision plan steps, step 9b), round and test names, dates, refs to removed notes and
"as before" are gone from comments in scope. Decision numbers and existing design docs stay as references. FrameDriver/Revision
no longer say revisions adopt only on the main thread; PostChain no longer names `CS_ORG_SEGMENT_POST`. The schedule window's
title goes through `T()` with a `###RenderGraphSchedule` ID.

## Batch 3: switches

Removed with their old paths: `CS_NATIVE_PLACED_BUFFERS` (placement refusals now logged once), `CS_PACING_EXTERNAL_LIMIT`,
`CS_PRESENT_RELEASE`, `CS_SIM_LANE_STEP`, `CS_SIM_LANE_OVERLAP`(+`_DEBUG`), `CS_SIM_PLUGIN_WINDOW` (windows always on while
CBPC/HDT-SMP load), `CS_HAVOK_KEEP_STEP_TIME`, `CS_HAVOK_LEASE`, `CS_HAVOK_SPLIT` (always installed: input set + async with the
automatic queue downgrade; off/observe/queue gone; a hook failure is fatal), `CS_HAVOK_ASYNC_GATE`, `CS_HAVOK_ASYNC_BLOCK`,
`CS_HAVOK_THREADS`, `CS_HAVOK_POOL`, `CS_HAVOK_RAGDOLL_FANOUT` (multithreaded step, pool, fan-out code deleted; PhysicsCost keeps
the lease and `CS_HAVOK_TIMING`).

`CS_ORG_ENGINE_DRAW_TAP` is one polarity (1: dropped engine draws/clears are tap errors); the census tap is
`CS_ORG_ENGINE_CENSUS_TAP` (default on). `CS_SUBMIT_TRACE` goes through Switches. The switch table describes
`CS_ORG_NATIVE_SYNC_PRESENT` and `CS_ORG_PRESENT_COPY_SKIP`; render-graph.md lists `ORG_FRAME_PLACEMENT`. cs-test configs
(physics-parity, havok-paths, pacing-limit) and docs no longer name removed switches.

Kept: `CS_SIM_LANE` / `CS_SIM_LANE_RATE` (cs-test configs set them; now logged when they apply, a bad `CS_SIM_LANE` is fatal),
`CS_SIM_SNAPSHOT=observe` (DCLF, Skin, LLF, GrassCollision readers use `Publication::Observes`), `CS_MOTION_INTERP`
(PresentationClock is another lead's).

## Batch 4: shared helpers

- `RenderGraph/DxgiFormats.h`: `DepthFormatsOf` (image, DSV, SRV, stencil SRV; R16/R24G8/R32/R32G8X24), `HasStencil`,
  `FullMipCount`. Used by GraphResources, NativeDevice, EngineTargetSet (its stencil SRV now follows the format, which also
  covers R32G8X24) and Skeleton. FrameAnchors' typeless test is `DirectX::IsTypeless`.
- `Utils/Align.h` `Util::AlignUp` (any alignment), 9 sites. `Utils/AtomicStats.h` `SteadyNowNs`/`AtomicMax`, 6 files.
- `Utils/Hash.h`: `Util::FibonacciHash`, 4 sites; the truncated FNV offsets (FrameAnchors, Physics, PoseWatch) are now
  `Util::Fnv1a`. Not touched (other leads' code): ORG `ExecutionState.cpp:1010,1072`, `TypedRenderGraphPass.h:83` still use
  `1469598103934665603`.
- `Utils/Runtime.h` `Util::Runtime::Checked()` (Lane, Physics, EngineJobs).
- Main thread: Physics, Lane and GameThread use `FrameAnchors::IsMainThread()` (the lane's caves keep a thread id value).
- `RenderGraph/Engine/CodeCheck.h`: one policy for engine-code checks: fatal at startup naming the port, what and the module
  offset. SideEffects, StealthLights, FaceTint, EngineJobs, CopyGroup, Lane (sites, tail call sites, SetFrameDelta, the
  texture transform flip, read counts) and native pacing use it. Lane no longer falls back to lockstep or "not overlapped",
  async no longer acts as queue on a byte mismatch.
- Log-once: two `std::atomic<bool>` gates use `Util::OnceFlag`.

## Deferred

- `CameraView::worldToCam` (FrameCamera is another lead's).
- One `Mode.h`: M-L (167 call sites), not done.
- Log-once: about 29 render-thread `std::exchange(x, true)` gates and the three local `LogOnce` helpers (NativeDevice,
  EngineTextures, DxvkImageImport) stay; they differ in caps and messages.
- ImageSpace's foreign-hook check keeps a family on the engine path when another mod hooks it (decision 4). The new policy
  ("no engine-path fallbacks") would make that fatal; it is a runtime check in ImageSpace (batch 7 area), left for a decision.
- NativePost `FollowJumps`/`InModule` duplicate DCLF HookSites; AnchorPasses' `rhi::Format` depth table; `RenderGraphRuntime`
  Impl's ~15 copied DXVK PFNs; EngineZones' runtime check; Features comments naming `CS_HAVOK_SPLIT` (GrassCollision).
- Survey batches 5-10.
