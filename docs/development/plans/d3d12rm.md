# d3d12rm: native D3D12 device removal at state changes on the RX 6600 (2026-12-05)

Lead `d3d12rm`, branch `fix/d3d12-state-change` in `org-port-worktrees/wt-a`, base org_integration 3270c7b0d. Continues
`plans/crash6600.md` (bisect, earlier A/Bs). Not fixed: the cause is narrowed, not found.

## Crash markers reworked (committed, BasicRHI)

crash6600's D3D12 markers reported "no list in flight" because of how they were read, not because nothing was in flight:

- A list counted as in flight only when its begun and finished ids differed. A list stalled in a draw after a label has
  begun == finished (both at that label, when a barrier holds the command processor), so it was skipped.
- One slot per list: a list reset while its last submission runs, or a kept list submitted again, mixed recordings in one slot.

Now each recording takes a slot of its own (oldest free slot first; a slot stays its recording's while the list may submit it
again). Each submission stamps its recordings' slots with a sequence number, the queue and the time, and clears the pair of a
recording submitted again. The removal report lists, per queue, the newest submission that finished and every submitted
recording that did not, with the markers around where it stopped, and when it was submitted and recorded.

Also (hang mode only): a timeline destroyed while a queue has not yet passed a wait or signal on it is logged
(`D3D12 timeline '...' destroyed while queue ...`).

## What the markers show

Runs `native-d3d12+window-resize` on stage `d3d12rm`/`d3d12rmx`. Every one lost the device; device creation kept working.

| Run | In flight at the reset |
| --- | --- |
| d3rm-mk3 | sky faces' `clouds.i0` draws (DCLF sky family) |
| d3rmx-hold1 | `cs.dclf.main-opaque` draws (a staged recording's first submission) |
| d3rmx-grave1 | `cs.dclf.shadow.view` draws |
| d3rm-latch1, d3rmx-quar1 | `cs.dclf.main-opaque` draws, first submission of the new epoch 1 graph |
| d3rm-mk4 | `cs.skylighting.update-probes`, right after `cs.physical-sky.clouds.ambient.layout` |
| d3rm-mk5 | `cs.physical-sky.clouds.shadow-volume.history` and a kept list in `cs.physical-sky.clouds.ambient-sh` |

In mk5 (with submit times) the graphics queue had started work submitted 1.2 ms before the report, compute 2.5 ms, upload
7.7 ms: nothing of ours was stuck for long. So the reset is not a hang on our queues timing out (TdrDelay is the default 2 s,
no System-log TDR event). It is sudden: a GPU fault, or a reset caused elsewhere, with whatever was running caught. The work in
flight is always the clouds or a reader of their outputs (main opaque and the faces read the clouds' frame textures, Skylighting
and the shadow view read the shadow volume), which fits crash6600's bisect (clouds off passes). The removal comes 10-70 ms after
DCLF's epochs 0, 1, 5, 8, 9 attach in the resize runs (all CS epochs attached about 200 ms before), and during the CS graphs'
teardown in sweep6600's journal run.

## Ruled out here (each still lost the device)

| Suspect | How | Run |
| --- | --- | --- |
| A retired graph still submitting or recording late | log in SubmitPersistentTicket / RecordPersistentTicketLate | mk3: never fired |
| A timeline destroyed while a queue waits on it | the check above | mk3: never fired |
| A host write into a stable run's latch or gate region the GPU still reads | `org.latch_write_check=1` | latch1: 0 events |
| Use after free of D3D12 memory | resources (and packed spans) and heaps kept 3 s after destruction | grave1 |
| Descriptor slot or buffer view-ref reuse | freed slots and pairs not reused for 3 s | quar1 |
| Retired graphs torn down too early | retired graphs held 3 s | hold1 (died earlier, at world-ready) |
| A missing barrier between lists | global barrier (UAV and copy writes to every read, SYNC_ALL) at each direct list's begin | gb2 |

The variants were never committed.

## Left

- What faults. On AMD D3D12 nothing names it: DRED reports no page fault, and RGD is not allowed near D3D12 runs (it locked the
  PC). A resize run on an NVIDIA card with Aftermath would name the faulting resource, if the defect shows there (listlife saw
  the same family, a DCLF glare ExecuteIndirect stall after staged switch-ins, on the RTX 5080).
- Candidate not tested: the clouds' imported targets (feature textures such as the shadow volume and the ambient sources, and
  the engine's reflection cube read by `ambient-sh`) used in a layout their new graph's first recording does not expect. A layout
  mismatch on a compressed texture can fault on AMD, and Vulkan's GENERAL layouts would hide it. A test: give every non-depth
  texture `ALLOW_SIMULTANEOUS_ACCESS` (no compression, layouts relaxed) and see whether resizes survive.
- Candidate not tested: a per-frame clouds pass whose first run after an attach reads its gated indirect arguments or a
  history before anything wrote them.
- Kept: runs `*-d3rm-mk3`, `*-d3rm-mk5` (markers with times), `*-d3rmx-gb2` (global barrier variant). Stage `d3d12rm` (the
  committed build).
