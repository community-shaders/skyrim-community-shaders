# frame-timing: the F10 window's numbers, and present pacing

Lead `frame-timing`, branch `perf/frame-timing` (org_integration ca292a258, then 5458d1d3f merged in), worktree
`org-port-worktrees/frame-timing`. /O2 builds (`build/Opt`: Dev-Fast with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`),
AE 1.6.1170, RTX 5080, 16 CPUs. Ground truth is Intel's console PresentMon 2.4.1, recording every present of the game
(`run.presents`). The timing block at the end ran with quiet CPUs and the other leads holding their builds.

## Summary

- **The F10 window measured the wrong thing and showed it badly.**
  - It timed its own Present hook on the render thread. That is the native render thread's loop, not the present, which goes
    out later on the submission thread.
  - Its frame-time text and the draw-call table's "Total" were one sampled frame every half second.
  - Its graph spanned the mean ± 2σ with a 2 ms floor, so a 1 ms jitter at 150 fps swung across the whole graph.
  - Its averages and 1% low were about right: in native they match PresentMon within a frame.
- **The instability was also real.** In native, 2-5% of renders took 12-15 ms longer. The render thread waited in
  `org::GraphHost::WaitTicket`, because ORG's single async-epochs thread was blocked on the GPU in `TakeCopyLease`, preparing
  another epoch's ticket ahead of time. It was worst while walking (cells loading, the GPU behind) and in native D3D12 all the
  time.
  - Fixed in ORG: the ticket is put off and the thread goes on.
  - Final block, against org_integration 5458d1d3f:
    - native Vulkan walk: p99 18.9 → 9.4 ms, intervals over twice the median 208 → 26 a minute, overlay 1% low 41 → 79;
    - native D3D12 still: p99 21.2 → 9.8 ms, 1240 → 0 a minute, 129 → 132 fps;
    - native Vulkan with the update cap off, still: p99 9.5 → 8.8 ms, 71 → 0 a minute.
- **Guest presents are uneven with the decoupled lane.**
  - Presents come in a three-pass cycle, roughly 9 / 3.7 / 6.7 ms: one lane pass and two main-only passes per lane step, about
    51 steps a second.
  - In lockstep they are even, at the same frame rate.
  - Default left decoupled (director, user decision). The cause and the options are in section 5, as an open item.
- **The F10 window now** shows:
  - the mean present interval with the longest one, stamped where the frame goes to the swap chain;
  - each thread's CPU time a frame (render or main, submit, main per pass), with its busy share;
  - the render thread's wait for the GPU or the display;
  - main-loop passes against rendered frames, with lane steps.
  Its readouts are means over the update interval, and its graph starts at zero.
- cs-test can now record every present beside a run (`run.presents`) and report the pacing per segment (`pacing.py`), with the
  overlay's own readings next to it.

## 1. Commits

| Commit | Component | What |
|---|---|---|
| 958c48058 | misc (overlay) | fix(perf-overlay): time presents where they happen |
| ea495278f | misc (cs-test) | test(cs-test): record presents and report pacing |
| 2f74fa99b | ORG integration | perf(org): bump ORG for put-off copy tickets |
| ORG 566f4f5 on `perf/copy-defer` | ORG | perf(host): put off a busy copy's ticket, do not wait |
| 1925d1616 | | merge of org_integration 5458d1d3f (lane-hang's fixes) |

**Needs pushing:** OpenRenderGraph `perf/copy-defer` (566f4f5, on e855446).

A lane commit that made guest and D3D11 lockstep by default was dropped after the director's ruling (section 5).

## 2. What the F10 window measured (before)

`PerformanceOverlay::UpdateMetrics`, called from the Present hook (`Hooks.cpp`, after `WaitFramePace`), once per
`State::frameCount`:

| Shown | What it was |
|---|---|
| FPS / 1% low (table) | Mean and worst-1% mean of `frameTimeHistory`: QPC deltas between successive UpdateMetrics calls, the last 600 frames (about 4 s at 150 fps). Refreshed every `UpdateInterval` (0.5 s). |
| Graph text "x FPS y ms" | `smoothFps`/`smoothFrameTimeMs`: **one frame's** interval, sampled every 0.5 s ("Sampling white noise ..." said the code). |
| Draw-call table Total / Other / Present rows | The same single sampled frame, so "Other" (total minus the timed GPU passes) jumped too. |
| Graph | The 600 intervals, with a y range of mean ± 2σ, at least ± 2 ms, smoothed. |

- Thread: the thread that runs the Present hook: native's render thread ("CS native render thread"), or the main thread in guest
  and D3D11. Both timestamps are CPU (QPC), at the end of the hook's present chain and frame pacing.
- In native, the hook's present only queues the present. `QueuedPresent` runs it on the submission thread, so the hook's
  interval is the render thread's loop.
- Under the decoupled lane, the hook runs on the render thread (native) or once a main pass (guest, D3D11), so it never counted
  main iterations directly. In native, main iterations do not reach it.
- Frame generation: the post-FG row used FSR's presented counter or the DLSS-G multiplier. Unchanged.

Against PresentMon (base ca292a258, `B-nv-base`, native Vulkan, update cap 60, uncapped frame rate):

| Segment | PresentMon rate, median, p99 | Overlay [Pacing] avg, 1% low, p99 |
|---|---|---|
| still | 157.4/s, 6.36, 7.52 ms | 157, 128 (7.8 ms), 7.41 ms |
| walk | 148.7/s, 6.71, 8.95 ms, max 20.0 | 149, 52 (19 ms), 8.26 ms |

So the aggregate figures were right. What made the window unstable was the single sampled frame, the graph scaling, and the real
12-15 ms stalls (section 3), which put the 1% low at 50 while walking.

In guest, the hook's interval is the main loop's, not the presents: DXVK presents on its own thread. The overlay's p99 read
7.3-8.5 ms where PresentMon read 9.1-10.5 ms. This gap remains (section 6).

## 3. Attribution: the 12-15 ms record stalls (native)

- Seen in every native run with the stall probe: crowd-anim, pose-watch, pacing.
  - Bimodal `r.record` in `stall-renders.csv`: 1.5 ms normally, 12-15 ms in 2-5% of renders.
  - Lockstep and decoupled alike.
- Render thread sampled with the no-admin stack sampler, given per-sample QPC times and joined to the stall probe's record
  windows (`py/stall2.py`). In records over 8 ms:
  - 51% `GraphHost::Async::WaitTicket` ← `GraphHost::SubmitEpoch` (no ticket ready), from DCLF's shadow epochs
    (`IndirectDraws::ExecuteShadowFrame`) and the post chain;
  - plus the pinned-copy repin path (`SubmitEpoch` line 3812).
- "ORG async epochs" thread sampled the same way. During those records, **86.6%** of its samples were in
  `GraphHost::TakeCopyLease` → `HostWait` (the NVIDIA driver's sync-object wait), from `PrepareTicket`. That is 2.5% of its
  samples outside them.
- Cause:
  - A revision-driven epoch's next ticket is pinned to the next frame slot's copy (`SetEpochCopy`). It is prepared ahead (Depth),
    so that copy's last run, 4 frames back, can still be on the GPU.
  - `TakeCopyLease` waited for it on the one host thread. Meanwhile no other epoch got a ticket, and the render thread waited for
    those.
  - It needs the GPU to be behind the render thread, which is why it showed while walking (heavier GPU frames) and in D3D12
    (constantly).

Fix (ORG `perf/copy-defer`):
- `TakeCopyLease` no longer waits on a copy whose run is not done. It marks the epoch's preparation as put off and returns.
- The preparation loop moves on to the next epoch and does not count the put-off one as prepared, so the thread sleeps on the
  submitted runs' completions when it has nothing else to do. Their completion wakes it, and it prepares the ticket.
- The render thread waits only when the epoch it needs has a copy still on the GPU. `copyWaits` now counts put-off tickets.

## 4. Pacing before and after

Final block: base `dir2` (org_integration 5458d1d3f, a clean Opt build), branch `ft-br2` (1925d1616 + ORG 566f4f5), back to
back, quiet CPUs, `pacing` config. Values are present-to-present intervals from PresentMon. ">1.5x" and ">2x" count intervals
over 1.5 and 2 times the segment's median, a minute.

| Mode, segment | base dir2: rate, median, p99, max, >2x/min (overlay 1% low) | branch ft-br2 |
|---|---|---|
| native Vulkan, still | 157.4, 6.33, 7.64, 8.5, 0 (131) | 157.8, 6.35, 7.35, 8.0, 0 (132) |
| native Vulkan, turn | 156.5, 6.37, 7.62, 8.4, 0 (117) | 156.7, 6.39, 7.59, 8.2, 0 (126) |
| native Vulkan, walk | 153.1, 6.39, **18.86**, 31.4, **207.5** (41) | 154.6, 6.43, **9.35**, 30.1, **25.9** (79) |
| native D3D12, still | 128.6, 5.82, **21.16**, 22.1, **1240** (44) | 132.0, 7.62, **9.76**, 10.4, **0** (101) |
| native D3D12, turn | 131.0, 6.06, 20.95, 21.9, 1141 (45) | 134.1, 7.60, 9.61, 10.3, 0 (101) |
| native D3D12, walk | 145.1, 6.36, 19.86, 44.0, 493 (36) | 147.2, 6.83, 9.58, 38.7, 29 (86) |
| native Vulkan, update cap off, still | 142.2, 7.00, 9.46, 18.7, 70.6 (52) | 143.7, 6.94, 8.75, 10.0, 0 (109) |
| native Vulkan, update cap off, turn | 141.5, 7.00, 11.25, 18.9, 84.7 (63) | 142.8, 6.98, 9.09, 9.6, 0 (110) |
| native Vulkan, update cap off, walk | 139.2, 7.04, 16.07, 46.4, 87.6 (49) | 139.7, 7.08, 10.11, 51.2, 19.5 (44) |
| native Vulkan, CS limiter 57, still | 56.7, 17.61, 18.61, 19.5, 0 | 56.7, 17.63, 18.65, 19.1, 0 |
| native Vulkan, CS limiter 57, walk | 56.6, 17.62, 25.50, 40.6, 6.5 | 56.6, 17.62, 24.71, 40.2, 9.7 |
| guest (decoupled), still | 153.4, 6.83, 10.57, 12.7, 0 (>1.5x 141) | 154.0, 6.83, 10.75, 13.0, 0 (>1.5x 120) |
| guest (decoupled), walk | 145.9, 6.95, 14.89, 22.0, 120 | 146.5, 6.94, 14.51, 21.2, 114 |
| guest lockstep (CS_SIM_LANE), still | | 152.6, 6.48, 9.08, 12.5, 0 (>1.5x 21) |

- The D3D12 median rises because the base's median sat on the short frames between stalls. The rate rises 128.6 → 132.0.
- What is left in native walking (26 a minute over twice the median, max 30-50 ms in both builds) is not the copy wait. It comes
  with cell loads. Not attributed this round (section 6).
- The CS limiter's walk excursions are the same in both builds.

F10 readings against PresentMon (branch, from the `[Pacing] shown:` log line, the last update interval in the segment):

| Run, segment | PresentMon median, rate | Shown present interval, presents/s | Other rows shown |
|---|---|---|---|
| native Vulkan still | 6.35 ms, 157.8/s | 6.36 ms, 157.6/s | render 1.40 ms/frame (22%), wait 4.92 ms; submit 2.18 ms (34%); main 2.82 ms/pass, 60 passes, 60 lane steps |
| native D3D12 still | 7.62 ms, 132.0/s | 7.86 ms, 127.4/s | render 1.49 ms, wait 6.31 ms; submit 2.55 ms |
| native Vulkan, update cap off, still | 6.94 ms, 143.7/s | 6.98 ms, 142.9/s | main 1.26 ms/pass (80%), **635 passes/s, 60 lane steps/s** against 143 frames |
| native Vulkan, CS limiter 57 | 17.63 ms, 56.7/s | 17.66 ms, 56.6/s | render 1.72 ms, wait 1.35 ms (the limiter's sleep is not in wait) |
| guest still | 6.83 ms, 154.0/s | 6.51 ms (a mean), 153.7/s | main thread (draws) 2.91 ms/frame, 154 passes, 52 lane steps |

Before, the same rows were one sampled frame. In the base's walk, the 1% low (41-52) was right about the stalls, while the
frame-time text jumped between about 6 and 20 ms depending on which frame it sampled.

First block (base ca292a258 `ft-base` against `ft-br` = ca292a258 + overlay + ORG fix + the dropped lane change), quiet CPUs:

| Mode, segment | base: rate, median, p99, max, >2x/min | branch |
|---|---|---|
| native Vulkan still | 157.4, 6.36, 7.52, 8.5, 0 | 157.6, 6.36, 7.67, 8.0, 0 |
| native Vulkan walk | 148.7, 6.71, 8.95, 20.0, 88 | 150.2, 6.66, 7.81, 9.1, 0 |
| native D3D12 still | 118.1, 7.43, 23.37, 24.1, 888 | 127.7, 7.87, 10.25, 11.0, 0 |
| native D3D12 turn | 122.0, 6.37, 22.61, 23.9, 1176 | 130.3, 7.74, 10.07, 11.5, 0 |
| native D3D12 walk | 138.6, 6.59, 19.35, 20.1, 736 | 139.0, 7.41, 9.34, 10.5, 0 |
| native Vulkan capped (57) walk | 56.7, 17.66, 18.98, 22.5, 0 | 56.7, 17.63, 18.88, 19.6, 0 |
| D3D11 walk | 49.4, 19.89, 27.49, 36.3, 0 | 50.1, 19.70, 27.63, 40.8, 3 |

D3D11 runs every pass as a lane pass (under 60 passes a second), so nothing changed there.

## 5. Guest and the decoupled lane (open item)

Measurements (quiet CPUs; `B-gu-base` decoupled, `B-gu-br` lockstep through the dropped change, `C-gulock` lockstep through
`CS_SIM_LANE=lockstep`):

| guest | rate | median | p99 | >1.5x/min | >2x/min |
|---|---|---|---|---|---|
| decoupled, still | 153.6 | 6.84 | 10.49 | 162 | 0 |
| lockstep, still | 152.5 | 6.51 | 9.10 | 21 | 0 |
| decoupled, turn | 151.2 | 6.95 | 11.64 | 395 | 0 |
| lockstep, turn | 152.5 | 6.52 | 8.69 | 0 | 0 |
| decoupled, walk | 145.8 | 7.00 | 14.56 | 645 | 130 |
| lockstep, walk | 146.2 | 6.66 | 12.24 | 240 | 65 |

- With CPUs busy (a build beside the run), the gap was much bigger: decoupled 106/s presenting 4/13/4/13 ms, lockstep 122/s
  even. My earlier note that decoupled is slower held only under that contention. With quiet CPUs the rates match.
- Why it is uneven:
  - In guest the main thread draws every pass, so every pass length reaches the presents.
  - Decoupled, a lane pass takes 8.3-8.9 ms against 5.4 ms for a main-only pass (`[Lane] window`). A lockstep pass, which does
    all of it, takes 6.5 ms.
  - The lane pass's extra 1.8 ms over lockstep: `ClearLists` runs the player's update and `PlayerMovementAndAnimation` on the
    main thread before the frame jobs start, where lockstep runs them in the engine's order beside the jobs.
  - Without the overlapped tail (native only: guest's Main::Draw reads the scene the tail writes), it also joins lists 5-7
    before drawing.
- The step rule (`g_accReal + 0.5 * pass >= period`, then a reset) makes every third pass a lane pass: 51 steps a second at
  60 Hz. Presents then cycle about 9 / 3.7 / 6.7 ms. The 3.7 is shorter than any pass, because DXVK's presenter sends two queued
  frames close together once the long pass ends.
- Options, by expected gain:
  1. Run the lane pass's player update and movement in the engine's place (beside the frame jobs), as lockstep does. Main-only
     passes keep the main-thread path. Expected: lane pass about 6.5 ms, near the main-only 5.4. Most of the unevenness goes, at
     no rate cost. Needs rw-b5's reasons for running them first rechecked (the frame jobs read the player's delta).
  2. The overlapped tail in guest. Needs the draw-against-tail race solved, as native solved it with snapshots. Larger.
  3. A present pacer in guest and D3D11: present no earlier than the last present plus the cycle's mean. Simulated on the
     measured 8.3/5.4/5.4 cycle: intervals 8.3/6.4/6.4 against 9/3.7/6.7, but 143 instead of 157 fps. Not done: it trades rate
     for evenness, which is the user's call.
- Not changed this round.

## 6. Noted for later

- **Guest present stamp.** In guest, `FrameTiming` stamps the Present hook's call, not DXVK's queue present. DXVK presents
  from its own thread, with more jitter (overlay p99 8.5 ms where PresentMon read 9.1 ms).
  - To fix: a callback from DXVK's presenter after `vkQueuePresentKHR`, through the interop, with the overlay stamping from it.
  - Needs a DXVK change and its separate build.
- **Guest with the stall probe is fatal at plugin load.**
  - `StallProbe::InstallLookHops` detours SetJobTaskEvent (SE 68165 / AE 69514) outside native before the copy group's
    install. The copy group's byte check then fails: "SetJobTaskEvent ... not the engine's code".
  - So `guest+judder-walk` and guest with `cs.stall_probe` cannot run. The pacing config's guest runs turn the probe off.
  - Fix: the copy group's guest detour calls the probe's stage hop, and the probe does not detour there.
- **Reflex sleep is not in "wait".** With the CS limiter on, the render thread's sleep in Reflex is not counted as wait, so
  render busy plus wait is well under the interval (capped: 1.9 ms CPU, 1.5 ms wait, 17.6 ms interval). A third figure, "limiter
  sleep", would make the row add up.
- **GPU time.** The window shows the render thread's wait for the GPU, not GPU busy time. A timestamp pair around each frame on
  the graphics queue (native) would give it. PresentMon's MsGPUBusy is the reference.
- **Display intervals.** PresentMon's MsBetweenDisplayChange read NA in every run (non-elevated, displays allowed to sleep), so
  only present intervals were compared. Vsync was not tested for the same reason.
- **Native walk excursions that remain.** About 20-30 intervals a minute over twice the median, max 30-50 ms, in both builds,
  with cell loads. Next step: the same sampling join (render thread and async thread against `stall-renders.csv`) on
  `native-vulkan+pacing`'s walk segment. Expected gain: walk p99 9.4 ms → about 8.
- **Lane step rate.** At about 150 passes a second, 60 Hz becomes 51 steps a second (section 5). Carrying the remainder would
  give 60 a second, but with a 2/3-pass cycle that is less regular. Leave it until option 1 is done.

## 7. Runs

All in `C:\Modding\CS-AB\runs`. Stages: `ft-base` (ca292a258), `ft-br` (first branch), `ft-br2` (final), `dir2` (the director's
5458d1d3f, base for the final block).

- Attribution:
  - `*-ft-base-native-vulkan-pacing-s2`: render-thread samples;
  - `*-s3`: ORG async-thread samples;
  - rw-b5c's `crowd-anim` and `pose-watch` runs: the same bimodal record in older runs.
- Guest lockstep vs decoupled under build load: `g4`, `g5lock`.
- First timing block: `B-<mode>-base`, `B-<mode>-br`. `B-nvunc-*` overlapped a build: not used.
- Final block: `C-<mode>-dir2`, `C-<mode>-ft-br2`, `C-gulock-ft-br2`.
- Quick passes on `ft-br2`, all passed: `native-vulkan+quick`, `native-d3d12+quick`, `guest+quick`, `d3d11+quick` (label `Q`).
- This area's config, `pacing`, passed in native Vulkan, native D3D12, guest and D3D11.
- `-DSC_UNITY_BUILD=OFF` build of 1925d1616: clean (941 steps, no errors).

## 8. Decisions

- The F10 present interval is stamped at the swap chain: the native submission thread, or the Present call elsewhere. The
  overlay's text and the draw-call totals are window means, never one frame.
- ORG's async thread never waits on the GPU for a ticket it prepares ahead. It puts the ticket off and serves the other epochs.
- The simulation lane stays decoupled by default in every mode (user decision). The guest pacing cost is an open item
  (section 5).

Proposed decision-log line:

> **frame-timing: the F10 window times real presents; ORG's host thread no longer waits on a busy copy**
> ([frame-timing.md](frame-timing.md)). The overlay timed its own Present hook and showed one sampled frame every half second.
> FrameTiming now stamps presents where they reach the swap chain, and shows thread CPU, the GPU wait and passes against frames.
> 2-5% of native renders stalled 12-15 ms because ORG's single async thread waited on the GPU for an ahead ticket's copy. It now
> puts the ticket off: native Vulkan walk p99 18.9 → 9.4 ms (intervals over twice the median 208 → 26 a minute), D3D12 still p99
> 21.2 → 9.8 ms (1240 → 0 a minute). Guest stays decoupled; its uneven presents (the lane pass's serial player update) are an open item.
