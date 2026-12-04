# frameupload: per-frame data CS writes from the CPU, and moving it to uploads (2026-12-04)

Lead `frameupload`, branch `fix/frame-uploads`, base `diag/list-lifetime` (b083fc2ca). The item: the native D3D12 hang in
`plans/d3d12hang.md` (the sun glare's ExecuteIndirect never finishes, about 1 run in 6 of `native-d3d12+clouds-layers` with
`org.d3d12_keep_lists`). The suspect from `plans/listlife.md`: the host writes a stable run's latch or gate region while GPU work
that read it may still run. The user's direction: move per-frame data CS writes directly onto ORG's UploadInstance system.

## Answer

The suspect is ruled out. No host write into a stable run's region happens before the run's last submission completed, in D3D12
or in Vulkan, and a run that hung wrote nothing early. Moving the latches to uploads would not fix this hang. Steps 1-3 below
are done; step 4 (the glare proof) was not started, since it was conditional on the class being confirmed.

## Check added (switch, off by default)

`org.latch_write_check` (`ORG_LATCH_WRITE_CHECK`): 1 logs, 2 logs and ends the process.

- ORG `LatchBlock`: every host write into a stable run's GPU-visible region asks a probe first. The writes covered: `Write`
  (so `WriteValue` and every `RunGate` open), `Zero` (`RunGate::Close`), `Bytes(run)` (MS `LatchedUploads`), `ZeroStableRun` and
  `CopyStableRun`'s target (a stage's commit). Host-only staging runs and dedicated blocks are not checked (the GPU never reads
  the first; the second are written once).
- ORG `GraphHost`: keeps each lease index's last submitted points (every queue's value at the run's last batch, the same points
  `TakeCopyLease` waits on) and the submission number. The probe compares them with the timelines' completed values. An event
  names the block, the lease, the chunk view and offset, the bytes, the unreached timeline values and the submission. A summary
  line every 65,536 checked writes shows the check ran.
- BasicRHI submit log (`BASICRHI_DX12_SUBMIT_LOG=1`): the stall report now reads each indirect command's words again from the
  buffer and prints them beside the words the submission found, marked when they changed. The per-list cap went from 16 to 64
  commands and the per-submission cap from 48 to 1,024, since the stuck submission (93 lists) had the glare past the old cap.

## Runs (RTX 5080)

| Set | Mode | Switches | Runs | Failures | Early writes |
| --- | --- | --- | --- | --- | --- |
| fu-c1..c18 | native-d3d12+clouds-layers | keeps on, write check, list lifetime, submit log | 18 | 1 (c17, hang) | 0 of about 13 million checked |
| fu-v1..v3 | native-vulkan+clouds-layers | write check | 3 | 0 | 0 of about 2 million checked |

- c17: the render thread stopped presenting at 13:58:36; the stall report shows queue 0 stuck in submission #14837 (93 lists, the
  frame's first big graphics submission), every wait reached. Its first 48 indirect commands read the same words now as at
  submission (the glare was past the old cap). No list lifetime event, no early latch write in the whole run.
- In c17 the stall began 20 ms after the staged builds of epochs 13 and 14 (deferred+water and water) attached and their
  replaced graphs were torn down (alias placements given back). listlife's k11 failed right after the same two builds switched
  in. That is the lead worth following (see "What is left").
- The check costs a mutex and a fence read per write (about 700,000 writes a run); the failure rate with it (1 in 18) is lower
  than listlife's (3 in 17), within chance.

## Inventory: per-frame GPU-visible data written from the CPU

How runs work, which every latch row depends on: a CS stage's commits write a host-only staging run; when the stage's ticket takes
its frame slot's published copy (once that copy's last run is done, `GraphHost::TakeCopyLease`), `CopyStableRun`, `CopyOpenAll`,
`RunSlotsRegistry::MoveAll` and `RunReadback::MoveStagingRun` move them onto the copy's pinned regions (`FrameAnchors.cpp`
`SubmitSegment`). Live epochs (DCLF, anchors) take kept copies (`TakeLiveCopy`) only once retired, and zero their regions first.
So every pinned region is per lease index, which is per frame slot or per kept copy, and a kept recording bakes its address.

| Kind | Mechanism | Writers | When | Buffering | Read by a kept recording |
| --- | --- | --- | --- | --- | --- |
| Latch values | `LatchBlock::WriteValue` / `Write` (memcpy into a FrameArena chunk, GPU upload or upload heap) | 46 `WriteValue` sites in 29 files (PhysicalLens 8, ShadowEpochs 4, FxRuntime, ImageSpace, Skeleton 3 each, the DCLF Draws, SSGI, ViewAtmosphere 3, ...); 18 direct `Write` sites (CloudShadows, GrassCollision, LocalShadows, CloudMaps, SharedConstants, ...); PostEffect `CommitContext::Write` about 31 sites in 15 files; DCLF `LatchWrite[Value]` 34 sites | stage commit (staging run, moved at the ticket), or an epoch's beforeSubmit | per lease (stable: pinned per index) | yes |
| Raw latch bytes | `LatchBlock::Bytes(run)` pointer writes (MS `LatchedUploads`) | DCLF Uploads, ViewEpoch, ShadowEpochs | beforeSubmit | per lease | yes |
| Run gates | `RunGate::OpenDispatch` / `OpenDraw` / `Close`, `FirstRun::Open`, PostEffect `CommitContext::Open` | 49 `OpenDispatch` in 29 files, 23 `OpenDraw` in 18 files (seven DCLF Draws, Scaleform, ImageSpace, Skeleton, ...), 14 `Open` | commit | per lease, plus a CPU open bit per lease | yes |
| Shared constants | latch write, then `UploadPass` copies the run's region into four device-local CBVs (`SharedConstants.cpp`) | SharedConstants | commit, copy in the run | source per lease; destination one buffer, graph-tracked | the CBV, not the region |
| Staging regions | `FrameArena::AcquireOversize` (`RenderGraph::AcquireStaging`) | Bink, Scaleform, MS ImGui | per tick or per change | new region each time, retained by the recording | no (recorded per frame) |
| Engine constants and dynamic ring | game `MapDynamicBuffer` and the constants capture memcpy into UploadRing chunks | engine, `EngineConstants.cpp` | engine draw calls | chunk ring; native releases after every graph submission made so far retires | no (late-bound; the header forbids baking) |
| DCLF rows, palettes, texture transforms | per-thread upload pages and GPU copies into pooled backings (`CopyQueueUploadService`, `FrameValuePoolProducer::Send`) | DCLF | producers | pages return when the copy batch completes | the backing, not the page |
| DCLF commit uploads | `CommitUploads` / `StagedUploadBatch`: memcpy into upload pages and a recorded copy | DCLF | commit | batch reused when the last reference goes | the destination |
| DCLF CPU-pipeline indirect draws | host-visible buffers per frame slot (`Sites.cpp`) | cull path | per frame | per slot, `Retire` waits on the slot's timeline | no |
| Immutable tables | `PreparedTablePublisher`, dedicated latch blocks (`AnchorPasses.cpp`) | anchors | on change | a new buffer per change | yes, never rewritten |
| D3D11 maps on the native device | `NativeDevice` DYNAMIC buffers (DISCARD stalls, NO_OVERWRITE trusts the caller) | engine | engine | one region | n/a |
| Readbacks (CPU reads) | `RunReadback`, query rings, statistics, screenshot | DCLF, PP, VolClouds, sun queries | after the run | per lease | n/a |

UploadInstance itself (ORG `Managers/UploadInstance.h`): a ring of 16 MB upload pages per instance, CPU staging and coalescing,
copies emitted by `ProcessUploads` inside a pass, pages retired per frame in flight (`ProcessDeferredReleases`), one owner thread
with mailboxes for others. CS uses it only for creation-time fills (`UploadData`, `UploadTextureSubresources`); per-frame data
goes through latches, `StagedUploadBatch` (which the persistent ticket host records straight into each ticket's upload list,
`RecordTakenUploads`) and the copy-queue service.

## Design: latches through uploads

Not needed for this hang, but it is the shape the user asked for, and it removes host writes into GPU-read memory as a class.

- One mechanism, not a new API per port: an "uploaded" storage mode for `LatchBlock` (and so for `RunGate`). Ports keep
  `Write`, `WriteValue`, `OpenDraw`, `OpenDispatch` and `LatchOf` as they are and opt in per block.
  - Host writes go to plain host memory per lease (as staging runs do now), never to GPU-visible memory.
  - Each stable region gets a device-local twin in a pinned chunk, at a fixed address per lease. Recordings, kept lists
    included, bake the twin's address, as they bake the region's today. A kept list stays valid: its address never changes,
    and it never contains the copy.
  - At the run's submission (where `CopyStableRun` runs now, or `FinishTicket`), the written ranges are staged into the
    ticket's upload batch (`StagedUploadBatch`, the UploadInstance ring pages) with one copy per contiguous dirty range of a chunk.
    The persistent host already records staged batches into each ticket's upload list, which is submitted ahead of the
    ticket's batches on the same queue and ends with a full barrier. So the copy is in a list that is never kept.
- Late latching stays: values may be written until the ticket is submitted, since the copy is recorded at the submission.
  Values written after the upload list is recorded would need a later copy point; none of today's writers do that.
- Kept lists: no copy command bakes a per-frame page address into a kept list. The ring page belongs to the upload list
  only. The twin is per lease, so a copy never overwrites what an earlier run of another lease reads, and the same lease is
  only rewritten once its last run is done (the rule today, which the check above shows holds).
- Indirect arguments: the twin is in DEFAULT memory and needs the indirect-argument state after the copy. The upload list's
  closing barrier covers it on D3D12 (common to indirect argument) and Vulkan (transfer to draw-indirect and shader read).
- Cost per frame: the bytes already written (a few hundred blocks of 16-1024 B, under 100 KB) are copied twice (host to ring,
  ring to twin) instead of once, plus one `CopyBufferRegion` per dirty contiguous range. Pinned regions of a lease sit in a few
  chunks, so coalesced ranges are a handful of copies per ticket. Expected under 0.05 ms CPU and a few microseconds of GPU copy
  per frame (estimate, not measured). Memory: the twins double the pinned bytes (under 2 MB today).
- Migration order: one ORG change (the storage mode, the twin, the staging at submission) and a per-block opt-in. Then the
  glare and the Atmosphere and Fog composite as the proof, then the gates of the DCLF Draws, then the other ports in the
  inventory's order of call sites. `CopyStableRun` becomes the place that stages the copies for an uploaded block.
- What it does not cover: SharedConstants (already a GPU copy), the engine ring (late-bound, engine writes), DCLF pools
  (already uploads).

## What is left

- The cause of the D3D12 hang. Both failures with a log (listlife k11, this c17) began just after staged builds of epochs 13
  and 14 attached and their replaced graphs were torn down, which gives their alias placements back. The glare's and the
  composite's lists are in other epochs and stay kept. Next check: at each kept-list resubmission, whether any resource its
  barriers or descriptors name was re-placed or had its memory given back since the list was recorded (alias pool and frame
  alias arena generation), and the glare's words in a stall report (the caps are raised now).
- The temporary switches (`org.d3d12_keep_lists`, `org.kept_list_delay_us`) stay until the cause is fixed. `org.latch_write_check`
  can stay as a check.
