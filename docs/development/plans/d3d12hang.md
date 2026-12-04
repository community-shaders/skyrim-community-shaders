# d3d12hang: native D3D12 GPU hangs and device losses (2026-12-04)

Lead `d3d12hang`, branch `fix/d3d12-hangs`, base org_integration 080a098a2. The item: the native D3D12 timeouts and device
losses of 12-02 (`menuflash`, at `Journal Menu=show`) and 12-03 (`densecloud`: `clouds-sky` hang in
`NativeState::PaceQueuedPresent`, `clouds-layers` device removed 0x887A0006). Evidence kept in
`C:\Modding\CS-AB\aside\d3d12-failures-1203`.

## What the failures are

They are one defect: GPU work that never finishes, not a fence wait that is never signalled.

- The 12-03 hang's timeline report: the graphics queue had completed `ORG host graphics timeline` 181028, the end of one
  submission; the next one (93 lists) waited only on values already reached. The compute queue then waited on graphics values
  inside that submission. No wait was out of order. The render thread waits in `PaceQueuedPresent` because the GPU stopped.
- The 12-03 device loss: a 13.4 s stall, then TDR (0x887A0006). DRED: every list before `cs.sky.glare.draws.i0` finished; in
  that list the barrier finished and its ExecuteIndirect did not.
- Reproduced here about one run in six of `native-d3d12+clouds-layers` (3 of 18 at first). With the per-queue submit log
  (`env.BASICRHI_DX12_SUBMIT_LOG=1`) the stuck submission is the frame's first big graphics submission, whose waits are all
  reached. DRED's unfinished operation, over the failures: `cs.sky.glare.draws.i0`'s ExecuteIndirect seven times,
  `cs.view-atmosphere.composite.dispatch`'s twice, `cs.dclf.build-draws`/`sort-scan` once. The stall starts one to three
  seconds after a settings change, a load or a camera cut (each replaces resources: SSGI's history versions, Physical Sky's
  cloud resources), and ends in TDR after 2.7-13 s.
- The indirect arguments were sane when submitted (the submit log copies them at submission: the glare's draw read `6 1 0 0`).

## Cause

Inline late batches (passes recorded at execution, `OwnedRecordingList::inlineAtExecution`) whose passes are keyed by their
skip answers keep their command list and submit it again without recording (`PreparedRhiExecutionBatch::RecordInline`'s
kept list). On D3D12 a kept list submitted again hangs the GPU once the resources around it have been replaced; the same
batch recorded again at each submission never did. The sun glare (native since 12-03, `48ed22816`) is the most exposed: one
draw with the same key for minutes. When its list was never kept, the hang moved to the next keyed late pass (Atmosphere and
Fog's composite dispatch).

Which resource the kept list reaches is not pinned down. These were each tested and ruled out (each still hung):

| Hypothesis | Change tested | Result |
| --- | --- | --- |
| Indirect arguments in the GPU upload heap | frame arena in host memory | hang (glare) |
| The glare's vertex stage depth read | `GetSunGlareVisibility` returns 1 | hang (glare) |
| Push-index CBV tables' static descriptors | `DESCRIPTORS_VOLATILE` | hang (glare) |
| The list names versions a declaration move replaced | kept lists recorded again after any move | hang (glare, composite) |
| The list names a destroyed resource | per-list handle tracking, re-record when one is dead | never fired; hang (glare) |
| A latch region asked for a retired run | `LatchBlock::At` check (kept as telemetry) | never fired |

And these isolate it:

| Build | Runs | Failures |
| --- | --- | --- |
| base (this branch, telemetry only) | 18 | 3 |
| native sun glare off | 16 | 0 |
| the glare's list never kept (unique key) | 4 | 1 (composite dispatch) |
| no kept late lists at all | 9 | 0 |
| fix: no kept late lists on D3D12 | 16 | 0 |

## Fix

OpenRenderGraph: `OwnedRecordingList::keepsList`, false for a D3D12 queue (`RenderGraphPersistentExecute.cpp`), so on D3D12
every submission records its inline late batches. Vulkan and guest keep their lists as before.

Cost: the submission thread records the late batches each frame, about 1.3 ms more a frame on this machine
(`[Pacing]` submit 2.4 ms -> 3.8 ms a frame in `clouds-layers`); the frame stayed paced there.

## Telemetry added

- BasicRHI (`BASICRHI_DX12_SUBMIT_LOG=1`): each submission keeps its lists' first indirect commands with their pass label and
  the argument words it found (CPU-visible buffers). The stall report lists the unfinished submissions' commands, and a DRED
  report lists every logged command whose counts reach 2^24.
- OpenRenderGraph: `LatchBlock::At` logs a region asked for a run whose lease retired (`FrameArena::Retired`).

## Left

- The invariant a kept list breaks on D3D12. Next: with keyed lists on, capture a hang with a GPU crash dump tool that names the
  faulting resource (NVIDIA Aftermath on the D3D12 device), or compare a kept list's commands with a fresh recording of it.
- Vulkan has the same kept lists; no hang was seen there, but it was not tested here.
- `cs.dclf.build-draws`/`sort-scan` (one failure, `l3`, right after a load): not a keyed late pass; it may be another defect.
- The 12-02 `menuflash` stall had no DRED; it fits the same pattern (a menu replaces resources) but is unconfirmed.
- D3D12 debug layer findings, not chased: buffer writes on graphics and compute overlapping (id 1047, 'BasicRHI packed buffers',
  'CS described buffer'), and with GPU-based validation a texture read in COPY_DEST layout.

## Runs

With the fix, `native-d3d12+clouds-layers` x1-x16 passed, `native-d3d12+clouds-sky` y1-y4 passed and `native-d3d12-tour`
y5 passed. The shots show the sun glare, the clouds and Whiterun as expected.

Kept (diagnostic runs deleted): `1204-045727-...-clouds-layers-x1`, `1204-051020-...-clouds-layers-x16`,
`1204-051151` to `1204-051418` (`clouds-sky-y1`..`y4`), `1204-051508-...-tour-y5`.
