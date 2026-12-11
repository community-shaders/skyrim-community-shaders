# Window relocation: moving streamed texture windows with the mover

Stage `winreloc`. The switch is `CS_ORG_WINDOW_MOVES` (`--set org.window_moves=true`), off by default. While it is on, the
streamer's own compaction (`stream-compact.md`) stops. It extends `relocation-design.md` (phase 4) to the texture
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

### The streamer's rebuild path stays

The brief allowed deleting `Compact()` in `Streamer.cpp`, `AllocationFlagCompaction` use there and the `compact` upload
flag once the mover matches decision 534. On Vulkan and D3D12 the mover frees at least as many blocks, and the paired
flights show no p99 change in any mode. In guest it frees 11-12 blocks by Riverwood, not 17. It keeps the pool smaller
during play (16 blocks at the door load, not 18) and leaves less video memory in use at Riverwood (1680-1744 MB, not
1904 MB), but the guest figure is short of the bar. So the rebuild path stays, `org.texture_compact` stays on by default,
and `org.window_moves` turns it off while on. Making window moves the default and deleting the rebuild path is left for a
decision.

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

Pickup, commits with copies (native, 64 moves and 32 MB a batch, single submission):
- Vulkan: avg 1.9-3.9 ms, max 7.2 ms; drain avg 0.3-0.4 ms; batch submission avg 1.5-3.2 ms; switch 0.1-0.2 ms.
- D3D12: avg 3.0-4.2 ms, max 10.4 ms at the Dragonsreach load (drain max 6.2 ms there); batch submission avg 2.4-3.4 ms.
- Guest: avg 2.0-3.0 ms, max 5.0 ms; drain avg under 0.04 ms; batch submission avg 1.9-2.7 ms.

Paired flights (cellfly segment 1, window moves on and off run side by side, off = the streamer's compaction), p99 mean:
- Vulkan: 21.2 ms on, 20.9 ms off (59.3 and 59.5 fps). `1211-140618-winreloc-native-vulkan-cellfly-fly-on-nvk`, `-fly-off-nvk`.
- D3D12: 20.2 ms on, 20.5 ms off (67.1 fps both). `1211-141111-winreloc-native-d3d12-cellfly-fly-on-d12`, `-fly-off-d12`.
- Guest: 22.5 ms on, 22.6 ms off (60.0 and 60.3 fps). `1211-142351-winreloc-guest-cellfly-fly-on-gs2`, `-fly-off-gs2`.
- Two games share the machine, so the absolute p99 is high; the comparison is the pair.

Verification:
- `reloc-sync` with window moves (`1211-140134-winreloc-reloc-sync-wm1-sync`): stress 4, overlap check, poison, sync
  validation.
  - 0 overlap misses, 0 unfilled poison, no barrier state mismatch, no device loss.
  - Its VUIDs match the base run `1211-110636-bufmove-reloc-sync-p4d-sync`.
  - The mover moved windows during the tour and freed a draining block.
- GPU-assisted validation could not be run: the layer turns GPU-AV off at the first pipeline made with
  `VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT` (device-generated commands), and the run crashed at shaders-ready.
  CS has no switch for device-generated commands.

## Not confirmed

- Guest without a fence after the batch: a new window that a non-graphics queue reads without declaring it, right after
  adoption, is not ordered after the copy. Declared reads (DCLF imports) wait through the ledger. No such undeclared reader
  was found, but none was proven absent either.
- Windows no texture shows stay in draining blocks until DCLF lets them go (the streamer had the same limit).
