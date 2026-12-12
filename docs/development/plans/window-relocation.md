# Window relocation: moving streamed texture windows with the mover

Stages `winreloc` and `winmoves`. The switch is `CS_ORG_WINDOW_MOVES` (`org.window_moves`), on by default
(`--set org.window_moves=false` turns it off). It is the texture streaming pool's only compaction: the streamer's rebuild
compaction (`stream-compact.md`, decision 534) is deleted. It extends `relocation-design.md` (phase 4) to the texture
streaming pool.

## Native D3D11 readers of streamed textures (task 1)

The question was whether anything in native Vulkan or native D3D12 still samples a streamed texture through D3D11. If
nothing did, a native window could be a plain ORG texture, with no D3D11 wrap and no import round trip.

Something still does. The readers that reach a window through its shell or its D3D11 view:
- DCLF's `GraphWindowOf`: it matches the shell's SRV pointer to the window, so the window needs a D3D11 view the shell
  can hold.
- DCLF's fallback after a `CurrentWindow`/`Install` race (`GpuTextures.cpp`, `DescribeResource` -> wrap record image ->
  `ImageRegistry`).
- Scaleform's declared reads (`Passes.cpp`) when a UI texture is a shell.
- `FrameAnchors::Import` if a port passes a shell. No port does today; VolumetricLighting's noise gradient was not
  checked.
- Diagnostics: `DescribeFacts`, `FrameAudit`, `TextureStreamingFeature`.

No native context operation (copy, update, clear) reaches a window. The native wrap (`Native::WrapTexture`) is also the
path that uploads the window's mips, and it costs one Host record. `WrapGraphTexture` cannot replace it: it makes a
`PixelBuffer`, uploads no data, would register the image as Owned where windows are Made, and needs the per-frame
`FollowGraphTextures` walk.

Conclusion: native windows keep their D3D11 wrap. The re-version route below does not depend on that choice: it never
switches a wrap's image in place, so it needs neither a native record follow nor a DXVK retarget (F2).

Two possible defects were noted on the way, not fixed here:
- DCLF's fallback holds only the window's SRV, not the window. A window freed between the race and the read could be
  viewed after its image is gone.
- Scaleform's read may use a stale cached resource (`Passes.cpp`, 641-645 and 965).

## Design: a moved window is a new window (task 2)

The relocation design moves a resource in place: the backing switches under the same resource, and followers (native
records, DXVK's wrap retarget F2, DCLF's index cache) catch up. A window has more followers than any graph resource: its
D3D11 wrap, the shell's SRV, the import and its registry entry, and DCLF's import entries with their raw bindless
indices.

A window move is instead a **re-version**, the same thing the streamer does when a window changes:
- **Preparation (mover worker):** the mover asks the window (`relocation::IReversion`, kept as a weak pointer on the
  window's `RelocationRecord`) for its next version.
  - The window allocates a new window with `AllocationFlagCompaction`: never a new block, never system memory.
  - It wraps the new window without data. Guest: DXVK zero-fills it in the stream at creation, before any later stream
    point. Native: `DeferInitialize` and an Undefined initial layout.
  - It imports the new window and registers it.
  - The relocation names the old import as `resource`, the new import as `copyTarget`, and an `adopt` callback.
  - A window no texture shows is not moved (Stale). It goes when its last holder lets it go.
- **The relocation batch (frame boundary):** one GPU copy per mip, old to new, in the commit's single submission (below).
- **Adoption (the commit):** `adopt` makes the shell show the new window (`ReplaceGraphWindow` in `Streamer.cpp`: the
  shell's SRV and `graphWindow` under the state mutex, then the change listener). The new window is sealed (Static
  content, record ReadOnly) and the old record is marked moved away. No backing switches in place, so there is no
  journal entry and no index rotation.
- **DCLF (task 3):** it sees the move as a window the streamer replaced. `GpuTextures::NoteViewChanged` supersedes the old
  import, the next look-up imports the new one, and materials re-resolve (`MaterialBindings::FollowRelocatedTextures`).
  Its import entries hold the old window, so the old image and its descriptor slot live until no DCLF entry names them.
  For windows, finding 6 is therefore handled by ownership: nothing queued earlier in the frame can read a freed slot,
  because the slot belongs to a window that is still alive.

Windows are made with a relocation record (`CreateAllocatedResource(..., withRecord = true)`, Class Written). The record
names the import as owner and the window as its re-version. `Seal` after install marks the import's content Static and
the record ReadOnly, so the mover takes a window only once it is installed. The streamer's `IndexCache` was dead with
this change and was removed (`Holders.h`).

## Finding 6 for moves in place

For resources that do move in place (graph textures and buffers under `org.defrag`), the commit now holds what a move
leaves for one more commit:
- the old backing's parts;
- the leases on the descriptor slots the move rotated away from (`CaptureDescriptorOwnership`, when the GPU is not idle).

The next commit retires them as one bundle behind the frontier it takes then (`Service::m_followHolds`). That frontier
covers frame N+1's submitted and queued work, so a follower that wrote an old index into data before the commit is
caught up before the slot is reused. No new lock or cross-thread wait: the hold lives on the owner thread and the
retirement is the existing `RetireRelocated`.

## The mover in the spill pool (task 4)

- BasicRHI reports, per visited block, whether it is in the spill pool and whether it is draining (`BlockVisit::spillPool`,
  `BlockVisit::draining`).
- `MoverSettings::spillDrain`: the mover runs `PlanSpillDrain` with the same policy as the streamer did (fill at most 50%,
  25% to spare, keep 64 MB free). Its sources in the spill pool are the draining blocks. Each movable allocation there
  goes, within the batch budget (32 MB, 64 moves). The spill pool is left out of the generic sparsest-block choice.
- `MoverSettings::spillPoolOnly`: without `org.defrag`, the mover touches only the spill pool. `org.window_moves` starts it in
  every graph mode, guest included.
- The mover rests after 8 batches without a freed block. A batch planned only from draining blocks counts as progress, since
  new allocations avoid those blocks and streaming may add blocks elsewhere meanwhile. Without this the guest mover rested
  30 s right at the Dragonsreach load.
- The log adds a spill pool line every 10 s: blocks, used, draining, and draining blocks freed in all.

### The streamer's rebuild path is deleted

On Vulkan and D3D12 the mover frees at least as many blocks as the rebuilds did, and the paired flights show no p99 change
in any mode. In guest it frees 11-12 blocks by Riverwood, not 17, but keeps the pool smaller during play (16 blocks at the
door load, not 18) and leaves less video memory in use at Riverwood (1680-1744 MB, not 1904 MB). The user accepted that
(decision 539): `org.window_moves` is on by default, and `Compact()` in `Streamer.cpp`, the `compact` upload flag, the
window helpers only it used (`InDrainingBlock`, `PlanCompaction`, `DrainingWindows`) and `CS_ORG_TEXTURE_COMPACT` are gone.
BasicRHI's `PlanSpillDrain`, its placement rule and `AllocationFlagCompaction` stay: the mover plans with the first, and a
re-version allocates its new window with the last.

## Ordering against undeclared readers (the invariant)

Material textures are read bindlessly by passes that do not declare them: the depth prepass for alpha testing, the main
raster for colour, shadows, grass, tree LOD, anything DCLF draws, and in guest DXVK's own draws through the shell. They
cannot be added to the graph. A window move has to be safe against all of them, guest and native alike, without auditing
each pass.

### Is a device-scope full barrier around the batch enough?

No, not on its own. A pipeline barrier orders only later work on the queue it is recorded on: the graphics queue, where the
batch runs in every mode. It says nothing about another queue. Before this change the batch did not even end with a full
memory barrier on Vulkan: its exit barriers go to `Common`, which BasicRHI lowers to an access mask of 0, so they made the
copies available but not visible to a later read that does not declare the texture. The batch now ends with
`rhi::FullMemoryBarrier()` (all commands, all memory), which covers every later command on the graphics queue.

The queues that can read a material texture bindlessly, and what orders each against the copy:

| Queue | Native | Guest | Reads material textures? | Ordered after the copy by |
| --- | --- | --- | --- | --- |
| Graphics | The device's graphics queue: every graph epoch, DCLF's raster passes, the native D3D11 records | DXVK's graphics queue, shared: DXVK's D3D11 draws, ORG's epochs in DXVK's stream, and the batch itself (its own submission in D3D11 stream order) | Yes: all of DCLF's draws and the engine's | Submission order and the batch's closing full memory barrier |
| ORG async compute | The device's compute queue | DXVK's exported compute queue (off-stream) | Not today (DCLF's fade, portal batch and tree wind passes read buffers only), but any pass may | The fence-after (below). Guest also: each epoch's first compute submission waits for the epoch's entry point in DXVK's stream (`RenderGraphRuntimeSubmit.cpp`, `Impl::Submit`), which lies after the batch |
| ORG graph copy slot | The device's copy queue | DXVK's spare transfer queue | Only resources it declares | The fence-after; guest also the stream entry wait |
| ORG uploader queue | Its own streaming queue (builds DCLF's payload and frame values) | Its own queue | No: it writes only worker-owned destinations (relocation-design.md 4.2) | Not needed |
| DXVK's internal queues | none | DXVK's transfer queue | No: DXVK storage only | Not needed |
| ForeignDraws side device | separate device | separate device | No: it cannot see ORG memory | Not needed |

### When a reader first sees the new window

The new window's index and view reach readers only through CPU work after the adoption:
1. `Service::Commit` (`Relocation.cpp`) step 1 submits the batch on the graphics queue; step 2 gives every graph queue the
   batch's wait; step 4 runs `adopt`.
2. `adopt` (`Window::PrepareReversion` in `ORGWindows.cpp`) calls `ReplaceGraphWindow` (`Streamer.cpp`): the shell's SRV and
   `graphWindow` name the new window, and the change listener tells DCLF.
3. DCLF's `GpuTextures::NoteViewChanged` supersedes the old import; the next look-up imports the new window.
4. `MaterialBindings::FollowRelocatedTextures` re-resolves the materials naming it and rewrites their rows
   (`ResolveMaterialBinding`); they are published and uploaded with the next frame's data.
5. Draws of that frame read the rows and sample the new index.

Every GPU reader of the new index is therefore in a submission made after step 2. On the graphics queue it follows the
batch and its full barrier. On any other graph queue its submission carries the batch's wait: on Vulkan BasicRHI carries a
wait-only submission into the queue's next real one (`carriedWaits` in `rhi_vulkan.cpp`), on D3D12 the queue wait orders
everything after it. A reader submitted before the commit cannot see the new index: the rows that carry it are written
after the adoption, and a reader admitted before their writer is ordered ahead of it (the ledger's write-after-read), or
reads its own run's ring slice.

The fence-after used to be native only, tied to the fence-before (`CommitContext::fencePoints`). It is now on in every mode.
Unlike the fence-before it makes the batch wait for nothing, so it cannot form guest's cycle (a batch in the stream waiting
for off-stream work that waits for the stream). In guest the stream entry wait already gave the same order, but only as a
consequence of how off-stream submissions are made; the commit now enforces it itself.

The alternative of adopting only once the batch's timeline value is reached on the CPU was not taken: it gives the same
guarantee with a frame of latency, keeps the uploader lock-out across frames, and needs the commit to poll. The GPU wait
orders the readers without a CPU wait.

### The old window

A move is a re-version, so nothing about the old window changes: its memory, image and descriptor slot stay as they were,
and readers of the old index stay correct while it lives. It goes when its last holder lets it go (the shell, DCLF's import
entries): `~Window` queues its parts, `ServiceRetired` passes them to `RenderGraphRuntime::ReleaseAfterD3D11`, and the import's
descriptor slot is released through ORG's deferred release behind `Runtime::Frontier()`.

`ReleaseAfterD3D11` waited only for D3D11: in guest a query in DXVK's stream, which covers the graphics queue alone; in native
the host's retired submissions and the graphics queue's progress. It now also hands the parts to the frame arena's
`ReleaseAfterGpu`, which holds them until the frontier taken at the release is reached: every queue ORG registered (graphics,
compute, copy, the uploader's), the host timelines of in-stream epochs, external points, and, through the assignment gate,
submissions still queued on the submission thread. The parts go when both let go. In guest an off-stream reader of the old
window was not covered before (none exists today).

### The invariant

**A moved resource's new index is published only after the relocation batch is submitted on the graphics queue, ends with a
full memory barrier, and every other graph queue has been given a wait for it; the resource a move leaves is freed only
after D3D11's last use and ORG's frontier over every queue.** Guest and native alike. Enforced at:
- the full barrier: `Service::SubmitCopies` (`extern/OpenRenderGraph/src/Resources/Relocation.cpp`);
- the fence-after before the adoption: `Service::Commit`, step 2, then step 4 (same file);
- the retirement: `RenderGraphRuntime::ReleaseAfterD3D11` (`src/RenderGraph/RenderGraphRuntimeFrame.cpp`), and ORG's deferred
  descriptor release for the slot.

Development check: with `org.relocation_overlap_check` on, a commit that would adopt while any graph queue lacks the batch's
wait logs an overlap miss ("a commit adopts N moves before every graph queue waits for the relocation batch"). The brief's
suggested check (the new index not published before the batch's value is reached) does not hold by design: publication
precedes the GPU's completion, and the GPU waits order the readers.

## Pickup cost at the frame boundary (task 5)

Measured under window moves with Tracy (`1211-133310-winreloc-native-vulkan-vram-defrag-wm-nvk-tracy`): 23 commits with
copies, `ORG.Relocation.SubmitCopies` 0.9-7.3 ms, mean 4.0 ms. Per commit, on the render thread:
- The drain is 0.1-0.5 ms on average. It is no longer the main cost.
- Most of the time goes to recording and submitting the batch through the external client. There were two submissions per
  batch, each building its own publication: `BuildExternalPublication` 0.55 ms, `CaptureBindings` 0.25 ms (about 100
  binding snapshots), `Retire` 0.3 ms, admission (`Prepare`, `Readmit`, `Commit`) 0.4 ms.

**Cut: one submission per batch.** Each backing is declared in `Common` (the old one exclusive), so the client's entry
barriers bring it there from its last state and the ledger records it resting in `Common`. Inside the batch, barriers of the
batch's own take each pair to CopySource and CopyDest and back. This also makes the copies visible to later readers that do
not declare the resource. The second, barrier-only submission is gone. Native Vulkan, 64 moves a batch: "batch submission"
fell from 3.9-5.7 ms to 2.4-3.2 ms on average.

**What is left and the broader redesign (not done).** About 2.5-3 ms per 64-move commit stays on the render thread, roughly
40 us per move through the generic publication compiler. Two routes, both larger than this task:
1. **Submit on the submission thread.** Record on the owner thread (`ExternalClient::Record`, which captures the backings
   before adoption), and queue `SubmitRecorded`, the queue fence, the fence-after waits and the relocating-set update behind
   the frame's tickets (`EnqueueOnSubmitThread`), with an assignment scope open until it runs. That removes the drain and
   about half the cost. The blocker is the uploader lock-out:
   - The lock-out has to last until the batch is submitted.
   - `WaitWhileRelocating` spins, and a submission-thread caller of `QueueTextureZeroFill` or `QueueTextureUpload` on a
     locked resource would deadlock against the queued batch.
   - Waiting on a pending entry in `MoveInFlight` instead can deadlock through a ticket that waits for an upload in the
     same uploader batch.
   - It needs the batch's signal value reserved before submission: client timeline values reserved at `Record`, which
     breaks if other submissions use the client in between, and poison fills do.
2. **A relocation fast path in the ledger.** Barriers computed straight from the state ledger's cells for the batch's
   resources, and a commit of their exit states, without building a publication. Cost would be per resource, not per
   graph compile.

Window moves come in bursts after a load or a warp (10-20 commits in 10 s). None came in the 60 s flight segments. The
cost is therefore at loads, not in steady play.

## Measurements (1080p)

Spill pool, draining blocks freed by the mover. Decision 534 figures are the streamer's rebuilds (`stream-compact.md`).

| Mode | Run | Freed by the Dragonsreach census | Freed by Riverwood | Video memory at Riverwood | 534 |
| --- | --- | --- | --- | --- | --- |
| Vulkan | `1211-140134-winreloc-native-vulkan-vram-defrag-wm1-nvk` | 4 (208 MB), 11 (656 MB) 3 s later | 11 (656 MB) | 39 blocks 2240 MB | 9 (544 MB); 2256 MB |
| Vulkan | `1211-133310-winreloc-native-vulkan-vram-defrag-wm-nvk-tracy` | | 14 (792 MB) | | |
| D3D12 | `1211-140315-winreloc-native-d3d12-vram-defrag-wm1-d12` | 10 (608 MB) | 17 (1056 MB) | 36 blocks 1840 MB | 9 (496 MB), 11 (624 MB) by Riverwood |
| Guest | `1211-141830-winreloc-guest-vram-defrag-wm3-gs` | 4 (208 MB) | 11 (656 MB), 3 blocks with 3 MB still draining | 36 blocks 1744 MB | 5 (208 MB), 17 (1008 MB) by Riverwood; 1904 MB |
| Guest | `1211-133826-winreloc-guest-vram-defrag-wm-gs2` (two submissions a batch) | 4 (256 MB) | 12 (720 MB), 4 blocks with 5 MB still draining | 36 blocks 1680 MB | |
| Vulkan, moves by default (539) | `1211-151012-winmoves-native-vulkan-vram-defrag-wm-nvk` | 3 (144 MB) | 9 (528 MB) | 42 blocks 2312 MB | |
| D3D12, moves by default (539) | `1211-151123-winmoves-native-d3d12-vram-defrag-wm-d12` | 8 (480 MB) | 14 (864 MB) | 39 blocks 2024 MB | |
| Guest, moves by default (539) | `1211-150832-winmoves-guest-vram-defrag-wm-gs` | 4 (256 MB) | 10 (592 MB), 7 blocks with 13 MB still draining | 37 blocks 1712 MB | |

The census samples every 10 s, so a count can differ by a few blocks between runs of the same build.

Pickup, commits with copies (native, 64 moves and 32 MB a batch, single submission):
- Vulkan: avg 1.9-3.9 ms, max 7.2 ms; drain avg 0.3-0.4 ms; batch submission avg 1.5-3.2 ms; switch 0.1-0.2 ms.
- D3D12: avg 3.0-4.2 ms, max 10.4 ms at the Dragonsreach load (drain max 6.2 ms there); batch submission avg 2.4-3.4 ms.
- Guest: avg 2.0-3.0 ms, max 5.0 ms; drain avg under 0.04 ms; batch submission avg 1.9-2.7 ms.

Paired flights (cellfly segment 1, window moves on and off run side by side, off = the streamer's compaction), p99 mean:
- Vulkan: 21.2 ms on, 20.9 ms off (59.3 and 59.5 fps). `1211-140618-winreloc-native-vulkan-cellfly-fly-on-nvk`, `-fly-off-nvk`.
- D3D12: 20.2 ms on, 20.5 ms off (67.1 fps both). `1211-141111-winreloc-native-d3d12-cellfly-fly-on-d12`, `-fly-off-d12`.
- Guest: 22.5 ms on, 22.6 ms off (60.0 and 60.3 fps). `1211-142351-winreloc-guest-cellfly-fly-on-gs2`, `-fly-off-gs2`.
- Two games share the machine, so the absolute p99 is high; the comparison is the pair.

Paired flights for decision 539 (cellfly segment 1, moves by default against the 538 build with moves on, run side by
side; p99 mean over the 5 s pacing samples 6-36 of the flight, while both games ran):
- Vulkan: 21.4 ms with 539, 22.1 ms with 538 (58.2 and 55.4 fps). `1211-154114-winmoves-native-vulkan-cellfly-fly-539-nvk`,
  `1211-154114-winreloc-native-vulkan-cellfly-fly-538-nvk`; the 538 game flew its last 13 samples alone.
- Guest: 22.2 ms with 539, 24.2 ms with 538 (60.3 and 58.5 fps). `1211-153555-winmoves-guest-cellfly-fly-539-gs`,
  `1211-153555-winreloc-guest-cellfly-fly-538-gs`.
- The fence-after and the full barrier in every mode cost nothing measurable.

Verification:
- `reloc-sync` with window moves (`1211-140134-winreloc-reloc-sync-wm1-sync`): stress 4, overlap check, poison, sync
  validation.
  - 0 overlap misses, 0 unfilled poison, no barrier state mismatch, no device loss.
  - Its VUIDs match the base run `1211-110636-bufmove-reloc-sync-p4d-sync`.
  - The mover moved windows during the tour and freed a draining block.
- Window moves by default with the ordering rule (decision 539):
  - Vulkan, sync validation (`1211-150024-winmoves-reloc-sync-wm-sync`): 0 overlap misses, 0 unfilled poison, 0
    SYNC-HAZARD; VUIDs as the base run plus the intermittent `vkUpdateIndirectExecutionSetPipelineEXT-initialPipeline-11147`.
  - D3D12 (`1211-151458-winmoves-reloc-sync-native-d3d12-wm-d12`): 0 overlap misses, 0 unfilled, no D3D12 errors.
  - Guest (`1211-152715-winmoves-reloc-sync-wm-gs3`, `1211-152817-winmoves-reloc-sync-wm-gs4`): 0 overlap misses, 0
    unfilled; each parked the old relocation timeline's semaphore once or twice at a graph rebuild.
- Guest crash at a graph rebuild, fixed in BasicRHI (`d97ef67`): the old graph's relocation client timeline
  (`ORG.Relocation.Slot0`) was destroyed while the new graph's first relocation batch, which waits on it through the
  ledger, still sat in DXVK's stream; the driver read a destroyed semaphore (nvoglv64). Two of two guest runs crashed
  (`1211-151418-winmoves-reloc-sync-wm-gs`, `1211-152233-winmoves-reloc-sync-wm-gs2`), one on the 538 build passed
  (`1211-151624-winreloc-reloc-sync-base538-gs`); the warning was in earlier bufmove runs too, so the race predates moves.
  BasicRHI now parks a destroyed timeline's semaphore until the queue passes the pending submission that names it.
- GPU-assisted validation: `CS_ORG_DEVICE_GENERATED=0` (lab only) turns device-generated commands off (the extension in
  native Vulkan and DCLF's indirect execution sets), so the layer keeps GPU-AV on. GPU-AV with descriptor
  indexing did not get through a tour (`1211-152715-winmoves-reloc-sync-wm-gpuav5`; layer 1.4.357, sanitizer and
  shared-memory race checks off, core, sync, thread-safety, object-lifetime and stateless checks off):
  - It reached the world after a 247 s load hold and reported no descriptor-indexing or out-of-bounds error.
  - Frames then fell to a handful a second. The stacks show a cycle between the layer and BasicRHI:
    - The ORG async epochs thread holds `timelinesMutex` inside `vkGetSemaphoreCounterValue`
      (`tl_timelineCompletedValue`). The layer's state tracker (`vvl::Semaphore::RetireWait`) blocks the call until its
      queue thread retires.
    - The layer's queue thread waits in `gpuav::QueueSubState::Retire` (`vkWaitForFences`) for GPU work.
    - That work waits for a host signal that DCLF's frame values upload cannot make: `tl_timelineHostSignal` waits for
      the same mutex.
  - Only the layer's semaphore timeout (`INTERNAL-ERROR-VkSemaphore-state-timeout`, about every 2 min) breaks the cycle.
  - While the render thread stalled, the game thread folded every superseded ticket's animated fade roots into the next
    (`FoldAnimatedParts`), and the run ended in `bad_alloc` at 208 GB private.
  - Running GPU-AV needs BasicRHI to call `vkGetSemaphoreCounterValue` and `vkSignalSemaphore` outside
    `timelinesMutex`. Moves do not cause the stall: without the layer, the same build with device-generated
    commands off passes (`1211-153448-winmoves-reloc-sync-wm-nodgc`).
  - Since BasicRHI made those calls unlocked and gave the layer SPIR-V for every pipeline, the whole tour passes on an
    **RX 7800 XT** (`1211-184324-crashsweep-final-reloc-sync-gpuav-overlay-cs-gpuavtour1`, the config now in the lab as
    `reloc-sync+gpuav`). It reported no GPU-AV error, 0 overlap misses and 0 unfilled poison. The layer's semaphore
    timeouts (4) were its only errors.
  - It is a thin pass: about 900 frames at around 3 fps. Stress made 134 moves in the first 600 commits, and the mover made its
    168 moves (84 MB) after the Dragonsreach load, shortly before the exit.
  - Not run on an NVIDIA card, where GPU-AV crashed the driver (`dclf-open-defects.md`).

## Not confirmed

- The queue list comes from reading the code. A future queue that reads windows but is not a graph queue (not in
  `CommitContext::queues`) would get no fence-after; the overlap check reports only failed waits, not missing queues.
- Windows no texture shows stay in draining blocks until DCLF lets them go (the streamer had the same limit).
