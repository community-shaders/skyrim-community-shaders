# OpenRenderGraph on DXVK

Community Shaders can run GPU work through [OpenRenderGraph](https://github.com/panthuncia/OpenRenderGraph)
(ORG) on the same Vulkan device that DXVK uses to translate the game's D3D11. Light Limit Fix's clustered
light culling is the first feature that does this. Its D3D11 path stays in place as the fallback.

## Runtime shape

-   **One device.** `RenderGraphRuntime` (`src/RenderGraph/`) has BasicRHI *adopt* DXVK's `VkDevice`
    (`rhi::vulkan::AdoptVulkanDevice`). There is no second device, no shared handles and no cross-API
    fences.
-   **Device features.** Before the game creates its device, `DxvkLoader` calls
    `dxvkRequestDeviceFeatures` to ask for what BasicRHI needs beyond DXVK's own set:
    `vulkanMemoryModelDeviceScope` (DXC's atomics use Device scope, and DXVK enables
    `vulkanMemoryModel`), `deviceGeneratedCommands` (DCLF), and the descriptor models' features below.
    These are enabled on the `VkDevice` only; DXVK's own code keeps the feature set it would have chosen.
-   **Descriptor buffers, negotiated.** BasicRHI records into DXVK's own command buffers, so the two must
    bind descriptors the same way (see "One descriptor model" below). The graph runs on descriptor
    buffers alone, with heaps emulated by BasicRHI's lowering. It never asks for `VK_EXT_descriptor_heap`,
    which on NVIDIA rendered DLSS black and needed workarounds beside DXVK.
    -   **The callback.** `DxvkLoader` registers `dxvkSetBindingModelCallback`. During device creation DXVK
        calls `NegotiateBindingModel` (`RenderGraphRuntime.cpp`) with the physical device and its own
        choice. The callback answers with the descriptor-buffer bit of `rhi::vulkan::EvaluateBindingModels`
        (BasicRHI's limit checks, with DXVK's 2048-sampler pool and descriptor buffers counted in; every
        check is logged under `[ORG]`).
    -   **DXVK's answer.** DXVK switches to descriptor buffers wherever the device has them with mutable
        descriptors, a model the user forced on included (with a warning).
    -   **fmask.** On amdvlk with fmask (RDNA2 and older), where DXVK's policy keeps legacy sets for fmask
        alone, DXVK takes descriptor buffers for the graph too, warning that fmask is off. Neither Skyrim
        runtime has an MSAA setting (1.5.97 and 1.6.1170 have only `bUseTAA:Display`), so the game creates
        no MSAA targets and loses nothing.
    -   **Legacy sets kept.** Pascal and most Intel keep legacy sets, and the graph is off there.
        `dxvk.enableDescriptorBuffer = False` turns it off too.
    -   **The grant.** DXVK then grants `descriptorBuffer` + `mutableDescriptorType`, and `Initialize` logs
        the model or disables the graph with the reason (RenderDoc's capture config forces legacy sets).
-   **Persistent graphs.** An `org::GraphHost` drives a graph per epoch (segment) in persistent mode: each is compiled
    once and each frame runs prepare + record + submit. A resize or a pass-set change rebuilds only the epochs whose
    graph conditions changed (`RequestRebuild(epoch)`), with no device wait. Embedding ORG is described in
    `extern/OpenRenderGraph/docs/persistent-epochs.md`.
-   **Epoch.** `RenderGraphRuntime::ExecuteEpoch` runs the graph once, on the thread that drives the
    D3D11 immediate context (LLF calls it from `UpdateLights`). CPU data for a frame, such as the light
    list, is uploaded by the graph's own `BUFFER_UPLOAD` path inside the epoch.
-   **Frames in flight.** `GraphHost::Desc::framesInFlight` is game frames: whole frames of the epoch order
    (4, `kGameFramesInFlight`). Each run of an epoch (a submission) takes a run lease of the host's
    (`org::RunRef`, ORG's persistent-epochs.md, "Run leases"). The lease holds what the run uses beyond its recording:
    its upload lists, its frame arena regions (every `LatchBlock`), its statistics range and its upload pages. It retires
    once the run's GPU work is done, and lease indices are reused, so memory follows the runs in flight. Nothing waits
    for a run of the same frame. The only waits are frame pacing (the synchronous path's run of `framesInFlight` frames
    back) and a revision-driven epoch's published copy (DCLF's epochs: `framesInFlight` copies of each recording, a
    submission waiting only for a copy whose last run a Present sealed).

## Ordering against D3D11

### In-stream epochs (the default)

With DXVK's external commands (`dxvkEmitExternalCommands`), the async epochs are external epochs
(`GraphHost::SetExternalEpochs`). Their graphics work runs inside DXVK's own command list, and only a
wait on another queue splits that list:

1.  At the epoch's point, `ExecuteEpoch` commits the ticket (`SubmitEpoch`) on the render thread. ORG's submission thread
    finishes it (admission, upload lists, handoffs, ledger commits, the compute queue's batches); the graphics batches come back
    as an `ExternalEpochExecution` of ordered segments, handed out at the commit and filled in on that thread (2026-11-25).
2.  `Impl::EmitEpoch` puts one deferred command in DXVK's stream (`dxvkEmitDeferredExternalCommands`) at the epoch's place.
    DXVK's CS thread runs `RecordDeferredEpoch` there: it waits until the execution is finished
    (`ExternalEpochExecution::WaitFinished`; the submission thread is normally done long before), then records each segment as
    an external command whose waits and signals go on the DXVK submission it lands in. The segment's callback executes its
    secondaries into DXVK's command buffer (`ExternalEpochExecution::Execute`).
3.  A segment marked `split` starts a new DXVK command list (the recorder's split, on the CS thread): one of its waits is for
    compute work that waits for an earlier segment.
4.  After the segments, the stream waits for the epoch's compute and copy work (the epoch's exit values) as a wait-only external
    command, in a new list when the execution's `exitSplit` says so.
5.  DXVK's images are imported at the layout DXVK reports for them (`DxvkImageImport`), which is their home: the runtime opts in
    to `DXVK_ORG_INTEROP_RESTING_LAYOUTS`, so DXVK no longer pins them to GENERAL, and the graph uses real layouts on them. With
    external home states, every epoch returns them to that layout on the graphics queue, where DXVK uses them between the epochs.
    Memory dependencies against D3D11 are the queue-boundary barriers (below).

In the tours (2026-11-01), DXVK's command list is split 1.3 times a frame by the epochs (the Z-prepass's compute entry),
against 6 when every epoch enqueued its batches.

### The compute and copy queues

DXVK creates queues it never submits to, for ORG's off-stream kinds:

-   `DxvkOrgInteropDeviceInfo::computeQueue` is ORG's compute queue, the graph's alone. Its own submitter thread submits to
    it under `dxvkLockQueueSubmissions`, not DXVK's submission lock (below, "Frame generation"), as do the copy submitter and
    the uploader on theirs. Guest mode leaves it unused by default.
-   `DxvkOrgInteropDeviceInfo::copyQueue` (interop version 5), a spare queue of the transfer-only family, is ORG's copy queue.
    Without one it aliases the graphics one: graph copies run in DXVK's stream (below, "Not the uploader's queue").

**The queue topology is ORG's.** Features declare a pass's logical queue (DCLF's would-be async passes prefer
`QueueKind::Compute`) and never look at the hardware. DXVK exports a compute queue only where nothing else submits to it: a
compute-only family with a queue that neither DXVK (its transfer queue falls back to that family when there is no
transfer-only one) nor Streamline's interposer (which appends its queues after DXVK's) takes. Otherwise, or with no compute-only
family, it exports none and BasicRHI aliases the compute kind to the graphics queue (the same handle; native Vulkan does the
same when its compute kind lands on the graphics queue). ORG's lowering puts a pass on the first slot of the same native queue
(`QueueRegistry::PhysicalSlot`), so a folded pass is on the graphics slot: same timeline, no semaphore wait (`AppendWait` drops
same-timeline waits), and in guest mode in DXVK's stream like any graphics batch. Where DXVK exports a compute queue, guest
mode takes it; native modes take their device's compute queue.

A pass that touches a resource only DXVK's families may use (an exclusive import) stays on the graphics queue.

-   **Entry.** Each epoch takes a `streamPoint` value when it starts (`OpenEpochStream`); its tickets carry it to the submission
    thread (`GraphHost::SetSubmissionContext`). Each queue's first submission of the epoch waits for it. DXVK's CS thread
    signals it at the epoch's place, and ends DXVK's command list there when either queue waited for it.
-   **Frame generation.** FSR-FG (sl.fsr_g) composes on DXVK's graphics queue and two extra graphics-family queues; it uses
    no compute queue. Its present runs on DXVK's submission thread, which holds DXVK's submission lock through it, and waits
    there for the frame's GPU work. Until 2026-11-26 ORG's compute submitter took that lock (`LockSubmissionQueue`, which also
    waits for DXVK's queued submissions), so a compute batch the frame's graphics work waited for could not be submitted until
    the present returned: guest+fg hung 8 runs of 8 with async compute on. With that fixed, the uploader
    (same lock) closed the same cycle. ORG's compute, copy and upload queues are ones DXVK never submits to, so their submitters
    now take `dxvkLockQueueSubmissions` (DXVK holds it around each of its own `vkQueueSubmit` calls, never across a present)
    instead of DXVK's submission lock (a submission beside one of DXVK's once faulted the GPU, dclf-architecture.md).
    The compute queue's batches may wait for an entry point DXVK has not submitted yet (the CS thread recorded it, the
    submission thread has not reached it). So nothing may wait for the whole device while it holds DXVK's submissions back:
    that wait never ends. Two did until 2026-11-26: DXVK's `waitForIdle` at a swapchain rebuild, which held
    DXVK's queue lock through `vkDeviceWaitIdle`, and FFX's frame generation swapchain, which ends `waitForPresents` with
    `vkDeviceWaitIdle` inside its present on DXVK's submission thread. DXVK now waits for its own queues only, and sl.fsr_g
    points FFX's `vkDeviceWaitIdle` import at a function that does nothing (FFX has waited for its own queues by then).
-   **Exit.** Every submission also signals its queue's exit timeline (`computeExit`, `copyExit`). The stream waits for both
    after the epoch. An epoch that `ExecuteExternalEpoch` submits (DCLF's sites) ends at `EmitExternalEpoch` (the caller's
    recording per segment) or `CloseExternalEpoch` (its segments signalled unexecuted). Before 2026-11-12 nothing closed those epochs. The next epoch then added their exit wait to
    DXVK's command list without a flush. When the compute work waited for a segment in that list, the list waited for itself
    and the GPU stopped (the map menu in latch-census-short, t5 stuck one value below the run that carried t6).
-   **Stream-order guard.** DXVK puts an external command's waits at the start of the submission that holds it, and its signals
    at the end. Before the stream waits for compute or copy work in an external command emitted on the render thread
    (EmitExternalCommands; the epochs' deferred commands rely on ORG's splits and never fired the guard), the runtime checks what
    that work waits for. When it waits for a value DXVK's current command list signals, the runtime flushes first
    (`[ORG] stream order: flushed DXVK's command list before ...`). When it waits for a value the stream has not signalled at
    all, nothing can order it: `[ORG] stream order: ... waits for off-stream submission #n ...` names it. Both log the stream
    order (below), at most eight times a session.
-   **Stream-order telemetry.** `RenderGraphRuntime::DescribeStreamOrder` lists the stream's signalled values (open, closed,
    reached), the compute and copy submissions not done with what they and the earlier ones on their queue wait for, and a
    ring of the last events: off-stream submissions, external commands, enqueued submissions, flushes and segments signalled
    unexecuted. Each semaphore is named (`streamPoint`, `computeExit`, `copyExit`, `frameWait`, `t<index>` for the host's
    timelines) and marked `PENDING` while not reached. The hang watchdog logs it (`[HANG] render graph stream order:`).
-   **Submission.** Each queue's submissions go through one thread of its own (`ComputeSubmitter`), under DXVK's submission
    lock.
-   **Not the uploader's queue.** Until 2026-11-29 the copy queue shared the uploader's when DXVK had no spare transfer queue:
    -   Graph copies wait for DXVK's stream, the uploader's batches wait for frames in flight, and the stream waits for both.
    -   A batch blocked on the queue holds back whatever is behind it. A graph copy ahead of the frame values' signal
        deadlocked the GPU (seen on 2026-11-01).
    -   So both threads waited for a submission's points on the CPU (`WaitForPoints`) before submitting.
    -   Guest's copy submitter then had almost nothing to submit, so the copy kind
        aliases the graphics queue there instead: no CPU waits, no shared queue, one thread
        fewer. With a spare transfer queue the copy submitter submits with the batch's waits, for the GPU.
-   **Which queues can be the copy queue.** The RTX 5080's transfer family has two queues, DXVK's and the uploader's.
    -   DXVK's cannot be shared: its relocation barrier (`setSubmissionBarrier`) blocks that queue on the graphics queue.
    -   Never a compute family: a 256 MB upload took 144 ms during a 150 ms dispatch there, and 4.8 ms on the transfer family.
    -   Never a video family: a driver need not support copies there correctly. Visual corruption was seen with one.
-   **Kept on graphics.** The small copies inside an epoch's graphics work (LLF's `cs.llf.latch-lights`, the cull counter
    and foliage readbacks) prefer the graphics queue. On the copy queue they would only add a stream entry or a split.

### Enqueued epochs

Without DXVK's external commands, the graph's batches go into DXVK's own command stream
(`dxvkEnqueueInteropSubmission`):

1.  BasicRHI hands each queue submission to the host through `QueueSubmissionHooks::submit` instead of
    calling `vkQueueSubmit`.
2.  The runtime forwards it to DXVK. On the immediate context, DXVK ends its current command list and
    queues the graph's batch right behind it, as an external entry on its submission thread.
3.  So the batch executes after every D3D11 command issued before the epoch and before every one issued
    after it. The render thread waits for nothing: no `FlushRenderingCommands`, no CS-thread sync.
4.  Memory dependencies are covered by the graph's queue-boundary barriers
    (`RenderGraph::SetExternalQueueBoundary`): a full memory barrier at the start of the epoch's first
    command buffer and at the end of its last one.

Submissions from any other thread (none in steady state) first wait until everything already in the
stream has reached the queue, then submit directly under DXVK's queue lock, so the graph's own order
is preserved.

BasicRHI's Vulkan `q_submit` serialises a submission only on its queue's `accessMutex`; it no longer holds the device-wide
`timelinesMutex` across the submit and the host hook. Before (2026-10-14), the render thread's epoch submission
(`ORG.Frame.SubmitPackets`) waited 20-40 ms behind a copy-queue upload (`CopyQueueUploadService`, which reaches the queue
through DXVK's `LockSubmissionQueue`); it is now at most 0.88 ms. `sc_present` still holds `timelinesMutex` across the
present (SARP and BasicRenderer only).

## Hazard: external Vulkan work directly after a graph epoch

**Rule.** No third-party Vulkan command buffer that goes through DXVK's interop may run on the GPU directly behind a graph
epoch's command buffer. That covers Streamline's DLSS, FSR, XeSS, DLSS-G and FSR-FG, and any future FidelityFX, NRD or vendor SDK.
DXVK work that binds image descriptors must sit between them. Today that is `Upscaling::SeparateFromGraphEpochs()`
(`src/Features/Upscaling.cpp`): call it, or a shared helper if it ever moves, immediately before such work. Found at the Sleeping
Giant Inn, 2026-10-12/13.

**Mechanism, as far as it is known.** This is inferred from black-box experiments, not proven.

-   A Streamline plugin requests `VK_EXT_descriptor_heap`; the log says "requested by a plugin(s) added".
-   With DXVK on descriptor heaps (NVIDIA's default until 2026-10-25; now opt-in), the render graph is granted that extension through `DxvkLoader`'s
    `dxvkRequestDeviceFeatures` (see Device features above). So Streamline's features run on the descriptor-heap path.
-   Graph epochs bind the graph's descriptor heaps.
-   Seen in that configuration (found when DXVK still ran on descriptor buffers beside the graph's heaps); not re-checked with
    the graph on descriptor buffers.
-   When a heap-path consumer's command buffer executes right behind an epoch's, NVIDIA's driver computes it from the wrong
    descriptors.
-   Unknown: whether this is a driver defect, or state or heap memory the graph leaves behind that the consumer relies on.

**Symptom signature** (to recognise it quickly):

-   The consumer's output alternates frame to frame: black (zeros), then garbage, then right. The garbage is values of ±65504 with
    alpha intact, which means the consumer's own arithmetic, not memory written by something else.
-   Its inputs and constants are correct. A readback inside the consumer's own command buffer proves this.
-   Identical with DLSS and FSR.
-   Goes away with a device idle immediately before or after the consumer, or with any DXVK descriptor-binding work in between.
-   Unaffected by queue choice, the consumer's in-flight depth, resource lifetimes and ORG's deletion depth.
-   Appears only when an epoch is the last GPU work before the consumer. In practice that means after adding an epoch, or after
    moving a pass late in the frame.

**What separates them and what does not** (all tested):

| Separates | Does not separate |
| --- | --- |
| A D3D11 UAV clear of a small typed texture (DXVK runs it as a compute shader that binds image descriptors) | A D3D11 flush |
| A device idle before or after the consumer | An empty interop submission |
| | A typed-buffer UAV clear (a buffer fill) |
| | Waiting for the epoch's completion |
| | Bounding the consumer's frames in flight (1 or 2) |
| | Idling only the upload or compute queue |

**Where it applies today.**

-   **The upscaler evaluate:** covered. In graph modes it is the post stage's pass, recorded inside that stage's epoch, so no
    command buffer of its own follows an epoch. Outside the stage (`ORGUpscaling` inactive), `Upscaling::Upscale` calls
    `SeparateFromGraphEpochs()` before `EvaluateDLSS`/`EvaluateFSR`/XeSS.
-   **Frame generation:** covered by the frame's order, with no call of its own.
    -   Its inputs (FSR-FG's prepare, DLSS-G's tags) are a pass in the UI stage's epoch at the `FrameGeneration` anchor in both
        graph modes. Their interop-ring paths run only when `ORGUpscaling` is inactive, which in a graph mode is never: its setup
        failing is fatal there.
    -   The interpolation runs at present, inside Streamline's or FidelityFX's present. In guest that follows DXVK's presenter
        blit, a draw that binds sampled-image descriptors, and the separator that the frame anchors run after every late anchor's
        epoch (`FrameGeneration`, `Present`, `Interface`, `Overlay`, `HDROutput`, `Capture`).
    -   Native Vulkan has no DXVK to separate with: the present follows the graph's last list directly, as native's upscalers do
        inside the list. The graph binds descriptor buffers there, not heaps (the hazard's setting), and native's in-list
        upscalers show no sign of it. Native D3D12 has no Vulkan work.
    -   Checked in motion at the inn (`fginn`, `fginn-dlss`, guest and native Vulkan, several runs each, window grabs of the
        presented frames and render-side bursts): no black, garbage or alternating frames.
-   **Epochs that can end up last before the upscaler or Present.**
    -   DCLF's first-person colour epoch (`RenderFirstPersonView`) is the one that triggered this. It is the only epoch with no DXVK
        work after it before the upscaler.
    -   The forward epoch would be exposed too without the engine's textured draws that follow it.
    -   A new epoch, or one moved late in the frame, must be checked against this rule.

**How to check a change.**

-   The repro: `coc RiverwoodSleepingGiantInn` with DCLF and first person on, about 16 s and 5 screenshots. Without the separator,
    every run reproduced it.

**Open questions; the workaround stays until one of these resolves the cause:**

-   Run Streamline without `VK_EXT_descriptor_heap` (do not grant the plugin's request), or give it heap state separate from the
    graph's.
-   Have the graph's last command buffer re-bind or reset descriptor-heap state.
-   Check with a capture tool that supports `VK_EXT_descriptor_heap`. RenderDoc 1.46 does not, and CS's RenderDoc setup puts DXVK on
    legacy descriptor sets, so with RenderDoc loaded the graph turns itself off.
-   If it reproduces in isolation, report it to NVIDIA.

## Hazard: bindings the driver keeps across an in-stream epoch

**Rule.** After an in-stream epoch, DXVK must not rely on re-binding the same vertex or index buffer it had bound before the epoch.
`DxvkContext::invalidateExternalCommandState` (`extern/dxvk`) binds placeholder vertex and index buffers after every client's
commands, so DXVK's own binds before its next draw always reach the driver. Keep that step if the function is rewritten.

**What happened.** On the RX 6600 (AMD's Windows driver, 2026-11-10), every frame went black when a graph client ran at the Tonemap
anchor with FSR: Effects11's ORG runtime and Post Processing's chain both. The graph's output was correct. The engine's depth of
field after it, `ISHDRDownSample4` and `ISDistantBlur`, drew garbage: both are indexed draws of the engine's full-screen quad, whose
index buffer `ISRefraction` had also bound just before the epoch. The epoch's secondary command buffers bind the graph's own index
buffer. Vulkan leaves the primary's bindings undefined after `vkCmdExecuteCommands`, and DXVK does bind its own again, but the driver
compares against the bindings it recorded before the secondaries and drops the identical bind as redundant. The draw then reads the
graph's index buffer.

**Why it was hard to see.**

-   The core and synchronization validation layers report nothing: the API use is correct.
-   Barriers, layout transitions, descriptor rebinds and new descriptor ranges change nothing.
-   It goes away with anything that resets the driver's record: a new command buffer (a flush on either side of the epoch, a GPU wait
    that moves DXVK's later flush points), or a copy, which the driver runs as an internal blit that saves and restores its state.
    That made it look timing dependent, and recording reuse looked like the trigger because it changed where DXVK flushed.
-   TAA was unaffected: its first draw after the epoch uses another quad, so its bind always differs.

**How it was found.** An RGP capture of a black frame and of a fixed one (`fx-org1` against the same with a one-texel copy after the
anchor), compared at the level of the driver's SQTT user-data markers (command buffers, barriers with their cache flags, layout
transitions, debug labels). The copy showed up as an internal graphics blit between the epoch and the depth of field draw, which
pointed at driver state rather than memory. Binding a placeholder index buffer after the epoch alone fixed it; a placeholder vertex
buffer alone did not.

The descriptor-heap hazard above, with NVIDIA's driver, may be the same kind of state record surviving the graph's secondaries.

## Hazard: driver frees on a thread the GPU waits for

**Rule.** ORG's graph host thread never frees driver memory. Its deferred deletions and descriptor-backed objects go to the ORG
runtime's deleter thread (`org::Runtime::RetireDetached`, `DestroyDetached`). The render thread must not free them either: the
frees take the device's memory locks. And anything that draws ORG objects from DXVK's stream, outside ORG's queues, must give ORG a
value it signals after that work: `GraphHost::NoteExternalSlotUse` does it for DCLF's CPU frames.

**What happened.** On the RX 6600 (AMD's Windows driver, 2026-11-11), Community Shaders deadlocked on the first world frame after
`coc`. That frame rebuilds DCLF's epochs about 200 times, so many old graphs' resources retire at once. A dump showed:

-   The render thread in `DCLF::IndirectDraws::AdoptCurrentSnapshot`, timed out after 5 s waiting for epoch recordings from ORG's host
    thread.
-   The host thread in `GraphHost::PrepareTicket` -> `Runtime::Retire` -> `TrackedHandle::Reset` -> `Allocation::ReleaseThis` ->
    `vkDestroyBuffer` -> `NtGdiDdDDIFreeGpuVirtualAddress`, blocked in the kernel with little CPU time.
-   DXVK's submission and finish threads idle: everything DXVK had was submitted.

On WDDM, freeing a GPU virtual address waits for the GPU. Submitted work was waiting (wait before signal) for a timeline value that
only later work gives: work the host thread prepares, or the render thread submits, and the render thread waits for the host
thread. So the free never returned.

**What ORG changed.**

-   Frees leave the host thread (the deleter thread above). One still running after a second logs
    `ORG runtime: the deleter thread has been in one free for N ms` at the next hand-off. A batch that took over 100 ms logs
    `ORG runtime: freeing a batch of ... took N ms`.
-   The deletion frontier also covers the values external streams signal after their own uses of ORG objects
    (`Runtime::NoteExternalPoint`). Descriptor releases already waited for DCLF's CPU-frame timeline; deletions did not. A buffer
    the CPU pipeline's direct draws read in DXVK's command buffer could be freed once ORG's own values were reached, before those
    draws ran.
-   A deferred deletion batch is not sealed while a submission holds values it has not published yet (`Runtime::AssignmentScope`).

**Reading a slow free.** Every retired object's free that takes over 100 ms logs one line,
`ORG runtime: freeing <kind> '<name>' (<bytes> bytes) took N ms on the <deleter|calling> thread`, with:

-   where it was marked (the `MarkForDelete` caller; a backing's name is its resource's), where its batch was sealed and how long
    before the free, and where it was retired;
-   the frontier it was sealed with: each point's sealed value and its timeline's completed value at the free. `queue#n` are the
    runtime's queues in registration order (graphics, compute, copy, each once when kinds share a queue, then the upload queue); `host timeline#0..2` the host's graphics, compute and
    copy timelines; `external#n` a value noted by `NoteExternalPoint` (DCLF's CPU-frame timeline);
-   every timeline's last value and completed value now;
-   a verdict. `A sealed point is not reached` means a gap in the frontier: the object was retired while GPU work still used it.
    `Every sealed point was reached` means the free waited for something else: other queued GPU work (a queue whose last value
    is above its completed one, often work waiting before a signal), or the kernel's paging under memory pressure.

The first 100 are logged, then one in 100.

**What is left.** D3D11 exports are released through `RenderGraphRuntime::ReleaseAfterD3D11`, which waits for D3D11's last use
before the graph resource is dropped; nothing ORG-side covers a D3D11 reader that bypasses it. The allocator (`extern/BasicRHI`, `rhi_allocator.cpp`) runs the driver free
under its own mutexes, so a free blocked on the deleter thread also blocks other threads' allocations from the same allocator.

## External commands in DXVK's command buffer

`RenderGraphRuntime::EmitExternalCommands(record, user, waits, signals, bindsState, label, fullBarrier)` (render thread) queues
`record(user, VkCommandBuffer)` into DXVK's command stream (`dxvkEmitExternalCommands`): DXVK's CS thread runs it once, in D3D11
stream order, on its own command buffer, outside any render pass. DCLF's CPU-driven pipeline draws through it
(`Core/Render/Direct/Sites.cpp`; dclf-architecture.md, "The CPU-driven pipeline"). The contract:

-   **Entry.** DXVK has flushed its barriers (all earlier D3D11 work is visible) and every image is in its default layout
    (`DxvkOrgInteropImageInfo::layout`: its resting layout, GENERAL only for storage images and unified layouts), deferred
    clears done.
-   **Inside.** The callback begins and ends every rendering it opens. With `bindsState` DXVK forgets every binding it tracks
    afterwards (pipelines, descriptor buffers or heaps, push data, vertex and index buffers, dynamic state, render targets) and
    binds its own descriptors again, so the callback binds BasicRHI's heaps, layout and push data itself. BasicRHI wraps the
    buffer for recording (`rhi::vulkan::AdoptCommandBuffer`: no submission, no tracked layouts); secondaries recorded elsewhere
    (inside or outside a rendering, `SecondaryInheritance::insideRendering`) are executed with `ExecuteCommands`.
-   **Exit.** Every image is left in its default layout, and the callback's writes are released: its own barrier to all commands,
    or `fullBarrier` (DXVK records one global barrier). DXVK's barrier tracker is empty after the callback, so it orders nothing
    against what the callback wrote.
-   **Waits and signals** join the graphics submission of the command list the commands land in: a signal completes once that
    whole submission did (the callback's retirement point; values grow in stream order per semaphore). DCLF waits for the frame
    values' timeline and signals its CPU-frame timeline once a frame, behind the frame's callbacks.
-   **Lifetime.** DXVK tracks nothing the callback uses: every D3D11 object, view and buffer it reads or writes is held until its
    signal completes. ORG's latch
    regions a callback's work reads are an external run's (`GraphHost::BeginExternalRun`), whose lease retires only after its
    frame's signal.
-   Once the path has been used, DXVK no longer reorders transfers or layout transitions on interop images, or on buffers with a
    stable address, ahead of the command buffer.
-   **One descriptor model.** BasicRHI and DXVK always run on descriptor buffers together (Runtime shape, "Descriptor buffers,
    negotiated"; `[ORG] Binding model:` in CS's log, `Binding model:` in DXVK's). The two models in one command buffer, BasicRHI
    on heaps and DXVK on descriptor buffers, made NVIDIA (RTX 5080, driver 621.01) fetch garbage descriptors in the callback's
    draws. Those were MMU faults with no owning resource, depending only on where in DXVK's stream the callback landed, even with
    every command in secondaries.
-   **Heaps bound in DXVK's buffer too.** A secondary that binds its own heaps is not enough. On the same GPU, when the graph ran on heaps, a
    secondary's heap binding did not hold while the buffer executing it had DXVK's heap bound, and the draws fetched DXVK's
    descriptors at the graph's indices (MMU faults with no owning resource; a callback at the start of a command list, before DXVK
    bound a heap, ran clean, and a separate command buffer within the list did not help). The sites bind the graph's heaps
    (`SetDescriptorHeaps`: the descriptor buffers and their offsets) in DXVK's buffer before each execution of their
    secondaries (`Direct::SiteOut::BindHeaps`), kept as the safe assumption on descriptor buffers. DXVK binds its own descriptor buffers again after the
    callback, and re-sets its descriptor buffer offsets at its next pipeline bind.

## Resources crossing the boundary

-   **Graph outputs** (LLF's `lights`, `lightIndexList`, `lightGrid`) are graph-owned buffers. D3D11 reads them
    through wrappers from `dxvkCreateBufferFromVkBuffer`. DXVK never renames, relocates or maps a
    wrapped buffer, and only `D3D11_USAGE_DEFAULT` without CPU access is accepted. Graph textures D3D11 still reads are
    wrapped the same way by `dxvkCreateTextureFromVkImage` (below, "Graph-backed feature resources").
-   **Game or DXVK resources** are not pinned or otherwise changed. Inputs the graph needs are either
    uploaded as copies (LLF's light list) or, for future passes, imported each epoch with the handle DXVK
    currently uses.

## Static geometry

The engine's static vertex and index buffers (`Engine/Buffers/EngineBuffers.h`) lie in one `org::RangePool`,
`RenderGraphRuntime::GeometryPool()`. `MakeGeometryPool` (`RenderGraphRuntime.cpp`) makes it with the graph host and is the only
place that says how objects are packed:

-   **Native modes** put them one after the other into pages of 16 MB. Space in a page is used again only when the whole page is
    empty, so cells that go leave holes. The pool's worker moves what is left out of pages with many holes, as long as the holes are
    more than 10 % of the geometry plus 32 MB. Objects above 2 MB have a buffer of their own and never move.
-   **Guest mode** gives each object a buffer of its own, so nothing moves: DXVK can't take new memory for a wrapped buffer.

`org.geometry_moves = true` moves objects all the time, needed or not. Together with `org.relocation_poison` and
`org.relocation_overlap_check` it finds whoever keeps a place that he doesn't hold.

Each buffer the engine makes is one object, a `RangeItem`. The object's `Current()` is a `Range`: bytes at a place, which never change
and never move. A moved object gets another range, with the same bytes.

-   **The D3D11 buffer holds the object.** In native mode it is a handle over nothing else. In guest mode it is DXVK's buffer over the
    range's buffer, which must start at byte 0, since DXVK's wrap takes no offset.
-   **Who reads the bytes holds the range.** `Engine::Buffers::Resolve` gives the range with its ref and address, and those are right
    exactly as long as it is held. DCLF holds it through `GpuResources` leases, which go behind the frames in flight.
-   **The ref has an offset.** A shader gets the view slot and the byte offset together. Nothing may assume that a buffer starts at
    byte 0 of its view, or that the view ends with it.
-   **The size is the object's**, rounded up to 4 bytes, not the range's and not the view's. A read past it is not caught: it can
    return another object's bytes.
-   **Bytes are named by `Contents()`**, which no other object has and which a move keeps. Whoever caches something made from the bytes
    (the index pool) keys it by that. Who caches a ref asks the pool what moved (`ReadMoves`). `GpuResources` does that for DCLF and
    passes it on with `MovedSince`, together with the moves of DXVK's own buffers.
-   **A pass capture stops the moves** while it is armed (`RangePool::SetPaused`) and writes only the bytes the captured draws fetch.
-   **A range given to somebody who keeps no lease stays where it is.** `Native::DescribeResource` calls `HandOut` on it and keeps it
    for the life of the D3D11 buffer. The log names each module that asks.
-   **Every build but a release profile checks the rows** that go to the GPU (`Diagnostics/Draws/LeaseCheck.cpp`): each ref and address
    must lie in what the same snapshot's leases hold. A miss stops the game, as other mismatches do (`CS_ORG_MISMATCH_FATAL`).

## Graph-backed feature resources

`src/RenderGraph/GraphResources.h` has graph twins of `Buffer.h`'s wrappers for ported features: `Texture2D`, `Texture3D`,
`StructuredBuffer` and `Buffer`. Constant buffers have none: a pass's constants are a `LatchBlock` or push constants.

-   **Graph side.** Each twin owns an ORG resource named as the D3D11 wrapper names its resource, `Feature::Name` (ORG reads the
    `::` as namespaces). The client registers it in `registerResources` (`tex.Register(graph)`), and its passes declare `Graph()`.
-   **Lifetime.** `Options::lifetime` is `Transient`, `History` or `Persistent`. A transient resource is aliasable: an
    unmaterialized `PixelBuffer` or buffer with `allowAlias`, placed by the graph.
    Its first use in each frame must be a write. The others are materialized when made.
-   **D3D11 export.** `Options::d3d11` (`Export::SRV`, `UAV`, `RTV`) adds D3D11 views of the same memory for readers not ported
    yet: an engine draw that binds the output as a PS SRV, or another feature. They are named `Feature::Name SRV` / `UAV` / `RTV`
    (`Util::SetResourceName`), the texture or buffer `Feature::Name (D3D11)`.
    -   A buffer goes through `RenderGraphRuntime::WrapBuffer`.
    -   A texture is a BasicRHI image wrapped by `RenderGraphRuntime::WrapTexture` (`dxvkCreateTextureFromVkImage`, interop
        version 7). The graph sees it as a host-owned texture whose home state is the layout DXVK rests it in, so every epoch gives
        it back in that layout, as for DXVK's own images (DxvkImageImport). DXVK zeroes it in its stream when it is wrapped.
    -   The image has no mutable format, so D3D11 views use the texture's own typed format. 3D textures take no RTV.
-   **Rule: exported means not aliasable**, whatever the lifetime. D3D11's use is outside the graph, which would otherwise reuse
    the memory across it. A resource becomes aliasable when its last D3D11 reader is ported and the export goes.
-   **Teardown and new versions.** `Reset`, the destructor and a new version's adoption release the D3D11 views and resource first. Then
    `RenderGraphRuntime::ReleaseAfterD3D11` holds the graph resource until an event query issued after that release completes
    (checked every frame). When D3D11 cannot make the query then, the owner is parked and a later frame issues it: nothing waits,
    and the query still follows the release in the stream. DXVK keeps its own objects alive for in-flight work, but not the image's memory, which the graph owns.
    A twin keeps its size for life. A texture whose size follows a variable is declared (`Frame::DeclareTexture2D`,
    `src/RenderGraph/Frame/Declare.h`): a new extent is a new version of the same slot, made on the revision lane and adopted
    at a frame's Begin with every stage that declares it. Passes declare the
    slot (`Versioned()`), so no build follows. A pass reads `Graph()` when it is made, never across builds.

```cpp
// A transient output written at DeferredPasses and bound by engine draws as a PS SRV until P5.
GraphResources::Texture2D out(desc /* RGBA16F, SRV | UAV */, "MyFeature::Output",
	{ .lifetime = GraphResources::Lifetime::Transient, .d3d11 = GraphResources::Export::SRV });
FrameAnchors::Register({ .id = "cs.myfeature",
	.passes = { { .name = "cs.myfeature.resolve", .anchor = FrameAnchors::Anchor::DeferredPasses, .order = 100,
		.kind = FrameAnchors::PassKind::Compute, .make = [&] { return std::make_shared<MyPass>(out.Graph(), program); } } },
	.registerResources = [&](org::RenderGraph& g) { out.Register(g); } });
// Later in the frame, the D3D11 reader:
ID3D11ShaderResourceView* srv = out.SRV();
context->PSSetShaderResources(45, 1, &srv);
```

Declared textures' new versions are covered by the `resize` tests.

### Publishing a graph resource to other epochs

A client's `registerResources` registers its twins with the anchor graphs only. To let a pass in another epoch read one (DCLF's
colour passes reading a feature's output), the producer publishes it (`src/RenderGraph/PublishedResources.h`):

-   `PublishedResources::Publish(id, twin)` registers the twin's graph resource under `id` with every epoch's graph: the anchors' and
    DCLF's. It uses ORG's own cross-epoch machinery (persistent-epochs.md, "What ties the graphs together"): every graph admits
    against the runtime's one `ResourceSequencer`, so a read declared in a later epoch waits for the producer's write and enters
    the state it left. Nothing is copied.
-   Only a resource the graph never aliases can be published: `History`, `Persistent`, or exported. An aliased transient keeps no
    contents across executions, and the reader's epoch is another execution. Publish refuses an aliasable twin.
-   A reader in an epoch earlier in the frame than the producer's reads the previous frame's contents.
-   Publish every id at setup, also one whose feature is off: it is then one texel. The host extension
    `cs.org.published-resources` registers the entries at every build. A new id after the first graph build is fatal, since the
    passes that read it were built without it, and so is another resource under a known id. A versioned twin is published as its
    slot, so its new versions need nothing. `PublishedResources::IsRegistered` is false only for a feature that is not loaded.
-   `ShaderResourceIndex(id, index)` gives the bindless index of the whole-resource SRV (every mip; a cube's `TextureCube` view, a 2D
    array's full array view), false while it is not published. That index is what a frame record holds for a bindless reader.

```cpp
// The producer, after creating its output:
out = std::make_unique<GraphResources::Texture2D>(desc, "MyFeature::Output",
	GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = GraphResources::Export::SRV });
PublishedResources::Publish(*out);  // id "MyFeature::Output"
```

DCLF reads a published texture through its frame texture contract (`Api::FrameTexture::graphResources`; dclf-architecture.md,
"Frame graph textures"): when the view a commit resolved is the id's export (`PublishedResources::IsExportOf`).

## Known limitation: resources the graph writes don't move

ORG compacts video memory by moving resources out of sparse blocks while the game runs. It moves only resources whose contents stay the
same: an old copy is then as good as the new one, and a recording made earlier may still read it. A resource that a pass writes (render
targets, histories, GPU scene buffers) stays where it was allocated, for as long as it lives. So does one that code outside the graph
holds by address, such as the engine's native buffers and targets.

A recording made before the move would write the old copy, and the write would be lost. Moving such a resource would need every recording
that uses it to be made again before the move, and all of them to switch at one point. That is a large change for little memory: in the block
report (`ORG_BLOCK_REPORT`) after several loads, it would let go of one more 64 MB block out of about 2.4 GB.

What follows from it: a block with one such resource in it is never given back. Allocate large, long-lived written resources early
and together, and don't count on compaction to free what lies next to them.

## GPU timing in the profiling window

The profiling window's D3D11 timers are timestamp query pairs, which DXVK writes at
`VK_PIPELINE_STAGE_ALL_COMMANDS_BIT`: each one is written once everything submitted before it has finished.
Inside one DXVK command list, a pair therefore measures exactly the GPU work between them. A pair whose
two halves land in **different submissions** also counts the time the queue sat idle between them,
waiting for the CPU to submit the second one. How long that is depends on how far the CPU is behind the
GPU, not on the pass.

Measured on the auto-loaded save (FSR at 2560x1440 to 3840x2160). The old `Upscaling::Upscale` timer
bracketed the Streamline evaluation, which is submitted as its own command buffer after DXVK flushes:

| | D3D11 pair around the evaluation | Timestamps inside the evaluation buffer |
| --- | --- | --- |
| DCLF off | 4.77 ms | 1.87 ms |
| DCLF on | 2.09 ms | 1.91 ms |

With DCLF off the render thread is further behind the GPU, so the queue waits longer for the next command
list. `LightLimitFix::RenderGraphCull`, a D3D11 timer around the graph's epoch, had the same problem
(0.21 ms and 0.58 ms against 0.02 ms of graph work).

Where the timings come from now:

-   Work submitted outside DXVK's command lists is timed inside its own command buffers, never by a D3D11
    pair around it. Render-graph passes report through the graph's statistics
    (`<Feature>::<segment> / <pass>`). The Streamline interop ring writes a timestamp pair into each
    labelled buffer (`DXVKInterop::BeginFrameCommandBuffer(label)`), which feeds `Upscaling::Upscale`.
-   The DXVK fork exports `dxvkGetSubmissionCounter`, the immediate context's count of command lists it has
    submitted. The profiler reads it at each timer's begin and end, and flags a timer whose halves landed
    in different submissions. Implicit flushes cause this too: `Skylighting::OcclusionMask` renders the
    engine's precipitation mask, thousands of draws, and DXVK flushes partway through it in about 90% of
    frames. The window marks a timer with `*` when most of its recent samples were split (GPU mode only).
    `CS_PROFILER_LOG` prints `[split N%]`.
-   The reverse also happens. DXVK moves a copy or clear into the current command list's init buffer when
    none of its resources has been used in that list yet (`prepareOutOfOrderTransfer`), so it runs before
    every timestamp in the list. A D3D11 timer around such an operation reads about zero, and the
    operation's time appears in no timer. The copy of the upscaler's output into `kMAIN`, the first
    operation after the interop flush, is one (estimated from bandwidth at about 0.1 ms at 4K, not measured), so it has no timer.

## GPU timers from the graph

The end state has no D3D11 and no DXVK, so every GPU timer must come from the graph's own timestamp queries (ORG's statistics
service on BasicRHI query pools). `src/RenderGraph/GpuTimingSource.{h,cpp}` is that source. One switch picks it; the
D3D11/DXVK path stays the default in guest mode.

-   `CS_GPU_TIMERS=graph`. The profiler (`Profiler.cpp`) makes no D3D11 query and needs no D3D11 device. Its `BeginPass` /
    `EndPass` ranges keep their CPU times. The graph's passes report exactly as before, through `AddExternalSample`, and are
    averaged over the frames since the last collection. While D3D11 work remains, its ranges show no GPU time here: the
    window's GPU total is the graph's work only. `CS_GPU_EVENT_TIMERS` logs the graph's ranges per Present instead of the engine's
    events: `[GpuEvents] graph N frames ...` with the graphics queue's span from the first graph range to the last, each queue's
    time inside graph ranges, then per range the inclusive and self (along its queue) time and calls. `dclf:gpu-window` windows work
    the same way. `CS_GPU_LOAD` becomes a compute pass at the Present anchor (`GpuLoadPass.cpp`, same shader arithmetic).

Each epoch submission (`MarkEpoch`) records its host frame, the Present it belongs to and the CPU time. The completed-frame callback
adds that host frame's timestamp pairs (`IStatisticsService::GetCompletedTimestamps`: passes, barrier batches of kept recordings,
sub-ranges) to the Present. A Present is handed on once every epoch submitted in it has completed (given up after 32 Presents).

What the graph source cannot see, compared with the DXVK trace:

-   DXVK's own command lists. While the engine still draws through D3D11, the time between graph ranges is D3D11 work, not idle.
-   Work the graph does not time: barrier batches (timed only in recordings kept across frames), the kept recordings
    themselves unless `CS_ORG_RECORDING_TIMESTAMPS=1`, upload lists, the present and the presenter's blit.
-   The exact queue submission time. The graph knows when the render thread submitted the epoch, which is no later than the
    queue submission, so it still bounds the GPU-to-CPU clock offset but less tightly. BasicRHI enables
    `VK_EXT_calibrated_timestamps` only for Tracy and does not expose it, so there is no exact calibration yet.
-   The flush type and the app, CS thread and queue times of each DXVK submission.

Remaining DXVK dependencies of the timers and diagnostics, all on the default path: `dxvkGetSubmissionCounter` (the
profiler's split flag) and the Streamline interop
ring's own timestamps (`DXVKInterop`, `Upscaling::Upscale`), which use DXVK's device and `dxvkEnqueueInteropSubmission`.
`CS_PASS_SKIP`, `CS_GPU_OP_PROBE` and `CS_GPU_EVENT_STATS` hook or query the D3D11 context and have no graph equivalent.

## Frame anchors: attaching feature passes

A feature that moves its GPU work onto the graph attaches its passes to a frame anchor (`src/RenderGraph/FrameAnchors.h`) instead
of adding a `Segment` and editing the epoch order. Each anchor is one of CS's hook points:

| Anchor | Hook |
| --- | --- |
| `ReflectionsPrepass` | `Deferred::ReflectionsPrepasses` (`BSCubeMapCamera::RenderCubemap`) |
| `SkyReflections` | DCLF's sky family (`Features/Sky`): a reflection face's sky batch, once per face |
| `EarlyPrepass` | `Deferred::EarlyPrepasses` (after `Main::RenderShadowMaps`) |
| `DepthDone` | `TerrainBlending::BlendPrepassDepths` (`Main::RenderDepth` returned; only with Terrain Blending on) |
| `Prepass` | `Deferred::PrepassPasses` (the main pass's first opaque batch) |
| `Sky` | DCLF's sky family (`Features/Sky`): the main pass's sky batch, after the opaque groups |
| `DeferredPasses` | `Deferred::DeferredPasses`, after the final depth copy |
| `DeferredComposite` | `Deferred::DeferredPasses`, after the D3D11 SSGI, SSS and cubemap update, where the composite runs |
| `PostComposite` | the end of `Deferred::DeferredPasses`, after the composite (D3D11 or ORG), where Effects11's rays draw |
| `PostProcessing` | `Upscaling::Main_PostProcessing`, before the upscaler |
| `Upscale` | `Upscaling::PerformUpscaling`, after the upscaler's evaluate, before the ImageSpace chain |
| `Tonemap` | `Main_HDRTonemapBlendCinematic_Render` (`Hooks.cpp`), through the seam `RenderGraph::Engine::RunTonemapAnchor` (the FX runtime's and Post Processing's preparation, then the run) |
| `FrameGeneration` | `Upscaling::CopyHudlessColor`, after the ImageSpace chain, where frame generation's hudless colour is captured |
| `Present` | `IDXGISwapChain_Present` (`Hooks.cpp`), before DCLF's `BeforePresent` |
| `Overlay` | `OverlayRenderer::FinalizeImGuiFrame`, where CS's ImGui frame is drawn (`ImGuiRenderer::RenderDrawData`) |
| `HDROutput` | `HDRDisplay::ApplyHDR`, HDR's output composite inside its present chain |
| `Capture` | `ScreenshotFeature::ProcessCaptureRequest`, at the end of HDRDisplay's present chain, before the native Present |
| `EngineShadowClear`, `EngineCubeClear`, `EngineFrameClear` | the engine skeleton's clear sites (`Renderer::ApplyState`, `SetDirtyStates`, `ClearColor`, `ClearDepthStencil`), before the engine's bind (`engine/skeleton.md`) |
| `EngineDepthCopy` | the engine skeleton's `kPOST_ZPREPASS_COPY` copies: `Main::RenderDepth`, FinishAccumulating, `Deferred::DeferredPasses` |
| `Interface` | each Scaleform `EndDisplay` the graph draws (`RenderGraph/Engine/Scaleform`), inside `UI::DrawInterface`, several times a frame |
| `ImageSpace` | a batch of the engine's ImageSpace draws the graph draws in the engine's place (`RenderGraph/Engine/ImageSpace`): at the end of the HDR effect's or the pre-tonemap composites' render, or before the first engine draw that is not the graph's; up to 4 times a frame (`engine/imagespace.md`) |
| `EngineDraws` | DCLF's engine draw families, up to five runs a frame where the engine would draw them: the world's shadow masks and a menu scene's, the water mask and the water, the screen blood. It is the 32nd segment, the most `TakeSubmittedSegments`' mask holds |
| `EngineQueries` | the sun's occlusion draw, where the engine submits it (`Sun::SubmitOcclusionQuery`). A client of its own (`cs.sky.sun`), so every run's queries are that client's |
| `VolumetricLighting` | the engine's VL blur call in RenderWorldPostProcess (SE 100486, AE 107206), detoured by `Features/VolumetricLighting/ORGVolumetricLighting`: once a frame, the generate, raymarch, apply, blurs and the depth copy (docs/development/engine/volumetric-lighting.md) |

Each anchor's ordering rule is in [org-extension-api-notes.md](./org-extension-api-notes.md), "Attaching passes to the frame".

**How a feature uses one.**

1.  Name the client at the step of the stage its work belongs to (`src/RenderGraph/Frame/RecipeTable.h`). Every anchor is a stage's
    step, so nothing is reserved before the graph starts.
2.  Once the runtime is active (`SetupResources`): make its programs and resources, then `FrameAnchors::Register(client)`. A
    client is an id, its passes (name, anchor, order key, kind, and a `make` that returns a new `TypedRenderGraphPass` at each
    build), and optional callbacks: `registerResources`, `commit` (latch writes inside the epoch), `active` and
    `executed`, and its run gates (below, "Per-run work").
3.  The passes declare what they read and write as any graph pass does. There are three import entry points. Engine targets
    come from `FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET))`, or `Depth(...)` and `Cubemap(...)`: the
    engine target set's declared slots, stable for the session. Any other D3D11 texture comes from
    `ImportTexture(id, { .texture, .srv, .uav, .rtv })`, with `.depth` for a depth target outside the engine's table, `.views`
    for exact views, and `.immutable` for a file texture. A feature's own texture is named `cs.d3d11.<name>`. `ShareImage` serves
    an image a graph outside the anchors uses. Every import describes all its mips and slices; a
    `D3D11_RESOURCE_MISC_TEXTURECUBE` texture gets cube views.
4.  A graph mode has no D3D11 path to return a client to. When the anchor's epoch fails with the client in it, or the graph
    stops, the client fails (below, "Failure isolation").
5.  CS's shared constant buffers (FrameBuffer, SharedData, FeatureData, Permutation): set `.sharedConstants = true`. The anchor's
    epoch then writes their values into a `LatchBlock` at the hook (the bytes D3D11 sees there: CS's cached `PerFrame` mapping and
    State's last uploads) and copies them into four CBV buffers (`cs.shared.*`, a set per step) in the stage's first pass. Such a client may
    register before CS's first upload has sized the buffers: it is held, and joins the graphs at the first run after they can
    be made. A pass declares them
    with `SharedConstants::Declare` and pushes `SharedConstants::Index` as the shader's `SHARED` entry. `CS_ORG_SHARED_CONSTANTS_CHECK=1`
    reads the D3D11 buffers back after each such epoch and logs whether the bytes match (a debug switch: it stalls).
6.  Textures D3D11 features produce (not engine targets) can be read in place, untracked, through
    `DCLF::GpuTextures::ResolveBinding(srv)` (the ORG deferred composite does, `src/ORGDeferredComposite.cpp`). Keep the binding's
    owner until no submission can read it: the recording that names it retains it (`RecordingContext::Retain` at record time),
    which covers every resubmission of a kept recording, with no frame count.

```cpp
// A compute pass at DeferredPasses that reads kMAIN and writes a graph texture.
struct Bindings { org::DeclaredViewToken main, out; };
class MyPass final : public org::TypedRenderGraphPass<MyPass, Frame, Bindings> {
	Bindings Declare(org::PassBuilder& b) {
		b.PreferQueue(org::QueueKind::Graphics);
		return { b.ShaderResource(main).View(), b.UnorderedAccess(out).View() };
	}
	// Revision, Prepare and Record as in ORGLightCulling.cpp: bind program->layout and Pipeline(), push indices, Dispatch.
};

auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kMAIN));
FrameAnchors::Register({ .id = "cs.myfeature",
	.passes = { { .name = "cs.myfeature.resolve", .anchor = FrameAnchors::Anchor::DeferredPasses, .order = 100,
		.kind = FrameAnchors::PassKind::Compute, .make = [=] { return std::make_shared<MyPass>(main, out, program); } } },
	.registerResources = [=](org::RenderGraph& g) { g.RegisterResource(org::ResourceIdentifier("cs.myfeature.out"), out); } });
```

**How anchors map onto epochs.**

-   Anchors have no epochs of their own. Each CS stage of the recipe table is one epoch (`RenderGraphRuntime::StageSegment`), and
    an anchor's passes go into the graphs of the stages with a step at it. Profiler names are the stages'.
-   `RenderGraphRuntime::Initialize` asks `FrameAnchors::AddToFrame` for the stages' epochs, then `FrameAnchors::Attach` adds one
    host extension (`cs.org.frame-anchors`). At each build it gives a stage's graph its steps' passes in order, and the clients'
    resources. Other epochs' graphs get nothing from it.
-   A client change rebuilds only its anchors' epochs (`GraphHost::RequestRebuild(epoch)`). DCLF's condition changes no longer
    rebuild them (`RenderGraphRuntime::IsDclfSegment`).
-   **Cost.** An anchor whose clients are all inactive (`active`) submits nothing at its hook.
-   **Runs a frame.** An anchor may run any number of times a frame (`ReflectionsPrepass` at each cubemap render, the engine
    skeleton's clears and depth copy, `ImageSpace`'s batches). Each run takes a run lease of its own and waits for nothing: a run's
    work is in DXVK's stream until Present, so a wait for a run of the same frame would deadlock (the host's thread waiting for
    work DXVK has not submitted while the render thread waits for the host's thread), and leases never make one. A run costs a
    pooled upload list, the arena bytes its latches take and a statistics range while it is in flight.
    -   This used to be a ring of frame slots per anchor, sized by a runs-a-frame table and a slot budget of 512 (a run past the
        ring was skipped, `RunStatus::RingFull`). Run leases replaced both.
    -   Per-run CPU data handed from a commit to its pass goes through `RenderGraph::RunSlots<T>` (Store at
        `GraphHost::CurrentRun`, Take at `RecordingContext::Run`).
-   **The render owner only.** A loading screen presents from a job thread (SE 38085) while the main thread loads, and the
    startup logo from the MoviePlayer thread. Anchors run only on the render owner (`FrameAnchors::IsRenderOwner`, a pure
    query that never moves ownership). The owner is the thread that last began an engine frame: the one claim point is a detour of
    `Renderer::Begin` (SE 75460, AE 77245; `RenderGraph/Frame/FrameDriver.cpp`), whose only callers are the main frame, the
    loading loop and the logo's movie tick. `FrameAnchors::ClaimRenderOwnership` moves the graph's frame upload instance with
    it ([p5/loading-screen.md](engine/loading-screen.md)). `Run` checks ownership under the anchors' mutex, which a claim takes
    too. Per-Present work that feeds an anchor checks the same query (texture streaming's `FrameTick`, Scaleform's capture,
    Bink's tick, `PublishedResources`' thread check).
-   **The hazard rule.** After the late anchors (`PostProcessing`, `Upscale`, `Tonemap`, `FrameGeneration`, `Present`, `Overlay`,
    `HDROutput`, `Capture`) have run an epoch, `Run` calls the late-epoch hook, which Upscaling installs in `PostPostLoad`
    (`FrameAnchors::SetLateEpochHook`, `Upscaling::SeparateFromGraphEpochs`). An upscaler, frame generation or the present can
    follow these, and none may run directly behind a graph epoch (above, "Hazard: external Vulkan work directly after a graph
    epoch"). The earlier anchors are followed by the engine's own draws. The anchors' core calls no feature.
-   **Imports.** An import is kept while its D3D11 texture stays the same, and replaced when it changes. A feature texture that
    is destroyed or renamed is dropped with `FrameAnchors::ReleaseImport(id)` (`cs.d3d11.<name>`): the anchors build again
    without it, and the texture goes through `ReleaseAfterD3D11`.
-   **Not shared with DCLF.** DCLF keeps its schedule (`Schedule/Frame.cpp`, `Api/Passes.h`): its passes depend on its scene
    revisions and recorded shapes. Anchors are the thin layer for every other feature. DCLF's imports and the anchors' imports of
    the same engine image are separate graph resources; that is safe because they never share an epoch.

### Failure isolation

A graph mode has no other path for an epoch's work, so a failure stops the game (`RenderGraph::Fatal`) with the epoch's label and the
error, in every build.

-   **What fails.** An epoch's graph can fail to build (a client's `registerResources`, a pass's `Declare`, the compile) or to
    prepare (a pass's `Prepare` or `Record`, or a bindless view it resolves that its resource does not have).
-   **A stage's build.** The message names the clients of the failed build (`FailBuild`, `FrameAnchors.cpp`).
-   **Where it is raised.** At the failed epoch's submission (`TryExecuteEpoch`), or before it at a frame's adoption point
    (`RenderGraphRuntime::PollEpochFailures`) or at the build's poll. A failed GPU wait or a lost device stops the host's thread and
    is raised the same way.
-   **An epoch with no graph.** Until the first world frame ends, an epoch with no graph is built at its submission. Afterwards every
    build is staged, so a submission without a graph is fatal too.

### The setup template

Every port sets up the same way:

```cpp
// SetupResources: Port<T>::BeginSetup is the prologue. It returns null outside graph mode or once set up, and is fatal when the
// graph does not run. Then programs, resources and the client. Every setup factory (RunGate::Create, Declare*, the graph
// textures) is fatal when it cannot make what it is asked for, so a port checks none of them.
bool ORGFoo::Setup()
{
	if (!BeginSetup())
		return IsActive();
	auto state = std::make_unique<Impl>();
	// ...
	impl = std::move(state);
	return true;
}
```

-   `Register` may be called before CS's first constant upload, also by a client that reads the shared constants (above).
-   A resize needs no call: the anchors follow the twins' resize generation.

### Per-run work, one-shot passes and the executed signal

Three primitives replace the per-port workarounds (mismatch counters pushed into `Revision`, `prepared` atomics set in `Prepare`,
fill and clear frame counts). A pass's revision stays a function of what it was made with, so its recording is kept.

-   **Run gates** (`src/RenderGraph/RunGate.h`, over ORG's `org::RunGate` in `Render/RunGate.h`). A dispatch or draw that runs on some runs of its anchor only records
    `RunGate::Dispatch` (`ComputeProgram::DispatchIndirect`) or a `RasterProgram::DrawDesc` with `indirect` set to the gate's
    latch and offset. The group or vertex counts are in a latch block, so a zero there does no work. List the gate in
    `ClientDesc::gates`: each run of the client's anchors closes it before any commit, and the commit opens the entries this run
    does (`OpenDispatch`, `OpenDraw`). An inactive client, or a commit that opens nothing, therefore costs a kept recording with
    no work, and never repeats an older run's counts. A copy has no indirect form: one that runs on some runs only is a raster
    copy through a gate, or a separate one-shot pass.
-   **One-shot passes** (`PassDesc::once`). A clear, an upload or a fill. The pass is in its anchor's graph until one run with it
    has been submitted, then the graph is built again without it. A new registration of the client has them pending again.
    A reset is a declared texture's renew count instead (a History version is born cleared). The anchor runs while one is pending, even with no active client. Its
    work must give the same result if it ran twice. The helpers in "Pass helpers" below make the clear and the upload.
-   **The executed signal** (`ClientDesc::executed`). Called on the render thread after a run whose epoch was submitted with this
    registration's passes in its graph (built from this registration, or from a later `Refresh`) and whose commit ran.
    What that commit wrote is then in a submitted execution, and every later GPU use of the client's resources is ordered after
    it. Use it for work that counts as done once it ran (a regenerated table, a history reset), instead of counting frames.

How the anchors know: every `Publish` of the clients has a serial, each client remembers the serial that first held its passes as
they are now, and an anchor graph's build records the serial it was made from. A run's commit reads that serial, so it compares
two numbers instead of watching passes prepare.

-   **Retired gates.** A registration that leaves (`Unregister`, a `Register` that replaces it with other gates, a client dropped
    by an epoch failure) keeps its passes in the graphs built before it left, and those passes replay whenever another client
    runs the anchor. The anchors keep its gates and close them at every such run, until each of its anchors is built from a
    snapshot without it. So an old pass never draws with open entries or reads latch slots nobody wrote for that run.

Who writes a run's latches and gates: one thread per lease, the one holding the lease's write window (ORG's
`org::LatchBlock` class comment has the full rule).

-   A stage's staging run: the render owner, from `OpenInputs` at `FrameAnchors::BeginFrame` to the stage's commit
    (`SubmitSegment`) or `DropStaged`. Every tap's client commit, `StageInputs` and `RunDraws::Commit` write it there.
-   A run's own copy: the render owner, inside `CommitTicket` from the copy's reset to the end of `beforeSubmit`. The DCLF epoch
    commits and the stage's `CopyStableRun` write it there.
-   A live epoch's kept copy: the host's thread clears it in `PrepareTicket`. The ticket then goes through the host's mailbox to
    the render owner, which writes it in `CommitTicket`.
-   When render ownership changes (park, loading screen, Bink, pausing menus), the new owner takes the staging windows
    (`FrameAnchors::ClaimRenderOwnership` calls `TransferWrites`). The old owner is parked, so the hand-off is ordered.
-   Recorders only read: `At` to locate a region on any thread, and `RunGate::IsOpen` once the run's window closed. A late
    recording worker starts after its commit, so it reads what the commit wrote.
-   Never keep a `RunRef` to write later, and never write from another thread. Take the run from `CurrentRun()` or
    `RunGate::Current()` inside the window. `ORG_LATCH_OWNER_CHECK=1` logs a write from the wrong thread, 2 logs every distinct
    place with its stack, and 3 also ends the process.

### Joining, running and withholding

The one pattern for a family that computes the engine's work and draws it on the graph (sky, water, blood, ImageSpace, Bink,
Scaleform):

1.  **Declare at setup** with `Frame::DeclareClient` (DCLF's families: `Family::Client::Declare`, from their `Family::AddSetup`). A
    frame revision registers the client, the setup's graph build holds it, and both happen before the first world frame. A registration
    that changes every frame rebuilds every frame: register once, gate per run.
2.  **Check before a run** with `FrameAnchors::Place(id, anchor)`: whether an open stage holds the client and its schedule has it on.
    When not, nobody draws the batch, so it is a tap error that names the client (`Family::HeldForBatch`).
3.  **Run** with `FrameAnchors::Run(point)`, which returns a `RunResult`: `RunStatus::Ran` (submitted), `Idle` (nothing active,
    or no stage takes the tap), `Refused` (not the render owner, or no runtime) or `Failed` (the epoch failed; its clients
    are dropped at the next poll). It converts to true only for `Ran`. Anything else: the work is not drawn this frame, which is an
    error (DCLF's families report it in `RunClient`).
4.  **Count it done** in the client's `executed` callback, which runs only for a run that was submitted with this registration's
    passes in its graph. It is the standard signal that the work reached submission.

#### Engine draws in graph mode

In graph mode the engine's context (the guest or native handle) keeps every bind and drops every draw and dispatch
(`src/RenderGraph/Engine/Flush/Flush.h`). So work no client takes is not drawn. The engine draw census names each dropped
draw once per caller chain. With `CS_ORG_ENGINE_DRAW_TAP=1` each one is a tap error. A draw of grass or tree LOD groups
(`DrawInstancedTriShape`) always is. A game draw outside the engine's draw
functions is a tap error by default; `CS_ORG_ENGINE_CENSUS_TAP=0` logs it instead.

### Rebuilds during play

Every graph build runs on the render thread at a build point, and each epoch's graph builds every extension made into it. A
rebuild of one epoch therefore costs every one of those extensions' gathers.

**What the logs showed (2026-11-11, before the fix).** `1111-131713-p35-p5-all-census-misc-fin`: 394 `built again` lines in a
four-minute tour, 31.6 s of synchronous builds. 332 of them came in 13 bursts that rebuilt every epoch (about 30 graphs each), and
273 builds took over 50 ms: each one gathered `cs.dclf.main-opaque` and `cs.dclf.shadow` (about 100 ms each in Dev-Fast) although
only Drawcall Limit Fix's epochs take those passes. `1111-144513-...-nudge3`: the first world frame after `coc Whiterun` built 28
epochs at about 120 ms each, after five shadow maps were imported. The causes, from the code:

-   Drawcall Limit Fix adds its extensions again whenever their resources change: the main resources (`Main-pass graph
    resources`), the shadow resources, each imported shadow map (`shadow map N imported`), new shadow view slots (`shadow view
    slots: N grown to M`) and the views' targets. `GraphHost::AddExtension` rebuilt every graph for each.
-   A published resource (`'X' published to every epoch's graph`: 66 in that run, most of them engine targets published on a
    reader's first request) added `cs.org.published-resources` again: every graph.
-   A frame-anchors import (`cs.d3d11.*`, engine depth) rebuilt every anchor epoch, added or released.
-   Clients registering, refreshing, arming one-shot passes and one-shot passes that ran rebuilt their own anchors' epochs. These
    are the small bursts (41 bursts, 62 builds).

The buffers Drawcall Limit Fix grows "as graph work" are versioned buffers: a new version needs no rebuild. What rebuilds next to them is the shadow view slots' growth, which makes new per-slot buffers the
shadow passes declare.

**What changed.**

-   Every request names its cause. The log line is `GraphHost: epoch N's graph built again (build B) in T ms; the other epochs'
    graphs kept; why: <reason> (xcount); ...`, and a build point that builds several graphs adds `GraphHost: K epochs' graphs built
    at one build point in T ms`. Reasons: `extension 'id' added again`, `frame anchors: client 'id' registered`, `frame anchors:
    import 'id' added`, `Drawcall Limit Fix's graph conditions changed`, `its alias placements are
    in a pool another epoch's build grew`, `shader reload: pipelines staged`, and others.
-   Drawcall Limit Fix's extensions are made only into their own epochs' graphs (`AddExtension(id, factory, epochs)`,
    `Draws::ExtensionEpochs`): main into the main epochs, shadow into the shadow epochs, a view into its epochs and the main epochs
    hosting them. Adding one again rebuilds only those. In a graph of one epoch they make only that epoch's passes
    (`GatherScheduled`'s graph epoch), so an epoch's rebuild costs its own passes, not the whole frame's.
-   A new frame-anchors import rebuilds only the graphs that looked its name up (`RenderGraph::LookedUp`,
    `GraphHost::RequestRebuildFor`); a reader registering with it rebuilds its own epoch anyway.

**What remains, and why it stays synchronous.**

-   A replaced published resource or import (a resize, a released engine target) rebuilds every graph that holds it: every graph
    registers it, and a graph not rebuilt would keep the old resource alive (an import names DXVK's image, which goes with the
    D3D11 texture).
-   Drawcall Limit Fix's own resource changes rebuild its epochs: new resources need new passes to declare them. Shadow view slots
    grow to the views counted (not with headroom), since every slot holds the scene's casting bound.
-   Client registrations and one-shot passes rebuild their anchors. A port that registers per event should register once and
    gate per run (Phase 5 rule).
-   A producer must not replace what it published during play. Terrain Shadows made new textures for each worldspace's
    heightmap and published them again: `1111-151930-p35-p5-all-census-dclf-take-host` logged 53 rebuilds `published resource
    'TerrainShadows::ShadowHeight' replaced` and 25 `... added, which a build skipped` (two worldspace changes, every epoch
    each). It now makes its textures once at the largest installed heightmap's size and copies each heightmap into their
    corner; the readers scale their UVs (`TerraOccSettings::UVMax`). Size a published resource for the session at setup, and
    change its contents with a pass.
-   A rebuild in one epoch can grow a shared alias pool, which rebuilds the epochs placed in it (`its alias placements ...`).
-   Builds stay on the render thread. `GraphHost::BuildInstance` changes services every graph shares (descriptor heaps, the alias
    arena, the upload client) while the host's thread holds still, so building off the render thread needs ORG to make those
    services safe for a concurrent build first. Drawcall Limit Fix's scene epochs (built asynchronously and switched in at the next
    snapshot) are scene data, not graph builds; they cannot carry a graph build as they are. Since each rebuild now costs its own
    epoch's passes, what remains is a few anchor graphs at about 1 to 5 ms and Drawcall Limit Fix's epochs on its own resource
    changes.

### Pass helpers

`src/RenderGraph/AnchorPasses.h` makes a client's common passes from plain descriptions, generalised from Post Processing's chain
builder with the anchor, the pass-name prefix and the order keys as parameters:

-   `Draw`: a fullscreen pixel stage into one target or one mip of it (`RasterProgram`), optionally through a run gate entry.
-   `Dispatch`: a compute program with fixed group counts, a run gate entry, or group counts at a latch offset.
-   `Copy`: a whole texture's first mip into another of the same size and format.
-   `Clear`: a UAV clear to a float or uint value, a one-shot pass by default.
-   `Upload`: a staging buffer into one subresource of a texture, always a one-shot pass (a heightmap, a lookup table).
-   `Bind` lists a pass's push block in the shader's resource order: `Srv`, `Uav` (whole or one mip), `Handle`, `Latch` (an offset
    into the client's latch), `Shared` (the shared constants; `ReadsSharedConstants` then tells the client to set
    `sharedConstants`).

`Builder::Take` returns the `PassDesc`s for `ClientDesc::passes`. Each pass's revision is its immutable spec, so its recording
is kept; per-frame values reach it only through the latch and the gate. Programs add the D3D11 defines themselves ("Raster
programs", Defines); `AnchorPasses::Defines` widens a port's own list.

`ComputeProgram` owns its dispatch command signature (`DispatchIndirect`, from a buffer or a latch region of the run),
and `RasterProgram` its draw signature (`DrawDesc::indirect`). `ShaderBindings::SamplerFromD3D11` (and `CreateSampler` of a
`D3D11_SAMPLER_DESC`) is the one D3D11-to-rhi sampler converter.

### Shared helpers for engine families

What every family that draws the engine's work on the graph needs, in one place each. The families move onto them in their own
lanes; new code uses them from the start.

-   **Programs: the program service** (`src/RenderGraph/ProgramService.h`, `RenderGraph::Programs`). Every graph program is built
    there, several at once on CS's executor. A program keyed on frame variables or observed state is declared with
    `Frame::DeclareProgram` (`Frame/Declare.h`) or `Frame::ProgramSet`: its builds gate the next revision, so a revision starts only
    once its programs are built. A fixed program is queued at setup, and CS's setup joins the batch once. A failed build is fatal.
    The render thread never builds a program and never waits for one in a frame.
-   **Per-run CPU data: `RenderGraph::AcquireStaging`** (`src/RenderGraph/FrameStaging.h`). An oversize region of ORG's frame
    arena (`FrameArena::AcquireOversize`): a chunk of its own, at offset 0, of at least the size asked for. It goes back to the
    arena when the recording that retained it is done, and a steady frame reuses the freed chunks. The engine constants' upload
    ring takes its chunks the same way. `RenderGraph::RunSlots<T>` (ORG's `org::RunSlots`, `Render/RunSlots.h`) hands one immutable frame object per run from the commit
    (`Store` at `GraphHost::CurrentRun`) to `Record` (`Take` at `RecordingContext::Run`), which retains it. A pass without a
    revision is prepared again after the commit, for the same run, so its Take finds the object.
-   **Main-thread tick: `RenderGraph::Engine::MainTick::Add(name, callback)`** (`src/RenderGraph/Engine/MainTick.h`). Runs on the
    main thread after Main::Update's frame-job wait (SE 34554, AE 35409), the frame's jobs done. One detour for every user;
    SKSE tasks run on job threads, so this is the main-thread point.
-   **Fallback logs: `Util::ReasonLog`** (`src/Utils/Logging.h`). `Report(reason, detail)` logs the first time of each reason
    under one prefix and counts the rest (`Count`). For what can happen every frame.
-   **Engine startup: `RenderGraph::Engine::InstallGameHooks`, `Reserve`, `Setup`** (`src/RenderGraph/Engine/Engine.h`). The
    one call each from `Hooks::Install` and `State::Setup` into the engine subsystems; a new subsystem is added there.
-   **Engine draw families: `DCLF::Family`** (`src/Features/DrawcallLimitFix/Core/Engine/Family/`). What a family that computes the
    engine's draws of a batch needs (the sky, the water, the shadow masks and the screen blood use it):
    - `BeginBatch()` at each batch: once a game frame it runs `GpuResources::Frame().BeginFrame()` (dropped leases, DXVK's buffer
      moves), which grass and tree LOD otherwise ran alone. A family leases its buffers at each batch, so it follows a move by itself;
      whoever keeps refs across frames reads the moves with its own cursor (`MovedSince`).
    - `LatchGeometry` (both buffers leased, the index range checked to its last byte and the stride against them, a triangle list only; an odd range's last index word reads 2 bytes past the buffer, inside DXVK's padded allocation; a refusal's numbers in its detail), `LatchViewport`
      (the camera's depth range less the depth bias mode's offset), `SlotTexture` (an
      import, a published export refused, an empty slot a null view of its declared kind: `GpuTextures::NullOf`), `SlotSampler`,
      and `ResolveHeader`, the one header resolver (a published resource's id first, else a D3D11 view's import or the kind's null
      view, a D3D11 buffer refused).
    - `EngineDrawPrograms`: a family's programs keyed by `ProgramKey` (descriptor and its stage, the engine's blend, depth-stencil and
      rasterizer objects, the formats, a variant, write-masked targets), described from `Pipeline::FindBlend`, `FindDepthStencil`
      and `FindRaster` and ShaderCache's defines, built by `ProgramCache`: null while building. The draw is then left out, and a load hold waits for it.
    - `RunDraws` (`DrawStorage.h`): the runs a client's commits stored, with the storage their draws' constants and counts are in. The
      commit takes storage that holds the whole run, larger than the last when needed, and the pass reads the run at execution. So a
      family has no draw limit, and more draws never register its client again.
    - A run's leases and imports (`Run::owners`) go with the submission that reads them: the client's commit hands them to
      `FrameAnchors::HoldForRun`, and they are let go once the GPU is done. `RecentOwners` keeps the last two frames' besides, only so
      the registries, which hold them weakly, do not import the same resources each frame.
    - `RunClient(family, client, anchor, pending)`: the run of a batch's client, a tap error for any status but `Ran`.
    The pattern, per batch: the draws computed, `Client::CanTake` before the run, `RunClient`, and `executed` to count runs that drew.
    - `RefusalLog`: why a draw or a batch is not drawn. Nothing else draws it, so a report is a tap error (`Refused`) that names the
      family and the object. The exception is a draw that only lags (its program still builds, or its texture still streams in): it is
      logged once, drawn once ready, and waited for by the load hold (`LoadHold::NoteLag`).

## Raster programs

`RasterProgram` (OMS `Programs/RasterProgram.h`; CS's `src/RenderGraph/RasterProgram.h` forwards to it) is `ComputeProgram`'s raster twin, for fullscreen vertex and pixel shader
passes on ORG render passes. It replaces `PostProcessing/RasterPass` and the pixel-shader passes in Upscaling and Effects11 as
they are ported.

-   **Compile.** Both stages compile with DXC through the same path (OMS `Programs/ProgramBuild.h`, shared with `ComputeProgram`; CS sets its environment in `Programs::InstallEnvironment`, `src/RenderGraph/ProgramService.cpp`):
    ORGModuleServices' shader store, SPIR-V, BasicRHI's bindless ABI. The default vertex stage is `ORGModuleServices/FullscreenVS.hlsl`,
    a three-vertex triangle with `TEXCOORD0` as in PostProcessing's `fullscreen.hlsli`.
-   **Defines.** Compute and raster programs get the defines `Util::CompileShader` gives the D3D11 build, after their own:
    CS's common shader defines (`Util::GetCommonShaderDefines`), the stage's (`COMPUTESHADER`, `VSHADER`, `PSHADER`), `WINPC`
    and `DX11` (`ProgramBuild::WithCommonDefines`). A dual-target shader then compiles the same permutation on both paths. A
    name the program already gives is not added again. They are resolved once at `Load`, so a hot reload keeps them.
    `Desc::commonDefines = false` opts out (the FX runtime's generated stages, which Effects11 builds without them).
-   **State.** `Desc` gives up to eight colour targets, each with its format and `rhi::BlendAttachment`, an optional depth format
    and `DepthStencilState` (off by default), the `RasterState` (no culling by default) and the push-block size. The push block is a
    `cbuffer` at b0 that both stages read.
-   **Draw.** A pass declares its targets (`RenderTarget`, a mip or slice through `RtvView`) and depth (`DepthRead` or
    `DepthReadWrite`), then calls `Draw` at record time with the declared views, load ops and clear values, the viewport, and the
    constants. The viewport is the render area, so a mip's size is set there.
-   **Hot reload.** As for compute programs: registered with the pipeline registry with both sources as dependencies.
-   **Blend factor.** A kept recording fixes the blend constants, so a factor that follows a setting cannot be one. The ORG
    COD Bloom upsample, which D3D11 blends by `D3D11_BLEND_BLEND_FACTOR`, returns the factor in alpha and blends by `SrcAlpha`
    with alpha masked out of the write (`ORG/ORGCODBloom.cpp`).
-   **Not covered yet:** a viewport smaller than the render area, or a separate scissor, waits for P0.4.

## ImGui on the graph

In graph mode, CS's ImGui frames are drawn by a render-graph pass instead of `imgui_impl_dx11`
(OMS's `ORGModuleServices/ImGui/ImGuiBackend.h`, behind CS's adapter `src/RenderGraph/ImGuiBasicRHI.{h,cpp}`, chosen in
`src/Menu/ImGuiRenderer.{h,cpp}`).

-   **When.** `imgui_impl_dx11` draws the first frames: the graph starts after the menu. Once the runtime is active with the
    `Overlay` anchor's epoch (reserved in `Menu::Init`), the next `NewFrame` shuts the D3D11 backend down and installs the
    graph's. ImGui then creates its textures again for it. If the graph fails or a frame cannot be drawn, the D3D11 backend is
    installed again for the rest of the session.
-   **Target.** The render target bound when the overlay draws. That is the engine's framebuffer (`EngineTarget(kFRAMEBUFFER)`),
    or HDR's UI texture, which is imported as `cs.imgui.target`. A new target refreshes the client.
-   **Textures.** ImGui's own textures use 1.92's protocol (`RendererHasTextures`):
    - The font atlas pages are BasicRHI textures that the backend creates, updates by rectangle and destroys. The graph does
      not track them: the pass records their copies and barriers itself, and the shaders read them by descriptor index.
    - D3D11 views used as `ImTextureID` get a descriptor at commit time. Icons and cursors use their ORG copies, made from the
      pixels `IconLoader` keeps (`IconLoader::OrgBinding`; one view per mip, as `ViewForSize` picks). Any other view (a preset
      screenshot, a feature's debug view) is DXVK's image imported by `DCLF::GpuTextures::ResolveBinding`.
-   **Per frame.** The client's commit copies the vertices, indices and texture rows into one host-visible staging buffer, a
    `LatchBlock` from a small pool. It stores the frame for the host's current run. The pass takes its run's frame at record time
    and keeps it, with its textures and descriptors, until the recording's GPU work retires (`RecordingContext::Retain`). The
    staging buffer then goes back to the pool. The vertex stage reads the geometry by index (`ORGModuleServices/ImGui.hlsl`). Each
    command gets its own scissor (`SetScissors`) and push block.
-   **Not drawn.** Draw callbacks (`ImDrawList::AddCallback`), which are D3D11 code. `ImDrawCallback_ResetRenderState` needs
    nothing. The screenshot editor's opaque preview blend is the one callback CS has: its preview is alpha-blended on this
    path.

## Shader bindings for ported passes

A feature shader that still has a D3D11 path builds for both from one source: `Common/OrgResources.hlsli` turns its resource
list into register declarations under FXC, and into push-block handles and descriptor-heap fetches under DXC
(`CS_ORG_BINDLESS`, which `ProgramBuild` defines for every ORG compile). How to write one, the limits and the checks are in
[shader-workflow.md](./shader-workflow.md), "Dual-target shaders".

On the C++ side (`src/RenderGraph/ShaderBindings.h`, over ORG's `Render/ShaderBindings.h`):

-   **The block.** A struct that mirrors the shader's push block: one `ShaderBindings::Handle` per resource entry in list order,
    then the `PUSH` structs as `alignas(16)` members. `ShaderBindings::Words<Block>()` is its size for `constantWords`, checked
    at compile time against the 32-word limit.
-   **Handles.** At record time from the pass's declared views: `a_recording.Index(token)`. A `CBUFFER` entry is a declared
    `PassBuilder::ConstantBuffer` use. Samplers are not graph resources: `ShaderBindings::CreateSampler` at setup returns an
    owned binding, kept as long as the program, whose `Index()` is the handle.
-   **Push.** `ComputeProgram::Dispatch(a_recording, ShaderBindings::Data(block), x, y, z)` binds the program, pushes the block
    and dispatches. Raster passes give `ShaderBindings::Data(block)` as `DrawDesc::constants`.
-   **DXIL.** The ORG expansion compiles to DXIL unchanged (`tools/check-dual-target-shaders.py` builds both). BasicRHI's D3D12
    layout already matches it: the program's push range (set 0, binding 0) becomes root constants at `b0`, and the root
    signature has `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` and `SAMPLER_HEAP_DIRECTLY_INDEXED` (`rhi_dx12.cpp`). What P7.2 still
    needs on CS's side: the binary format as a parameter of `ProgramBuild::MakeRequest` (SPIR-V is fixed there today, with
    `BASICRHI_SHADER_API_VULKAN`).
## Native mode

`CS_ORG_NATIVE=1` runs without DXVK. CS creates a BasicRHI Vulkan device
itself, the engine's device, immediate context and swap chain are tripwire handles over it, the graph host runs natively,
and ORG presents. A development option: the DXVK build stays the default. The code is in `src/RenderGraph/Engine/Native/`.

### Startup

Each stage logs one `[ORG native] stage <n>: <name>: ...` line, so a start that stops shows how far it got:

1.  **switches** (`SKSEPlugin_Load`, right after `CommunityShaders.env`): a conflicting switch (`CS_NATIVE_D3D11=1`, `CS_ORG=0`,
    `CS_ORG=features`) is a startup error. So is Drawcall Limit Fix off (`CS_DISABLE_FEATURES` naming `DrawcallLimitFix`, or
    `CS_DCLF=0`), in both graph modes: the engine's draws are dropped there and DCLF draws the world.
2.  **checks** (`Hooks::InstallEarlyHooks`): DXVK is not loaded (`DxvkLoader::Load` skips it), no DXVK DLL is in the
    process, and the RenderDoc feature is off.
3.  **device** (the game's `D3D11CreateDeviceAndSwapChain`, SE 75589 / AE 77396, through CS's hook): `rhi::CreateVulkanDevice`
    on the adapter the game enumerated (its LUID), on descriptor buffers, with every supported core feature but
    robustBufferAccess and sparse binding, robustness2's null descriptors, and the Vulkan 1.2 features the graph asks
    DXVK for (memory model device scope, separate depth/stencil layouts, variable descriptor counts). This is the one place
    a D3D12 device would be made (`CreateBasicRhiDevice`).
4.  **swap chain**: a BasicRHI swap chain on the game's window, borderless only, and the back buffer.
5.  **handles**: the native services are installed (`Tripwire::SetNativeServices`) and the engine gets a device, a context
    and a swap chain handle. The engine writes them into `RendererData` +0x38/+0x40, window 0's swap chain (+0x60 from
    `RendererData`'s window table) and the device and context globals (SE 524729 / 524771, AE 411348 / 411391) itself.
6.  **engine init** (CS's InitD3D hook): those fields are checked to hold the handles.
7.  **render graph** (`State::Setup`, `RenderGraphRuntime::Initialize`): the host runs on BasicRHI's device.
8.  **first present**.

### What the handles do

A native device handle answers through the native services instead of failing:

-   **Textures** (1D, 2D, 3D): a BasicRHI image, or a graph-owned texture once the graph is up. Its initial data goes in
    through the context's route below (a graph-owned texture's through ORG's external client, which leaves its state in its
    ledger), and a host-made image rests in Common (GENERAL on Vulkan). Typeless formats are made in the format their binding implies. A
    STAGING texture is a buffer in readback or upload memory, each subresource at a 512-byte offset with 256-byte rows. A
    DYNAMIC texture is an image plus such an upload buffer, which Map hands out and Unmap copies in. Multisampled textures
    are not built (logged once, `E_NOTIMPL`).
-   **Buffers**: a BasicRHI buffer, in readback memory with CPU read access, in upload memory when it has contents or other
    CPU access, else device-local.
-   **The context's resource work**: `Map`/`Unmap` (buffers and staging textures in host memory; a read or a write waits only
    for the context's own GPU work that last used the memory, `DO_NOT_WAIT` returns `DXGI_ERROR_WAS_STILL_DRAWING`,
    `WRITE_NO_OVERWRITE` never waits), `UpdateSubresource`, `CopyResource`, `CopySubresourceRegion`, `GenerateMips` (a
    compute mip chain with ORGModuleServices' `GenerateMips.hlsl`), `ClearRenderTargetView`, `ClearDepthStencilView` and both UAV clears.
    They are BasicRHI commands on both backends. Once the graph is
    up each goes through ORG's external client when the call is made: an image the graph tracks takes its barriers from its
    ledger, every other resource moves from Common into its command's state and back. Before the graph is up they go on the
    context's own lists. Nothing waits for the GPU unless Map needs the memory. `Flush` does nothing.
-   **Wrapped port resources**: `RenderGraphRuntime::WrapTexture` and `WrapBuffer` make native handles over the port's own
    BasicRHI image or buffer (the image moved into GENERAL, uploaded or zeroed), so `GraphResources::ExportTexture`, the
    engine targets, textures, buffers and texture streaming work as they do on DXVK. A port's handle that wraps a native
    handle reaches the same record.
-   **Texture streaming**: the native device makes the streamer's shells (`Native::CreateStreamShell`, a texture handle
    without storage and its SRV) and answers the `dxvkStream*` calls (`Native::StreamEnableView` and the rest).
    `DescribeResource` reads a shell through its window. The gone callback runs when the shell's SRV is released. Engine
    draws do not read shells natively, so binds stay 0 and the missing callback never runs: DCLF schedules every window.
-   **Format swizzles**: a format BasicRHI stores as another (A8 as R8, the 16-bit packed formats) is described with the
    swizzle its views add, so graph imports read the channels the format names.
-   **Commands outside the graph**: `RenderGraphRuntime::EmitCommands` records the client's BasicRHI commands into a command
    list of native mode's own and submits it on the graphics queue at the call, with the client's timeline waits and signals,
    between full memory barriers, on Vulkan and D3D12. `EmitExternalCommands` (Vulkan command buffers) is refused. Work that
    belongs to an epoch is a pass recorded at execution, recorded inline.
-   **Device features**: every supported core and Vulkan 1.1-1.3 feature (but robustBufferAccess, sparse binding and
    protected memory) is enabled, as DXVK enables them; DCLF's counted indirect draws need `drawIndirectCount`.
-   **Binds**: the native context stores what D3D11 code binds (shaders, shader resources, constant buffers, samplers, compute
    UAVs, render targets and depth, blend, depth-stencil and rasterizer states, viewports, scissors, input layout, topology,
    vertex and index buffers) and its getters answer it, so readers such as DCLF's main-pass capture (`OMGetRenderTargets`)
    work. `ClearState` clears them.
-   **State descriptions** are stored as D3D11 and DXVK store them: blend targets copied from the first without independent
    blending and given the default factors when blending is off, depth and stencil defaults when those are off, valid sampler
    addresses and anisotropy. GetDesc then answers what the pipeline conversions expect.
-   **Buffers in imports**: `DescribeResource` describes a native buffer as DXVK would (its Vulkan buffer, size and device
    address), and a shader resource view of a native image with its own mips, slices and depth aspect.
-   **Private data**: a native handle keeps `SetPrivateDataInterface` objects and answers `GetPrivateData` for them, so
    `AttachGraphResource` and the pipeline descriptions' tokens work; other GUIDs answer `DXGI_ERROR_NOT_FOUND`.
-   **Context queries**: `End` marks the context's work submitted so far, and `GetData` answers `S_FALSE` until it is done on
    the GPU. Nothing is measured: events are done, occlusion counts 0 samples, timestamps are 0 and disjoint.
-   **Queries**: `CheckFormatSupport` and `CheckFeatureSupport` (threading, doubles, format support 1 and 2, the D3D10.x,
    D3D11 and D3D9 options, architecture, min precision) answer from BasicRHI's format support. The context answers
    `ID3DUserDefinedAnnotation` with an object that reports no capture tool. The later device, context and swap chain
    interfaces (`ID3D11DeviceContext1`, `IDXGISwapChain3`, ...) are refused without a tripwire line; CS's callers check.
-   **Views, shaders, input layouts, states, queries**: native handles that keep their description (and resource), which is
    what the ports read. A null view description gets D3D11's default for a 2D texture.
-   **`IDXGIDevice1`**: `SetMaximumFrameLatency` goes to the swap chain; `GetAdapter` and `GetParent` answer the adapter
    the game chose.
-   **The swap chain**: `GetBuffer(0)` is the back buffer (a native texture); `ResizeBuffers` resizes the swap chain and
    makes a new back buffer; `GetFullscreenState` says windowed, and `SetFullscreenState` and `ResizeTarget` change nothing.
    It is made SDR with the frame latency through `Engine::ConfigureSwapchain`. HDR Display switches its colour space through
    `Native::SetSwapChainColorSpace`, since the handle answers no `IDXGISwapChain4`.
    `GetContainingOutput` is the game adapter's output on the window's monitor.

Everything else on the device, and every context method, is a tripwire: logged once per call site, failed. A call from
another plugin is an `[ORG native] <module> calls ...` error line ("Calling D3D11 in the DXVK-free build" in
[org-extension-api-notes.md](./org-extension-api-notes.md)). `globals::d3d::device` and `context` are the native handles,
so CS's own remaining D3D11 calls show up the same way, with CS's module offset.

The graph imports a native texture as it imports a DXVK image: `RenderGraphRuntime::DescribeResource` answers from native
mode's records (`Native::DescribeResource`), and `FrameAnchors`' engine imports do not unwrap native handles.

### Present

`Native::Present`, on the swap chain handle's Present (the end of CS's Present chain), on the presenting thread under the
engine's lock: wait until the slot's last copy is done, record a copy of the back buffer into the acquired swap chain image
(Common to CopySource and back, Undefined to CopyDest to Present), submit it on the graphics queue with a timeline signal,
and `rhi::Swapchain::Present` on that point. The graph gives the back buffer back in Common on the graphics queue, so the
copy is ordered after the frame's last write by submission order. No DXVK queue is involved.

### The host

In native mode `RenderGraphRuntime::Initialize` takes `Native::Device()` and resolves no DXVK export. The host has no queue
boundaries, no in-stream or external epochs and no stream points. A pass recorded at execution is recorded inline into its epoch's own command
list (`org::GraphHost::SetInlineAtExecution`). Its submissions go to BasicRHI's queues directly
(BasicRHI's queue lock orders them against the present's). `ReleaseAfterD3D11` keeps an owner until the graph's
submissions made before its release have retired (the host's retired callback). DXC loads from CS's runtime directory
(`Native::RuntimeDirectory`, `CommunityShaders/bin`). `WrapTexture` and `WrapBuffer` make native handles over the graph's
image or buffer (`Native::WrapTexture`, `Native::WrapBuffer`), so the ports that export ORG resources to D3D11 readers work as
they do on DXVK. At the window's close presents stop; the device and the graph are
left to the process exit (no DXVK teardown callback).

### Native mode on D3D12

`CS_ORG_NATIVE_BACKEND=d3d12` makes the native device with BasicRHI's D3D12 backend (`CreateBasicRhiDevice` calls
`Engine::CreateD3D12Device` on the game's adapter) and records it (`RenderGraph::Backend::SetActive`), so the runtime
shaders build to DXIL. The rest of native mode is the same code, except:

-   **The context's work** is the same BasicRHI route as on Vulkan. D3D12's imports of images resting in Common are
    exclusive.
-   **Descriptions for imports**: `DescribeResource` puts the `ID3D12Resource` where the `VkImage` or `VkBuffer` goes, with
    a buffer's GPU virtual address and no Vulkan format. `ImportDxvkImage` imports it with `rhi::dx12::import_resource`.
    D3D12's Common layout cannot be a render target, depth or UAV, so a texture resting in Common is imported for
    exclusive use (the graph moves it into each pass's layout and back), not Common-only.
-   **Present** waits on the swap chain's frame-latency waitable object first: D3D12's Present does not block for it.
-   **Queue sharing**: BasicRHI's queue sharing hooks are not installed (no Vulkan queue lock).
-   **Drawcall Limit Fix** draws the main view's Lighting geometry (Z-prepass and colour) with its pulled builds and plain
    counted draws only. Its layouts are root constants alone; a pulled build reads the pass's frame record itself (preprocessed,
    then `FrameSource::Rewrite`), and its stages are reflected from DXIL (`DxilStages`). D3D12 sets no DCLF switch: DCLF reads the
    device's indirect-command features at setup, and without pipeline sets it draws colour with plain draws only. Shaders read DCLF's buffers through buffer view refs (`DeviceLoad`, `Common/DeviceRef.hlsli`: a raw view's
    heap slot and a byte offset, BasicRHI's `Device::GetBufferViewRef`), the same code on SPIR-V and DXIL.

cs-test configs: `native-d3d12-tour`, and `native-validation` with the debug layer and GPU-based validation.

### Memory write validation

Memcheck (`BasicRHI::MemCheck`, `extern/BasicRHI/memcheck/`) checks that each pass writes only what it declares. It is built
with `CS_ORG_MEMCHECK` (on in Dev-Fast and ALL, off in the Release and PR presets) and does nothing until `ORG_MEMCHECK` turns it
on, in native mode on Vulkan only. `src/RenderGraph/Validation/Memcheck.cpp` installs it on the device in `NativeDevice.cpp`,
right after the device is made: the layer replaces the device's table, logs every command list's copies, clears and attachment
writes, and reads the pass annotations ORG attaches to each list (`Render/Validation/Memcheck.h`).

-   `ORG_MEMCHECK=guards`: ORG's allocator leaves `ORG_MEMCHECK_GUARD` bytes (4096) after every allocation in its blocks. The
    layer fills them with a pattern that names the allocation and hashes them on the GPU once per frame, at the present. A
    damaged pad is read back and reported with the allocation it follows and the one above it. Each list's commands with an
    exact destination (copies, clears, attachments) are checked at submission against the pass they are recorded in. Execution
    is unchanged.
-   `ORG_MEMCHECK=content`: the same, and while armed (`ORG_MEMCHECK_FRAMES=<from>-<to>`, or the test command
    `org.memcheck=<frames>`) every submission goes through a serializer thread that runs one list at a time, waits for it and
    hashes every device-local buffer in 4 KiB tiles. A tile that changed without a declared write of that range is a finding.
    The graph runs one pass per batch and no async compute (`onePassPerBatch`, `useAsyncCompute`), so a finding names one pass.
    Armed frames take seconds each.

Findings are log lines, `[MEMCHECK] error: <kind> in pass '<pass>' ...` (the first of each kind, pass and resource, the rest
counted), and `findings.jsonl` and `summary.json` in `CommunityShaders-Memcheck\<time>` beside the log (`ORG_MEMCHECK_DIR`).
`findings.jsonl` gets each new finding as it is found, and `summary.json` is rewritten every 300 frames and at exit. cs-test
copies the session folders into the run folder's `memcheck`.
The kinds: `command-undeclared` (a copy, clear or attachment outside the pass's declared writes, or in a skipped pass),
`undeclared-write` (a tile changed outside them), `static-write` (a sealed resource changed), `third-party-write` (the same in
a pass marked third-party), `guard` (a damaged pad), and `unannotated-write`, a warning unless `ORG_MEMCHECK_STRICT=1`, for lists
that declare nothing (work outside ORG's passes). `ORG_MEMCHECK_STOP=first` ends the game at the first error with
`fatal: memcheck: <kind> in '<pass>'`. In a test run, the status report's `memcheck` object has the counts.

`ORG_MEMCHECK_SELFTEST=1` submits one pass that declares bytes 0-4096 of the layer's own buffer and also writes bytes
8192-12288, at the first present (the first armed one in content mode). It logs `[MEMCHECK] self-test found: command-undeclared`
and, in content mode, `[MEMCHECK] self-test found: undeclared-write`; these are not errors. The cs-test config `memcheck`
(`native-vulkan+memcheck`) runs content checks with the self-test; `memcheck-guards` adds guards to another config.

Not covered yet: textures' contents (only their copies, clears and attachments), host-visible memory, pads around committed
allocations and sub-allocators' ranges, native D3D12 and guest mode.

### Known gaps

-   **The ports' D3D11 sides.** Every P4 port makes DXVK objects of ORG resources (`WrapTexture`, `WrapBuffer`,
    `GraphResources::ExportTexture`) and installs tripwire handles that wrap them. In native mode those calls fail, so the
    engine's targets, file textures and geometry buffers are native textures and buffers instead (the native services),
    which the graph imports by their records. What reads them through the context (Map, UpdateSubresource, CopyResource,
    its binds) gets nothing.
-   **Context work.** The engine's draws and dispatches do nothing. A DYNAMIC buffer is not renamed on
    `WRITE_DISCARD`, because no native GPU work reads a buffer except the context's own copies; the graph does not import
    native buffers yet.
-   **HDR**: HDR Display's output is not shown through the swap chain (no `SetFrameSource` in native mode), and the colour
    space is not switched.
    native buffers yet. Copies of a depth-stencil image through staging memory carry the depth aspect only.
-   **HDR**: the colour space follows HDR Display (`Native::SetSwapChainColorSpace`, through `Engine::ConfigureSwapchain`), and
    the output reaches the swap chain through the back buffer: ORGHDRDisplay copies it there on the graph, and the present copies
    the back buffer. Not checked on an HDR display yet.
-   **Upscaling and frame generation**: off (stage 2).

## Tripwire handles

These stand in the engine's `ID3D11*` and `IDXGISwapChain` fields once ORG owns what is behind
them (`src/RenderGraph/Engine/Tripwire/Tripwire.h`). P4.2-P4.6 install them, each for its creation
functions. The engine side of P4.1 (which interfaces the engine asks for, the guest device's pointers) is in
[engine/tripwire-handles.md](engine/tripwire-handles.md).

-   **What a handle does.** IUnknown works (atomic count, Release from any thread). `QueryInterface` answers only the
    handle's interface chain. `GetDesc` returns the creation description, and debug names are kept. Every other method
    logs its caller once per call site (module+offset, with the Address Library ID for the game) and fails with E_FAIL,
    null or zeroed outputs, or zero.
-   **Guest mode.** Made with a D3D11 object (`a_wrap`), the handle forwards every call
    (`CS_ORG_TRIPWIRE_WATCH_ALL=1` also records every forwarded call). Handle
    arguments are unwrapped on the way, so a wrapping device or context passes DXVK its own objects. Each call site that
    passes a handle is logged once (`<Interface> handle "<name>" passed on`): those are the readers not ported yet.
    A handle given straight to DXVK crashes there.
-   **The guest device and context.** Guest mode puts a wrapping device handle and a wrapping
    immediate-context handle in the engine's pointers (the device and context globals, `RendererData` +0x38/+0x40, which
    Scaleform also reads), right after the engine creates its device (`GuestDevice.h`). Ports install handles in engine
    fields only when `GuestContextInstalled()` is true. `globals::d3d::device`/`context` stay DXVK's own objects, so CS
    code that passes an engine field to them goes through `Tripwire::Unwrap`.
-   **Startup order.** The engine makes its render targets (and CS runs `State::Setup`) before the blend table, where
    the guest goes in. The other state tables and the query pools come after it. So the handles for objects made before
    the guest go in at one later point: the hook on `Renderer::Init`'s last call (SE 75445+0x310, AE 77226+0x9C3). It
    wraps the state tables, the query pools and the startup targets once. Objects made after the guest get their handles
    at creation. The order is in [engine/tripwire-handles.md](engine/tripwire-handles.md) ("Startup order").
-   **ORG resource lookup.** `Tripwire::GraphResourceOf(pointer)` returns the ORG resource behind a handle, or behind a
    plain DXVK object that `AttachGraphResource` tagged (private data). A guest handle tags its wrapped object, so the
    lookup also works on what a forwarded getter returns.
-   **Releases.** The last Release drops the wrapped object at once and queues the ORG resource and owner. The render
    thread hands them to `ReleaseAfterD3D11` through `Tripwire::ServiceRetired`, every frame at the frame pace point
    (`RenderGraphRuntime::SignalFramePace`, beside `ServiceD3D11Releases`). A tagged DXVK object queues them again
    when DXVK destroys it (after its last binding is gone), so the GPU memory outlives both.
-   **Report.** A periodic report lists only the sites that are new or were called again since the last one (`(new)`,
    `(+n)`), so it stays short over a long tour. The exit report lists them all. It runs on a joinable thread that `Tripwire::Stop` stops and joins at the
    game window's close, before the exit report.
-   **Generated vtables.** `tools/generate-tripwire-interfaces.py` reads the SDK's `d3d11.h` and `dxgi.h` into
    `TripwireInterfaces.inl`: each method's signature, its forwarding arguments and its failure outputs (from the SAL
    annotations). `TripwireHandles.h` expands that into one class per interface. Every method is an `override`, and a
    class with a missing slot stays abstract, so a list that does not match the SDK fails to compile. Run the script
    again after an SDK change.

## The schedule inspector

To see what the persistent graph executes (batches per queue, the barriers before each pass, and every cross-queue wait with its cause), use the menu's
"Render graph schedule" window or the `communityshaders.schedule` DevBench tool. See [render-graph-schedule.md](./render-graph-schedule.md).

## Switches

Every switch is read once, through `src/Utils/Switches.h` (`Switches::On`, `Off`, `Equals`, `Value`, `Find`, `Number`, `List`,
`Path`): the first read of a name is kept for the session, from any thread, whole at any length. A value comes from the environment,
then a test configuration's `dclf_ini`, then the switches file `CommunityShaders-DCLF.ini` beside the log. New switches go through it, get a row in
the switch table (`kSwitches` in `src/Testing/SwitchRegistry.cpp`) and get a row here. A list switch (names or numbers separated by
commas) is read with `Switches::List`: each item trimmed, empty items left out, case kept. Never parse one by hand.

| Variable | Effect |
| --- | --- |
| `CS_ORG=0` | No feature request and no graph: every feature stays on D3D11. Native mode and guest mode run every engine and CS port; there is no switch per port. |
| `CS_ORG_NATIVE=1` | No DXVK: CS creates a BasicRHI Vulkan device, the engine's device, context and swap chain are tripwire handles over it, the graph runs natively and ORG presents ("Native mode"). A conflicting switch or a feature that needs DXVK stops the start with a message that names it. Logs `[ORG native] stage <n>: ...` per startup stage. |
| `CS_ORG_NATIVE_VALIDATION=1` | With `CS_ORG_NATIVE=1`, BasicRHI creates the device with Vulkan validation (P6.4). |
| `CS_ORG_NATIVE_BACKEND=d3d12` | Native mode's device: `vulkan` (default) or `d3d12` ("Native mode on D3D12"). It needs `CS_ORG_NATIVE=1` and a build with `CS_ORG_D3D12` (default on); without either the graph is off with that reason. With `CS_ORG_NATIVE_VALIDATION=1` the D3D12 debug layer is on, and `SARP_D3D12_GPU_VALIDATION=1` adds GPU-based validation. |
| `CS_ORG_PIPELINE_CACHE=0` | No on-disk pipeline cache. By default the graph's device keeps one in `Data/ShaderCache/v3/pipelines-vulkan.bin` (guest and native Vulkan) or `pipelines-d3d12.bin`, saved a few seconds after each burst of new pipelines; `[ORG] pipeline cache` lines report it. |
| `BASICRHI_D3D12_RESET_TRACE=1` | BasicRHI's D3D12 backend keeps the stack of each command list's last reset, and logs it with the warning for a list reset while it records. |
| `CS_ORG_D3D12_SDK=<version>` | With `CS_ORG_NATIVE_BACKEND=d3d12`: load the Agility SDK of that `D3D12SDKVersion` through a device factory. Its `D3D12Core.dll` comes from `CS_ORG_D3D12_SDK_PATH`, else `Data/SKSE/Plugins/CommunityShaders/D3D12`. Unset: the system's D3D12 runtime. |
| `BASICRHI_VK_CRASH_MARKERS=1` | BasicRHI's native crash markers and fault reports (`VK_AMD_buffer_marker`, `VK_NV_device_diagnostic_checkpoints`, `VK_EXT_device_fault`, whichever the device has) on any BasicRHI device, also the one adopted from DXVK, where `DeviceCreateInfo::enableCrashMarkers` is not set. Read by BasicRHI (`rhi.h`). They mark BasicRHI's own lists; DXVK's markers (`DXVK_DEBUG=hang`, which also enables `VK_AMD_buffer_marker`) cover only DXVK's commands. On device loss the first timeline that reads `UINT64_MAX` dumps them. A test run sets it in its config's `[env]`. |
| `CS_ORG=features` | Request the device features but never create the graph (isolates device-configuration side effects). |
| `CS_GRASS_COLLISION_STATS=1` | Every 120 frames, log the frame's collider and collision-shape counts and the path that ran them (`[GRASS COLLISION] frame N (ORG or D3D11): ...`). |
| `CS_ORG_SSS_KEEP_APART=1` | Subsurface Scattering's `SSS::DiffuseNoAlbedo` is a history texture, born cleared, to test whether it overwrites other memory. |
| `CS_ORG_FOG_DEBUG=<n>` | A diagnostic of Exponential Height Fog's graph path (`ORGExponentialHeightFog`). 1: the volumes ignore the scene depth (no conservative-depth culling); 2: the engine's draws and DCLF's get no volume at t19 and t22, while the graph readers (post-water composite, SSAO composite) still read them by id; 3 and 4: retired (they ran the D3D11 path in graph mode, and handed out volume versions before a run wrote them; the draws get null until a submitted run wrote it, logged as `[ORG] Exponential Height Fog: a run wrote the volumes at frame N`); 5: only the draws that still run on D3D11 get no volume (the t19 and t22 slots Prepass binds), while every DCLF colour draw still reads them; 6: the reverse, every DCLF draw gets no volume (its frame textures give null instead of keeping the captured slot), while the D3D11 draws still read them; 7: the far volume is cleared to no fog every run instead of computed, so every reader sees only the near volume; 8: no temporal history (the volumes neither read nor copy one); 9: every run clears each volume's scattering, conservative depth and both histories to zero before its steps, so the history reads stay but read zeros (the fog looks faint, since 96% of each froxel is the zero history); 10: the same clears as one-shot passes of a second client (`cs.exp-height-fog.reset`): they run at the first run after each build, then again every 600 frames (`FrameAnchors::Rearm`, logged as `debug mode 10 clears the histories again at frame N`). Modes 9 and 10 also turn off the scattering's history check (`historyParameters.w`), so the original symptom shows. Reading them: 9 clean means the history contents are bad, not the reads or the reprojection; 10 clean from the first clear on means bad data got in once (a history read before anything was copied into it) and the blend kept it; 10 going bad again within frames of each clear means the copies keep bringing it in. The fog's textures are versioned, so ORG never aliases them. Outside these modes the scattering treats a history texel that is not finite or is above 65504 (where the half-float integrated volume overflows) as no history, on every path. The first graph frame logs its constants once (`[ORG] Exponential Height Fog: the first graph frame: ...`). |
| `org:refresh[=<graph id>]` | A test command (`src/RenderGraph/Testing/OrgCommands.h`), not a variable: at the next adoption point, the graphs that looked that id up are built again (every graph without one), through `Builds::Ask`. For stress runs. `org:rebuild` builds every graph again. |
| `CS_ORG_VRAM_SOURCE=org` | VRAM attribution (`Vram::Current`, the memory window, `dclf:vram-json`) and texture streaming's budget read the device's memory from BasicRHI (`VK_EXT_memory_budget`: video and system memory, with AMD's clamp flagged) and ORG's allocator by owner label (`Vram/OrgMemory.cpp`), instead of DXVK's heap reports. DXVK's resources are still listed while it is loaded. The JSON's `heapSource` says which applied. |
| `ORG_RELOCATION_STRESS=<n>` | ORG moves n resources marked ReadOnly at each relocation commit: a new backing, a copy, and new bindless indices, to test the follow path. ORG reads it, and `RenderGraphRuntime::Initialize` passes the switch on (`Service::SetStress`). CS marks a resource ReadOnly once its last write was submitted (`RenderGraph::Relocation::Seal`: Terrain Shadows' heightmap, Volumetric Lighting's noise volume). The VRAM JSON's `relocation` object counts moves, ignored moves by reason and retirements; the ledger shows "Relocations awaiting retirement". Screenshots should match a run without it. `ORG_RELOCATION_STRESS_FRAMES=<n>` stops it after n frames: what its moves left behind must be gone from the next block reports (`ORG_BLOCK_REPORT`). While it runs, a few old copies stay, because the resource moves again before every frame slot has recorded the last move. |
| `CS_UPDATE_RATE_CAP=1` | The game thread waits after each update's render half for the next slot of the update-rate cap (Advanced "Update Rate Cap", default 60 per second; `Snapshot::PaceGameUpdate`). Test only until the render thread exists (render-thread roadmap phase 7); the engine's Present still paces the game. |
| `CS_UPSCALE_UNFOCUSED`, `CS_SL_VERBOSE`, `CS_FORCE_FSR_FG` | Upscaling and frame generation diagnostics, read through `Switches`: frame generation and HDR while unfocused (dclf-validation.md), Streamline's verbose log, and forcing the FSR frame generation path. |
| `CS_VK_DRIVER_TRACE`, `CS_VK_PRIORITY`, `CS_VK_CLIENT_PRIORITY`, `CS_VK_SPILL` | The Vulkan driver trace and residency experiments (`Upscaling/VkDriverTrace.cpp`), described in [vram-spill-lab.md](./vram-spill-lab.md). |
| `CS_ORG_TRIPWIRE_LOG=1` | Log every tripwire call site with its count ("Tripwire handles"): `[ORG] tripwire report (<reason>)`, a line per interface and one per site, every `CS_ORG_TRIPWIRE_LOG_INTERVAL` seconds (default 60, 0 = only at exit) when calls changed, and at exit. Without it each site still logs its first call (`[ORG] tripwire: <Interface>::<Method> from ...`). |
| `CS_ORG_TRIPWIRE_WATCH_ALL=1` | Guest resource, view, shader, state and query handles log the first use of every method per call site. |
| `CS_ORG_TRIPWIRE_SELFTEST=1` | At startup, make every handle type standalone and check refcounting, `QueryInterface`, `GetDesc`, debug names, forbidden calls (fail, zeroed outputs, counted), guest forwarding and unwrapping (handle arguments recorded at their site), refusal of other D3D11 object interfaces without a trip, device and context pairing, `AttachGraphResource` lifetime, Release from several threads, and caller naming. Logs `[ORG] tripwire self-test: PASS (<n> checks, 20 interfaces)` or a `FAIL` line per check. |
| `CS_ORG_BUFFER_CENSUS=1` | Graph modes: counts, per thread, the calls of the engine's eight vertex and index buffer creators (`src/RenderGraph/Engine/Buffers/`), the buffers served on ORG, and the engine's releases (`ReleaseTriShape`, `ReleaseDynamicTriShapeData`, `ReleaseSharedVertexBuffer`) with those that drop the last reference of a shape whose buffers ORG owns. Logs `[ORG] engine buffers census:` lines every 600 frames when something changed. |
| `ORG_MEMCHECK=guards\|content` | Native Vulkan, builds with `CS_ORG_MEMCHECK`: memory write validation ("Memory write validation"). `guards`: allocation pads and command checks; `content`: also, while armed, one list at a time and every device-local buffer hashed after each. |
| `ORG_MEMCHECK_FRAMES=<from>-<to>`, `ORG_MEMCHECK_STOP=collect\|first\|break`, `ORG_MEMCHECK_GUARD=<bytes>`, `ORG_MEMCHECK_STRICT=1`, `ORG_MEMCHECK_SELFTEST=1` | Memcheck's arming window (presents from the first), what an error does, the pad size (4096), writes of undeclared lists as errors, and the self-test pass. |
| `ORG_MEMCHECK_RESOURCES`, `ORG_MEMCHECK_EXCLUDE`, `ORG_MEMCHECK_DIR` | Memcheck's content checks only on, or never on, buffers whose names match these comma-separated globs; the folder for its findings. |
| `CS_ORG_DEFRAG` | Native: ORG's mover (`org::relocation::Mover`) compacts the allocator's shared blocks while video memory use is over the target (`src/Vram/Target.h`); `1`: always, `0`: never. Textures the engine loads from files are sealed and have blocks of their own (`org::MemoryGroup::StaticTextures`), which are compacted too. A block that holds a buffer or a written texture never empties. A worker prepares moves out of the sparsest blocks, and each frame's relocation commit copies and switches up to 32 MB and 64 of them. Only Static textures move; they take new bindless indices, and their native records follow through the relocation journal (`Native::FollowRelocations`). Logs `ORG relocation: mover batch` for the first batches and a `mover, last 10 s` line while anything happens. |
| `CS_ORG_RAW_ACCESS_CHECK=1` | Native: logs `[ORG raw access] ...` for each raw use of an image the graph tracks (the immediate context's own path, DCLF's GENERAL views), flags races, and logs counts every 600 frames. |
| `CS_ORG_BINK_SHOT=<n>[,<n>...]` | Saves the Present of each listed decoded Bink frame (main thread, either path) as `dclf-shots/bink-<n>.png`. |
| `CS_DISABLE_FEATURES=<short name>,...` | Not a graph switch, but read through `Switches::List` (`State.cpp`): those features are disabled at boot for this run only. See dclf-validation.md, "Test harness". |
| `CS_ORG_RECORDING_TIMESTAMPS=1` | Kept recordings carry ORG's pass timestamps (by default they carry them only while the profiler has a reader, such as the performance overlay). |
| `CS_ORG_PASS_STATISTICS=0` | No ORG pass timestamps and no readback, in every build. The performance overlay's pass graph then says it has no GPU times. On by default, Release too: with the profiler idle, no timestamp is written. |
| `ORG_FRAME_PLACEMENT=0` | Each graph packs its own transients. By default the host places every epoch's transients over the whole frame (`GraphHost::SetFramePlacement`). A new layout is an input of a frame revision: its textures' versions, graphs and recordings switch in at one Begin, and nothing else waiting is held up for it. The first one is made once the world has drawn for two seconds. `ORG_FRAME_PLACEMENT_LOG=1` logs the lifetimes, and each submission that still uses a resource's old place ("Frame placement check"). |
| `CS_ORG_ENGINE_DRAW_TAP=1` | Graph modes: an engine draw no port takes (it is dropped) is a tap error instead of a log line. |
| `CS_ORG_ENGINE_CENSUS_TAP=0` | Graph modes: a game draw outside the engine's draw functions is logged instead of being a tap error. |
| `CS_ORG_ALIAS_LOG=1` | Log every alias plan's placements, ranks and exclusions (ORG's `autoAliasEnableLogging`), and each pair of one graph's transients that share memory (`Persistent alias overlap: ...`). Each plan line names its epoch and whether it runs in DXVK's stream (`inHostStream`); `Persistent alias epoch N: ... queue slots=...` lists the queues its batches use. The epochs share alias pools; the runtime's alias ledger orders their transients (`GraphHost::SetPrivateAliasEpochs` keeps an epoch out). |
| `CS_ORG_SHARED_CONSTANTS_CHECK=1` | After each epoch that uploads CS's shared constants, read the D3D11 buffers back and log whether the bytes match (stalls). |
| `CS_FRAME_LATENCY=<n>` | The frame-pace timeline's depth, 0 to `kGameFramesInFlight` (0 turns the render thread's own pacing off). |
| `CS_GPU_LOAD=<groups>` | A synthetic GPU load of that many groups each frame (`GpuEventTimers`; a graph pass at the Present anchor with `CS_GPU_TIMERS=graph`). |
| `CS_GPU_EVENT_TIMERS=<frames>` | Log the GPU event timers every that many frames ("GPU timers from the graph"). |
| `CS_GPU_TIMERS=graph` | GPU timers from the render graph alone ("GPU timers from the graph"): the profiler makes no D3D11 query, its D3D11 ranges keep CPU times only, `CS_GPU_EVENT_TIMERS` logs the graph's ranges (`[GpuEvents] graph ...`), and `CS_GPU_LOAD` runs as a graph pass at the Present anchor. Default `d3d11`. |
| `CS_PROFILER_LOG=<frames>` | Log the profiling window's rolling averages every that many collected frames, sorted by cost, with `[split N%]` on timers that straddle DXVK submissions. For comparing two configurations from their logs. |

Every `CS_*` switch can also be set in the switches file `CommunityShaders-DCLF.ini`, or in `CommunityShaders.env`, both beside
`CommunityShaders.log` (`Documents\My Games\Skyrim Special Edition\SKSE`): one `NAME=value` per line, `#` for comments, read
when the plugin loads. This covers launches that do not pass a new environment to the game, such as an MO2
instance that was already running. `CommunityShaders.env` is written into the process environment, so DXVK and the Vulkan loader
see its variables too. A variable set in the real environment wins, and every value taken from `CommunityShaders.env` is logged
(`[Switches]`).

## DXVK fork: allocation-pool locking

`DxvkResourceAllocationPool` is an unsynchronized free list that `DxvkMemoryAllocator` may touch only under `m_mutex`
(`extern/dxvk/src/dxvk/dxvk_memory.cpp`). Upstream DXVK has three paths that call `m_allocationPool.create` without the lock:
-   `importBufferResource`: ORG's interop reaches it through `RenderGraphRuntime::WrapBuffer` → `dxvkCreateBufferFromVkBuffer`.
-   `importImageResource`: swapchain images and D3D11on12.
-   `createAllocation(DxvkSparsePageTable*, ...)`: every sparse or tiled resource.

**The crash.** When one of these runs while another thread allocates or releases under the lock (Skyrim's loading thread
creating buffers), both threads can take the same storage. The symptom is an access violation reading `0x1` in
`DxvkResourceAllocationPool::alloc`, inside an engine `CreateBuffer`.

**The fix.** The fork takes `m_mutex` around the pool access on those three paths only. None of their callers holds the lock,
which is not recursive.

**Status.** The patch is not yet listed in `extern/dxvk/FORK.md` or offered upstream. Keep it when rebasing the fork.

## Building and tests

-   The libraries are submodules under `extern/` (`OpenRenderGraph`, `BasicRHI`, `BasicTelemetry`,
    `volk`); `git submodule update --init` fetches them. `cmake/RenderGraph.cmake` builds them from
    source (Vulkan only) and compiles the SPIR-V at build time with BasicRHI's DXC flags
    (`BasicRHIShaderFlags.cmake`). Set `CS_ORG_ROOT` to another directory with the same side-by-side
    layout to build against local changes to those libraries. They are required: configure fails if
    any is missing.
-   `tests/OrgDxvkInterop` runs the graph on DXVK's device without the game, in both submission modes
    (`OrgDxvkInteropTest.lock` / `.stream`). D3D11 writes a sentinel before the epoch and reads back
    after it, so either misordering fails the test.
