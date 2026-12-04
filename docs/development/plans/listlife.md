# listlife: is the D3D12 kept-list hang a command list lifetime defect? (2026-12-04)

Lead `listlife`, branch `diag/list-lifetime`, base org_integration f373594d2 (decision 413). A diagnostic task: it tests the top
suspect of the rerecsurvey survey for the hang in `plans/d3d12hang.md`. The suspect was a kept D3D12 command list submitted
again, or its allocator reset, while its last submission is still running.

## Answer

The suspect is ruled out. The hang happens with no list submitted while it is pending and no allocator reset in flight.
Kept lists also stop hanging when the only change is a short delay at each resubmission, so keepsList=false probably avoids
the hang through its timing (the submission thread takes longer), not through the new list.

## Checks added (switches, off by default)

- `org.list_lifetime` (`BASICRHI_LIST_LIFETIME`): 1 logs, 2 logs and ends the process.
  - BasicRHI D3D12: each list keeps the first fence its last submission signals, and that value. Submitting a list again
    before that value is reached, submitting it twice in one submission, and resetting its allocator before then are logged
    with the list's name, its labels (the passes), both fence values and the caller's stack. A list reset while pending is
    logged as legal (D3D12 allows it; only the allocator must wait).
  - ORG: an inline late batch keeps the signal of the submission that last held its list (`Gather`). Submitting the kept
    list again, or beginning it again, before that signal is reached is logged. A counter line ("kept inline lists submitted
    again N times (checked)") shows the check ran.
- `org.d3d12_keep_lists` (`CS_ORG_D3D12_KEEP_LISTS`, temporary): keeps inline late lists on D3D12.
- `org.kept_list_delay_us` (`CS_ORG_KEPT_LIST_DELAY_US`, temporary): spins this long at each kept list submitted again.

The first version of the BasicRHI check used the queue's progress fence, which the GPU signals after the submission's own
signals. The copy upload service reuses a list once its batch signal is reached, so the check flagged it one value early (runs
k1, k2). The check now uses the submission's first signal; it found no events afterwards.

## Runs (native-d3d12+clouds-layers, RTX 5080)

| Set | Switches | Runs | Failures | Lifetime events |
| --- | --- | --- | --- | --- |
| k4-k20 | keeps on, checks on | 17 | 3 (k11, k17, k20) | 0 |
| f1-f6 | keeps off, checks on | 6 | 0 | 0 |
| d1-d16 | keeps on, checks on, 30 us delay per kept resubmission | 16 | 0 | 0 |

- k11, k17 and k20 each end in the known device loss: DRED's unfinished operation is the ExecuteIndirect of
  `cs.sky.glare.draws.i0`, after a 2.5 s stall, with no page fault. In k11 the stall began right after two staged builds
  switched in (deferred+water and water, SSGI versions replaced). Each of those runs checked about 65,000 kept-list
  resubmissions and logged no event.
- The delay cost more than intended. About 44 kept lists are submitted again each frame, so the spin should add about
  1.3 ms (the re-recording cost), but the `[Pacing]` submit time was 5.4-6.5 ms a frame (k runs 3.1 ms, keeps off 3.8 ms in
  d3d12hang). A shorter delay was not tried. At the keeps-on failure rate (3 in 17), 16 clean
  runs happen by chance about 4% of the time.
- Vulkan with validation (`native-vulkan+clouds-layers`, `org.validation=true`, keeps on): the run never left the main menu
  (60 fps, 0 game updates, timed out at 420 s), so it does not show whether VUID-vkQueueSubmit-pCommandBuffers-00071 fires
  in the world. The menu frames logged no 00071.

## What the evidence points to

- The kept list's contents and lifetime are not the cause: the same kept lists run clean when submitted a little later.
- What is left is a race that depends on when the glare's list reaches the GPU, relative to CPU work for the same or the next
  run. The glare's commit writes its latched constants and opens its indirect draw (`LatchBlock::WriteValue`,
  `RunGate::OpenDraw`, SkyDraws.cpp:565-585) into regions pinned for a stable run. Those regions are reused each frame of
  that run. An ExecuteIndirect that never finishes, with no page fault, fits arguments read while they are being rewritten or
  closed.
- Next diagnostic: the same kind of check one level up. At each CPU write to a stable run's latch or gate region, assert that
  the GPU work that last read that region has completed (the run lease's points, GraphHost). With the submit log, also read
  the glare's argument words after a stall from the region itself rather than at submission.

## Left

- The cause of the D3D12 hang (the workaround in decision 413 stays).
- The Vulkan validation run in the world: the validation menu stall needs a look first.
- The temporary switches (`org.d3d12_keep_lists`, `org.kept_list_delay_us`) go when the cause is fixed. `org.list_lifetime`
  can stay as a check.

Kept runs: `1204-115047-listlife-native-d3d12-clouds-layers-listlife-k11` (failure with checks on),
`1204-121627-...-listlife-f1` (keeps off), `1204-125723-...-listlife-d16` (delay). Other diagnostic runs deleted.
