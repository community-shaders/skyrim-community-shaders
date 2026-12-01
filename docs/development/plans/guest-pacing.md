# guest-pacing: even presents in guest with the decoupled lane

Lead `guest-pacing`, branch `perf/guest-pacing` (org_integration 7154256b7), worktree `org-port-worktrees/guest-pacing`. /O2 builds
(`build/Opt`: Dev-Fast with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170, RTX 5080, 16 CPUs. Follows
[frame-timing.md](frame-timing.md) section 5 ("Guest and the decoupled lane"). Present intervals are PresentMon's (`run.presents`,
`tools/cs-test/pacing.py`); ">1.5x" counts intervals over 1.5 times the segment's median, a minute.

## Summary

- **Guest decoupled is now as even as lockstep, at no rate loss** (quiet CPUs, back to back against 7154256b7, `pacing`):
  standing still, intervals over 1.5x the median 190 -> 14 a minute and p99 10.98 -> 8.64 ms, at 151.3 -> 152.7 presents a second
  (lockstep on the base: 7 a minute, 8.69 ms, 152.1/s). Turning 346 -> 28 a minute, walking 639 -> 198 (lockstep 230).
- **The cause was not the player.** The lane pass's serial player work is 0.36 ms (0.25 of it runs on the main thread in lockstep
  too). A lane pass waited about 2 ms at the frame-job wait for lists 4-7, which in guest started only after the present: the copy
  group held the engine's stage 5 until its seal after Main::DrawFrame, and stage 9 comes after the present.
- **Fix:** right before the blocking present, guest seals the update's copy group (releasing stage 5) and sets stage 9, so lists 4-7
  run during the present's wait. Lane pass 8.28 -> 6.31 ms, equal to a main-only pass (6.34). Lockstep gains the same (frame-job wait
  1.5 -> 0.01 ms a pass).
- **The step rule** now follows a fixed grid: 60.0 lane steps a second at 60 Hz (was 50.7-51.9), so NPCs animate at the configured rate.
- frame-timing's option 1 (the player's movement and animation in the frame jobs) was built, measured at 0.11 ms, and dropped. No
  overlapped tail in guest and no present pacer: nothing is left for them.
- d3d11 (GPU-bound at 44 fps, every pass a lane pass) and native Vulkan are unchanged within noise.

## 1. Attribution

frame-timing's reading was that a decoupled lane pass costs 8.3-8.9 ms against 6.5 for a lockstep pass because `ClearLists` runs the
player's update, movement and animation on the main thread before the frame jobs. The `[Lane] window` line now splits each pass
type into the main thread's CPU time, the present's wait (guest and d3d11 present on the main thread), the frame-job wait (from
UpdateTimeManager's site to the sync point) and, on lane passes, the player's part before the frame jobs. Guest, `pacing`, still
segment, CPUs not fully quiet (others up to 5.4 CPUs), 7154256b7 behaviour (`CS_SIM_LANE_STEP=reset`, `CS_PRESENT_RELEASE=0`):

| Pass | Wall | Main-thread CPU | Present wait | Frame-job wait | Player before the jobs |
|---|---|---|---|---|---|
| decoupled lane pass | 8.28-8.38 ms | 2.79-2.83 | 3.24-3.31 | 1.98-2.08 | 0.25 update + 0.11 movement and animation |
| decoupled main-only pass | 5.43 | 3.02-3.05 | 2.26-2.30 | 0.06 | |
| lockstep pass | 6.34 | 3.06-3.08 | 1.59-1.66 | 1.52-1.54 | (0.21, at its own site) |

- **The player is not the cost.** The serial player part is 0.36 ms, and 0.25 of it (PlayerCharacter::Update) runs on the main
  thread in lockstep too. A lane pass uses *less* main-thread CPU than a main-only pass.
- **The cost is the frame-job wait.** A lane pass waits about 2 ms at the frame-job wait for lists 4-7, after its present.
- Why the lists start that late in guest: the copy group holds the engine's stage 5 (Main::Draw's shadow pass raises it) until the
  group ends, and the group ends at its seal, which came after Main::DrawFrame returned, so after the present. Lists 4-7 (the Havok
  step, ragdolls, the NPC world pass, Papyrus' post-render pump, face morphs) waited for it, and list 7 also waits for stage 9, which
  DrawFrame sets after the present. The main thread then waited for all of them. Lockstep pays the same 1.5 ms every pass, so its
  presents are even; decoupled pays it on lane passes only.
- The present cycle follows: after a lane pass's present, 2 ms of waiting delays the next pass's frame, then DXVK's presenter sends
  two frames close together (13 / 3 ms pairs at 60 steps a second, 9 / 3.7 / 6.7 ms at 51).

## 2. Changes

### 2.1 The jobs that wait for the draw run during the present (`CS_PRESENT_RELEASE`, default on)

In guest and d3d11, right before the swap chain's present (CS's Present hook, where the main thread blocks for the GPU or the
display):

- **Guest: the update's copy group is sealed** (`Snapshot::SealBeforePresent`), when the present belongs to the update's last render
  inside Main::Update's Main::DrawFrame. The engine's draw is done by then (world, first person, interface, scene graph upkeep all come
  before Renderer::End). The group's end releases the held stage 5. A member that joins after the seal joins the next group, as a
  render-side member already did. The regular seal after DrawFrame is skipped for that update.
- **Stage event 9 is set** on the main thread's set (`Simulation::Lane::BeforePresent`), in a pass whose frame jobs run, as
  DrawFrame does after the present. The engine sets it again after the present (a manual-reset event, so that is a no-op).

So lists 4-7 run during the present's wait instead of after it. Native is untouched (its copy group's end raises stages 5-9 already,
and its present is queued on the submission thread).

Evidence it is safe: the copy group's detector of engine reads outside a member on scene work stays 0 (`c-all`: "engine reads
outside a member on scene work 0"); no group took a member for the next group in the runs; the quick passes and the lane's
correctness configs pass (section 4).

### 2.2 The lane's step rule on a fixed grid (`CS_SIM_LANE_STEP`, default `grid`)

The old rule stepped when the time since the last step plus half the pass reached the period, then reset that time to 0. With passes
of 6.5 ms that is every third pass: 19.5 ms, 51 steps a second at a 60 Hz setting, so NPCs animated at 51 Hz. The grid rule keeps a
phase against a fixed grid of periods: it adds each pass's time, steps at the pass whose end is nearest the next grid point, and moves
the grid on by one period (clamped to half a period either way, so a hitch does not cause a burst of steps). The lane step's delta is
still the real time since the last step. Measured: 59.0-60.1 steps a second (was 51.4-51.9), lane step 16.66-16.97 ms (was 19.3-19.5).
At 2.5 passes a step the steps alternate 2 and 3 passes apart; with 2.1 that costs nothing, since a lane pass now takes what a
main-only pass takes.

### 2.3 The window line

`[Lane] window` adds, per lane and main-only pass: main-thread CPU, the present's wait, the frame-job wait, and the player's part
before a lane pass's frame jobs (update + movement and animation). `FrameTiming::TotalWaitMs` gives the running present wait.

### 2.4 Not done: frame-timing's option 1

Running the lane pass's player movement and animation in the frame jobs (the engine's places) was built and measured: it moved
0.11 ms off the main thread. The PlayerCharacter::Update part (0.25 ms) cannot move without giving list 1's jobs and the player two
different values of the one frame-delta global at once. With 2.1 the lane pass costs what a main-only pass does, so the change was
dropped: it added a second delta path (the movement job's slot rewritten, the animation job's call replicated) for no measurable gain.

### 2.5 Not needed: the overlapped tail in guest and a present pacer

With 2.1 the frame-job wait of a lane pass is 0.06-0.25 ms, so there is nothing left for an overlapped tail to hide in guest, and
no evidence for a pacer.

## 3. Numbers

Quiet CPUs (other leads holding builds; `cpu_load` clean in every run, others at most 4-8 CPUs from the lab's own processes), back to
back, one sample each. Base: the director's `dir2` stage (7154256b7). Branch: `gp-br` (8a33d6973). Guest runs with the stall probe
off (the base is fatal with it in guest, frame-timing section 6). Values: presents a second, median, p99, max (ms), intervals over
1.5x and 2x the median a minute.

| Mode, segment | base 7154256b7 | branch |
|---|---|---|
| guest decoupled, still | 151.3, 6.86, **10.98**, 12.1, **190**, 0 | 152.7, 6.58, **8.64**, 10.3, **14**, 0 |
| guest decoupled, turn | 149.3, 7.05, 11.74, 12.8, 346, 0 | 151.4, 6.63, 8.92, 10.4, 28, 0 |
| guest decoupled, settle | 144.5, 7.17, 11.68, 16.3, 279, 9 | 144.8, 6.92, 9.48, 11.1, 18, 0 |
| guest decoupled, walk | 144.7, 7.00, 14.93, 23.0, 639, 130 | 146.9, 6.69, 12.74, 19.2, 198, 75 |
| guest lockstep, still | 152.1, 6.52, 8.69, 9.8, 7, 0 | 152.6, 6.54, 8.54, 10.0, 14, 0 |
| guest lockstep, turn | 150.6, 6.61, 8.83, 13.0, 14, 0 | 151.1, 6.57, 8.62, 10.2, 7, 0 |
| guest lockstep, walk | 144.7, 6.73, 12.32, 21.3, 230, 62 | 146.1, 6.67, 12.78, 16.5, 211, 62 |
| d3d11, still | 43.8, 22.54, 27.70, 29.2, 0, 0 | 44.6, 22.16, 27.47, 29.0, 0, 0 |
| d3d11, walk | 48.8, 20.22, 29.69, 39.0, 26, 0 | 48.8, 20.25, 29.53, 43.8, 26, 6.5 |
| native Vulkan, still | 154.6, 6.44, 7.74, 8.4, 0, 0 | 156.4, 6.38, 7.56, 7.9, 0, 0 |
| native Vulkan, turn | 153.9, 6.45, 8.00, 8.8, 0, 0 | 155.3, 6.41, 7.60, 8.3, 0, 0 |
| native Vulkan, walk | 152.5, 6.48, 9.30, 39.4, 75, 45 | 152.8, 6.48, 9.39, 42.9, 84, 49 |

The lane window in the same guest runs (still): base 50.7 lane steps a second, lane pass 8.28 ms, main-only 5.48 ms; branch 60.0
steps, lane pass 6.31 ms (CPU 2.71, present wait 3.32, frame-job wait 0.07), main-only 6.34 ms. Lockstep branch: frame-job wait
0.01 ms a pass (1.5 before).

crowd-anim (passes a second over 10 s after each mark, n0 / n40 / n80):

| Run | base | branch |
|---|---|---|
| native Vulkan | 621 / 468 / 366; repeat 618 / 433 / 346 | 601 / 441 / 345; repeat 605 / 445 / 358; branch with the reset rule 599 / 443 / 348 |
| guest, `[Lane] window` (passes a second, lane pass, frame-job wait) | n80: 122/s, lane pass 10.2 ms, 52-63 steps/s | n80: 141/s, lane pass 7.9 ms, frame-job wait 1.4 ms, 60 steps/s |

Native crowd rates are within run noise (the repeat crossed over). In guest at 80 bandits the lists after the draw (the NPC world
pass) outlast the present's wait, so 1.4 ms of frame-job wait is left on lane passes (section 5).

## 4. Noted for later

- **Guest crowds.** At 80 animating NPCs the lists after the draw take longer than the present's wait: the lane pass's frame-job
  wait is 1.4 ms (0.1 at n0). An overlapped tail in guest would hide it; it needs the draw-against-tail race solved (the next pass's
  Main::Draw reads the NPC worlds the tail writes; rw-b5c's read window would have to span the whole draw). Expected gain: about 1 ms
  on a lane pass at 80 NPCs, so even presents in crowds. Not worth it at 0-40 NPCs.
- **frame-timing's option 1, for the record.** The movement job (SE 40429 / AE 41445) reads its delta from a slot array the queue
  fills (`add rbx, [rip+d]` at +0xC on both runtimes, delta at slot +8); Player animation's tail (SE 40358 / AE 41371) reads
  BSTimer.delta once and calls the player's UpdateAnimation (vfunc 0x3E8). Both could be given the pass's delta in the jobs; 0.11 ms.
- **Stall probe in guest on the base.** dir2 (7154256b7) is still fatal at plugin load with the probe in guest; the branch carries
  e2cc5b7f3, which fixes it (guest pacing with the probe on passed: `c-all`, `T-gu-br`).

## 5. Runs

All in `C:\Modding\CS-AB\runs`. Stages: `gp-i0`, `gp-b2`, `gp-b3` (intermediate, deleted), `gp-br` (8a33d6973, deleted at the end), base `dir2` (the director's, kept).

- Attribution: `a-new`, `a-old`, `a-lock` (gp-i0), `b-all`, `b-noearly`, `b-old`, `b-lock` (gp-b2: stage 9 alone changed nothing),
  `c-all` (gp-b3, the copy group sealed before the present, stall probe on).
- d3d11 with and without the release: `d-rel`, `d-norel` (gp-b3).
- Timing block: `G-gu-*`, `G-gulock-*`, `G-guca-*` (guest, probe off), `T-nv-*`, `T-d11-*`, `T-nvca-*`, `N2-nvca-*`, `N3-nvca-brreset`.
  `T-gu-*`, `T-gulock-*`, `T-guca-*` with the probe on: the base was fatal (above), the branch runs passed.
- Quick passes on `gp-br`, all passed: `guest+quick`, `d3d11+quick`, `native-vulkan+quick`, `native-d3d12+quick` (label `Q`).
- Lane correctness on `gp-br` (label `K`): guest and native Vulkan `lane-combat` (guest: 24 hits on the player, 56 on others, 1 by a projectile; the fight and ragdoll shots look right), `pose-watch` (guest: the player changes every pass, the watched NPC 60 times a second) and `first-person-switch` (shots looked at), all passed. CPUs were busy with other builds during these (correctness only).
- Non-unity check (director's rule: changed .cpp files alone, no full build): every changed file (Simulation/Lane.cpp,
  Snapshot/Publication.cpp, Snapshot/CopyGroup.cpp, Hooks.cpp, StallProbe.cpp, Utils/FrameTiming.cpp, Testing/SwitchRegistry.cpp)
  compiled as its own object in the /O2 build of 8a33d6973 (none is in a unity batch); clean.

## 6. Decisions

1. The present release (2.1) is on by default in guest and d3d11; `CS_PRESENT_RELEASE=0` restores the old order for comparison.
2. The lane steps on a fixed grid by default; `CS_SIM_LANE_STEP=reset` restores rw-b5's rule.
3. Option 1 (the player's movement and animation in the frame jobs) is not kept: measured 0.11 ms, against a second delta path.
4. No overlapped tail in guest and no present pacer: the measurements leave nothing for them.
5. The base for the timing block is the director's `dir2` stage (7154256b7, clean, ORG 566f4f5).

Proposed decision-log line:

> **guest-pacing: guest's frame jobs after the draw run during the present; the lane steps on a fixed grid**
> ([guest-pacing.md](guest-pacing.md)). Guest's uneven decoupled presents came from the copy group holding stage 5 until after the
> present, so a lane pass waited 2 ms for lists 4-7 (not from the lane pass's player update, 0.36 ms). Guest now seals the update's
> copy group and sets stage 9 right before the blocking present: still, intervals over 1.5x the median 190 -> 14 a minute, p99
> 10.98 -> 8.64 ms, 152.7 presents a second (lockstep 7, 8.69, 152.1). The lane steps at the pass nearest each point of a fixed grid,
> 60 steps a second at 60 Hz (was 51). Native and d3d11 unchanged.
