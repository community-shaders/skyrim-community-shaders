# submitwork: the render thread records, the submission thread submits (2026-12-05)

Lead `submitwork`, branch `feat/submit-work` (CS, ORG, BasicRHI, ORGModuleServices), base org_integration 687520e28
(decision 437). User direction (2026-12-05): recording is the render thread's job, with or without workers. The render thread
hands the submission thread finished work: recorded command lists, plus what orders them. The submission thread never records
a pass.

## Why late batches were recorded on the submission thread

A late batch holds passes declared `RecordAtExecution` (DCLF's CPU-pipeline sites, frame-segment passes with `atExecution`:
sky, water, shadow mask, blood splatter, precipitation, menu scenes, Scaleform, Bink, upscaling's evaluate, the deferred
composite, dynamic cubemap copies, grass collision, the screenshot copy). Such a pass reads what its run's commit wrote: gate
entries, the draws the commit latched, upscaling's stored evaluate, the site run DCLF opened. The commit is
`GraphHost::CommitTicket`, which runs `beforeSubmit` on the render thread.

The mechanism comes from guest mode. There an external epoch's late batch is recorded by DXVK's stream (`RecordDeferred`), at
the point the stream executes it. Native mode reused the idea as "inline at execution": the packet records itself inside
`PreparedRhiExecutionBatch::Gather`, called by `RenderGraph::SubmitPersistentTicket`, which `GraphHost::FinishTicket` calls on
the submission thread. Nothing in the recording needs to wait for that point:

| What a late batch's recording reads | Known when |
| --- | --- |
| Data the commit wrote (gate entries, latched draws, stored evaluate, site runs, latch-region addresses) | After `CommitTicket`, on the render thread |
| Skip answers (`SkipsAtExecution`, `SkipsAgain`) | After the commit: they read the same data |
| The untouched resources (`FindUntouched`): which barriers the body leaves out | From the skip answers, the compiled graph and the ticket's backings. The backings are the publication's plus the ticket's frame rebindings, both fixed when the ticket was prepared. No ledger state. |
| Record keys (`RecordKey`) | After the commit |
| The list it records into, idle | The run's copy is taken only after the copy's last run completed (`TakeCopyLease`), before the ticket is prepared |
| Late-latched values | Not read: the recording names latch-region addresses; the values are written into the regions before submission |

What does depend on the submission point stays there: the admission against the ledgers (`AdmitPersistentTicket`, under the
persistent sequencer, in submission order with every other submitter), the handoff and release barrier lists it implies, the
queue values each batch signals, the waits on other queues and other graphs, the upload lists of the commit's uploads, and the
submission itself. Those depend on what was submitted before, so they cannot move to the render thread without making it wait
for the submission thread.

## The change

1. `RenderGraph::RecordPersistentTicketLate(ticket)`: render thread, right after the commit (in `GraphHost::SubmitEpoch`, for
   both the threaded and the synchronous path). For each segment with an inline late batch it asks the skip answers once,
   finds the untouched resources from the ticket's backings, stores both in the segment, and records each inline packet's list
   (`PreparedRhiExecutionBatch::RecordAhead`). A kept list is still reused when its key matches; the render thread makes that
   choice now.
2. `SubmitPersistentTicket` takes the segment's stored answers and untouched resources instead of asking again. It uses them
   for the entry barriers it leaves out and for the ledger's unmoved resources, as before.
3. `Gather` submits the list recorded ahead. If a ticket reaches it without one, it records it there as before and counts
   `ORG.Execution.InlineRecordedAtSubmission`, which should stay 0.
4. A pass recording on the render thread that submits external work (`ExternalClient::SubmitRecorded`) would reach the queue
   ahead of earlier tickets the submission thread still holds, and ahead of its own ticket's earlier batches.
   `FlushRecordingSubmitCarry` is the hook such a submission already calls; while the render thread records late batches it
   logs an error once and counts `ORG.Persistent.SubmitWhileRecordingLate`. No pass does this today (the hook was a defensive
   path, ORG ae4cdda).

So the submission thread receives, per ticket: the recorded lists of every batch, the skip answers and untouched resources,
and the commit's uploads. It admits, records the handoff barrier lists (kept per lease and reused while the plan is the same,
so a steady frame records none), assigns queue values and submits.

Effects on the threads: the late batches' recording time moves from the submission thread to the render thread, and the
submission thread stops reading data the render thread may already be replacing for the next run. Comments in DCLF and the
frame-segment passes that say "the pass may record on the submission thread after the render thread published the next run"
no longer describe the code. The run-keyed storage behind them stays (it is still correct) and the comments say so.

The D3D12 workaround (decision 413, `keepsList` false on D3D12) is unchanged: D3D12 records its late batches every ticket,
now on the render thread. Lead crash6600 owns that path; main is told about any change near `keepsList`.

## The approved smaller items

- **Several kept lists per keyed batch.** A keyed inline batch keeps up to 6 lists (each with its own pool pair), keyed by the
  skip answers, the untouched signature and the record keys, and reuses the least recently used one when none matches. All
  of them belong to the run's copy, so all are idle when the copy's ticket is prepared. This covers the sky's cubemap faces,
  the ping-pong ImageSpace steps and the dynamic cubemap faces.
- **Cheaper list starts: measured, dropped.** The shared pools are made with `RESET_COMMAND_BUFFER_BIT`, so
  `vkBeginCommandBuffer` can reset the buffer itself and the explicit `vkResetCommandBuffer` can go. On the RX 6600 (driver
  32.0.21045) that made each list start about 54 us (begin with the implicit reset), against about 1 us for the reset plus 4 us
  for the begin. Capture `submitwork-av1`. Reverted. A whole-pool reset is not possible: pools are shared shards, and kept lists
  live in them. Kept lists (below) are what cuts list starts.
- **Streamline's hooks: not done.** CS and BasicRHI initialize Streamline with manual hooking. In that mode Streamline's
  `vkGetInstanceProcAddr` returns the loader's own `vkBeginCommandBuffer` and `vkCmdBindPipeline`; the cost is sl.common's
  `slHookVk*` calls BasicRHI makes after each one. sl.common keeps that state per thread and restores it after an evaluate it
  records (upscaling's evaluate; on the RX 6600 that is FSR or XeSS through Streamline, so the hooks matter there too). Skipping
  them for lists without Streamline work would leave sl.common's per-thread state stale, and its restore would bind a pipeline
  from another list, possibly destroyed. Doing it safely needs a replay of the list's current pipeline and descriptor sets into
  sl.common right before a native list is handed to an SDK (`DescribeForCommands`). Left for a later round; about 0.1 ms a frame.
- **One rendering pass per run of draws.** `RasterProgram::Draw` begins and ends a pass per draw. A `RasterProgram::PassRun`
  keeps the pass open across consecutive draws with the same attachments and render area, restores the viewport and scissor a
  draw changed, and ends it when the targets change or the run ends. Used by the sky, blood splatter and the shadow mask.
- **The HUD pass out of the interface batch: not done.** In the baseline capture the interface batch costs 124 us a record:
  the HUD's Scaleform pass is 60 us of it (20 binds, 48 indirect draws), and the 178 skipped passes 21 us, which is mostly their
  Tracy zones. Splitting the batch would save at most that and add a list begin and a submission entry. Not worth it now.

## Results (RX 6600, Opt + Tracy, trun scene, 6 s captures)

| | VK before (bv1) | VK after (av2) | D3D12 before (bd1) | D3D12 after (ad1) |
| --- | --- | --- | --- | --- |
| Submission thread ticket work (`SubmitThread.Ticket`) | 3.19 ms/frame | 1.24 | 4.11 | 1.66 |
| RecordInline on the submission thread | 67 calls, 1.61 ms | 0 | 66 calls, 2.44 ms | 0 |
| RecordInline on the render thread | 0 | 65 calls, 1.04 ms | 0 | 65 calls, 2.58 ms |
| Render thread busy (`RenderHalf` less `PresentPace`) | 3.46 ms/frame | 3.78 | 18.4 | 21.9 |
| Frame rate | 28.4 | 45.8 | 47.4 | 45.3 |

- The work moved, and on Vulkan it got cheaper. Kept-list variants removed the untouched churn (3.8 records a frame,
  68 us, to 0) and halved the skip and key churn (0.72 ms to 0.31 ms). The sky faces still record about 0.9 times a frame:
  their key holds the run's revision, so a new run misses every kept list. The kept batches cost 59 us a frame for 56 calls.
- On D3D12 (keeps-off, decision 413) every late batch still records each ticket, now on the render thread. The render
  thread takes on 2.6 ms, and the frame rate dropped 4%. Kept lists on D3D12 (crash6600's work) would recover most of it.
- Leave the Vulkan frame rates out of any comparison: bv1 ran without the lab's timing hold while other sessions were
  building. The thread times are CPU times on the threads named and do compare.
- One render pass per run of draws (`RasterProgram::PassRun`): shadow mask 46 -> 50 us, blood splatter (screenshot.clean
  batch) 61 -> 55 us, a faces-batch record about 560 -> 330-400 us.
- Correctness, native-vulkan on the final stage: quick (q3diag), sun-glare (sun, glare, eave occlusion as before), menu-ui (HUD
  and the CS menu over the world), clouds-water (clouds and their reflection in the lake). All passed and looked right by eye.
  Before the stage was warm, one quick (q1) drew a grey world: texture imports stayed parked with no import context while
  pipelines compiled. It did not come back in the six later runs on the same build. Watch for it.

## Left

- Recording runs serially on the render thread. The late batches are independent lists, so workers could record them in
  parallel. DCLF's CPU-pipeline sites share recorder state, so that needs a thread-safety pass first.
- The sky faces' record key (run revision) and Streamline's per-thread hooks (above).
- Handoff and release barrier lists are still recorded on the submission thread at admission (cached per lease; a steady
  frame reuses them). The upload lists of a commit's uploads too. Both depend on the ledger at admission.
- `ORG.Execution.InlineRecordedAtSubmission` and `ORG.Persistent.SubmitWhileRecordingLate` should stay 0.
