# lane-hang: the lane-combat hang and the overlapped lane's Havok step

Lead `lane-hang`, branch `fix/lane-hang` (org_integration ca292a258, which has rw-b5c's overlapped lane), worktree
`org-port-worktrees/lane-hang`. /O2 builds (`build/Opt`: the Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF
-DTRACY_SUPPORT=OFF`), AE 1.6.1170, RTX 5080, 16 CPUs, native Vulkan unless marked. Follows [rw-b5c.md](rw-b5c.md) (open items 1
and 3). Marks: **[V]** verified (a dump, a run or the code, cited), **[I]** inferred.

## Summary

- **The hang was a lost wake in `Scheduling::EngineJobs::Wait`, not the overlap.** [V] A waiter that does not help (the main
  thread) checked that the list was unfinished, then read the list's progress count, then slept until the count changed. A worker
  that ended the list between the check and the read bumped the count before the read, so the waiter slept on the new value and
  nothing bumped it again. Fixed by reading the count before the check (`926b06061`).
- **It can happen without the overlap.** [V] The window is in every non-helping wait on every Skyrim job list. Widening it with a
  1 ms sleep hung the game in the loading screen, in `TES::CellAnimations`'s wait, 3 times in 3 runs, with the lane's tail not
  involved. CPU saturation makes a preemption inside the window likely; the overlap only adds waits and load.
- **Stress after the fix: 0 hangs in 6 lane-combat runs** with a 16-process CPU burner (13.4-13.8 of 16 CPUs busy in the world),
  against rw-b5c's 1 in 7 under a parallel build, and 0 in 1 with the widened window (against 3 in 3 before the fix).
- **A second overlap defect, reported by lead move-stalls, is fixed too** (`059c3a795`): with a capped rate every pass steps the
  lane, so every main tick had a tail beside it and the `MainTick::AddIdle` callbacks (the game-thread command queue, the retire
  queue's engine lane, VRAM Budget, the CS Editor's game side, Bink's play request, DCLF family setup, PoseBack's sync) almost never
  ran. Test commands stalled for minutes. The tick now joins a tail that is done, or any tail after the idle callbacks were skipped
  for 100 ms.
- **The overlap stays on by default.** Both defects have fixes with evidence.
- **The Havok step is not slower with the overlap** (rw-b5c open item 3). In six back-to-back crowd-anim runs, "Cell animations" at
  80 bandits was 1.18-1.33 ms a step with the overlap, 1.17-1.33 at ca292a258 and 1.24-1.33 with it off. rw-b5c's 1.8 ms came from
  one run (`tA-br2`) whose n80 segment the stall probe's 32,768-update buffer cut to 4.9 s; its other 16-CPU run (`tA-br`) had 1.33.
- **crowd-anim at 16 CPUs is no slower than ca292a258**: 364 and 397 against 348 and 386 main iterations a second at 80 bandits.

## 1. The hang

### 1.1 The dump of `c3-dC` (rw-b5c)

The run's minidump holds stacks and memory near them, not globals. The main thread (175364):
`Lane::Tail::MainUpdate` -> Main::Update -> `LaneCall<3>` -> AE 1407e30e0 -> AE 1407e3290 (the projectile update) ->
`EngineJobs::Wait` -> `std::atomic::wait` -> `WaitOnAddress`. The address it waits on is `CommunityShaders+0x3bd3a08`, which is
`Slot::progress` (`rsi` holds the slot, +0x68). The list (`JobListLocal` at 0x2349d1ebc80, read from the stack) [V]:

| Field | Value | Meaning |
|---|---|---|
| jobArray size | 2 | one job and the end marker |
| currentJob | 1 | the one job was claimed |
| numThreadsSignedUp | 0 | nobody is inside the list |
| flags | 0x9 | end marker; not done (no Wait or Clear ran) |
| usedThreads | 6 | the dispatch asked for 6 workers |
| version | 0x3fe | |

Every CS host worker, task worker and blocking worker was idle in its condition variable, and no thread ran Skyrim job code. So
the one job ran and ended, nobody was inside the list, and the main thread slept on progress. That is a missed wake, not a lost
dispatch: the dispatch did its work. The signal count itself was not in the dump.

### 1.2 The cause in the code

`Wait` (src/Scheduling/EngineJobs.cpp) before the fix:

```cpp
while (LastSignalCount(*a_list) > 0) {
    const auto seen = slot->progress.load();
    ...
    slot->progress.wait(seen);
}
```

`RunJobs` bumps `progress` after `RunJobsInternal` returns when the last signal group reached zero, and notifies when a waiter is
registered. If the waiter is preempted between the `LastSignalCount` check and the `progress` load, the worker's decrement and bump
both land in between: `seen` already holds the bumped value, and the wait sleeps on it for good. With the load first, a bump after
the load changes the value (the wait returns or the notify wakes it), and a bump before the load comes after the decrement, so the
check sees zero. All the atomics are sequentially consistent, and the waiter registers in `waiters` before its first load, so the
worker's notify cannot miss it either.

The other waits in the file (`Retire`'s `joined` wait, `Leave`'s notify) re-read their value after each wake and pair the store
with the check correctly; they were checked and left as they are.

### 1.3 Proof by widening the window

An experiment build (not committed) slept 1 ms between the two reads for non-helping waiters, with a switch for the old order.

| Order | Window | Runs | Result |
|---|---|---|---|
| old (check, then read) | 1 ms | `x-old-delay`, `x-old-delay2`, `x-old-delay3` | 3 of 3 never loaded (stuck in the loading screen) |
| new (read, then check) | 1 ms | `x-new-delay` | passed (lane-combat, capped) |

A procdump of `x-old-delay3` while it was stuck (deleted after reading, 190 MB): the main thread in `EngineJobs::Wait` ->
`WaitOnAddress` on `progress`, waiting for the value 3, and `progress` was 3 with 1 waiter, on `TES::CellAnimations` during the
load. The lane tail was not involved: it was a load, before any overlapped step.

### 1.4 Questions from the brief

- **The overlap, EngineJobs or the scheduler?** EngineJobs' wait. The scheduler and the dispatch were fine (1.1).
- **The overlap's parts** (lists 5-7 beside main passes, the moved jobs, the stage-reset skip, AddIdle): none is on the hang's
  path. The overlap adds main-thread waits on lists and more threads competing for CPUs, which makes the window more likely to be hit.
- **Without the overlap?** Yes: any list the main thread waits for (1.3 hung on the loading screen's list).

## 2. The idle callbacks at a capped rate

Reported by lead move-stalls (run `1130-144211-ms-base-native-vulkan-stall-run-ms-base-nv-run-b`: a route step timed out after
180 s at the native cap of 60, "60.0 lane steps/s, 0.0 main-only/s").

- `MainTick::WaitForFrameJobs` skipped every `AddIdle` callback while `Lane::Tail::Busy()`. At 60 passes a second with a 60 Hz
  lane, every pass is a lane pass and releases its tail just before its tick, so every tick was busy.
- Fix (`059c3a795`): a third lane hook, `IdleJoin(bool a_wait)`, passed to `MainTick::SetWaitHook`. At the first idle callback of a
  busy tick, MainTick asks the lane to join the tail if it is done; once the idle callbacks were skipped for
  `MainTick::kIdleStarvedMs` (100 ms) it asks it to join in any case, waiting. The lane counts these as "for idle callbacks" in its
  `[Lane] tail:` line.
- The join happens after the callbacks before the first idle one, the lane's sync point among them, so the lane pass's own
  sync point logic is unchanged: `AtFrameJobsJoined` sees the tail outstanding and leaves the sync point to the join.
- Capped stall-walk (`f1-sw`) passed: 593 of 3,874 joins were for idle callbacks, 3,847 joins waited (at the cap the tail is rarely
  done before the next pass), join wait 0.39 ms on average.
- Uncapped (crowd-anim), 2,220-2,568 of 4,040 joins became tick joins of a done tail (they were pass-start joins before), with the
  same number of waited joins as the base (17-21 against 13-16) and the same join work (0.32-0.33 ms against 0.36).

## 3. The Havok step with the overlap (rw-b5c open item 3)

`cellanim.py` (scratchpad `lane-hang/`): "job 3: Cell animations" and "Ragdoll post physics" per lane step from `stall-updates.csv`,
mean / p50 / p90 in ms. Quiet CPUs (other processes at 4.2-7.8 CPUs at most, vis2 holding builds), back to back in this order.

| Run | Build | n0 | n80 | Ragdoll post physics, n80 |
|---|---|---|---|---|
| `tA-br1` | branch, overlap on | 1.10 | 1.32 | 0.96 |
| `lh-tA-base1` | ca292a258 (stage ms-base), overlap on | 1.09 | 1.33 | 0.97 |
| `tA-off1` | branch, `CS_SIM_LANE_OVERLAP=0` | 1.12 | 1.33 | 0.98 |
| `tA-br2` | branch, overlap on | 1.08 | 1.18 | 0.87 |
| `lh-tA-base2` | ca292a258, overlap on | 1.09 | 1.17 | 0.84 |
| `tA-off2` | branch, overlap off | 1.06 | 1.24 | 0.86 |

- No difference between the overlap on and off beyond run-to-run spread (about 0.15 ms between pairs of the same build).
- rw-b5c's runs: `tA-br` (16 CPUs) 1.33 against its base's 1.22; `tA-br2` 1.82 against 1.18. The stall probe keeps the first
  32,768 updates, and a faster main loop reaches that sooner, so `tA-br2`'s n80 segment was only 4.9 s (232 lane steps) against
  11-12 s in the others. The 1.8 ms is that one short window. Earlier-versus-later halves of my n80 segments agree within 0.16 ms, so
  it is not the bandits settling either. **[I]** It was a transient of that run (other load, or the placement), not the overlap.
- So nothing to fix. The candidates the brief listed (CPU contention with the tail, the keyframed-body drive, cache effects, the
  world lock) are not needed to explain a difference that does not reproduce.

## 4. Numbers: crowd-anim at 16 CPUs, decoupled

`b5c_summ.py` (scratchpad), main iterations a second, main-only pass p50 and lane pass mean.

| Run | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| branch `tA-br1` | 547/s (1.35, 3.68) | 404/s (1.94, 4.77) | 364/s (2.25, 4.98) | -34% |
| ca292a258 `lh-tA-base1` | 547/s (1.37, 3.64) | 407/s (1.87, 4.65) | 348/s (2.37, 5.03) | -36% |
| branch, overlap off `tA-off1` | 536/s (1.30, 5.02) | 358/s (1.71, 6.73) | 328/s (1.85, 6.97) | -39% |
| branch `tA-br2` | 555/s (1.36, 3.60) | 436/s (1.79, 4.47) | 397/s (2.03, 4.59) | -28% |
| ca292a258 `lh-tA-base2` | 526/s (1.41, 3.76) | 395/s (1.92, 4.79) | 386/s (2.10, 4.67) | -27% |
| branch, overlap off `tA-off2` | 527/s (1.34, 4.96) | 386/s (1.66, 6.28) | 333/s (1.85, 6.81) | -37% |

The branch matches ca292a258 (380 against 367 a second at n80, on average), and the overlap still gains about 15% at 80 bandits
over the multiplexed lane (380 against 331).

## 5. Runs

/O2, `CS_TEST_BACKGROUND=1`, stage `lane-hang` (restaged per build; deleted at the end), base stage `ms-base` (lead move-stalls'
/O2 build of ca292a258 with no source changes, used with its permission).

| Config | Label | Result |
|---|---|---|
| lane-combat, widened window, old order | `x-old-delay`, `x-old-delay2`, `x-old-delay3` | 3 of 3 never loaded; dump of the third (1.3) |
| lane-combat, widened window, new order | `x-new-delay` | passed |
| lane-combat, uncapped, 16-process CPU burner | `s-burn1` to `s-burn6` | 6 of 6 passed, 13.4-13.8 of 16 CPUs busy by others |
| lane-combat, capped | `f3-capped1`, `f3-capped2` | passed; 288-289 of about 1,900 joins for idle callbacks |
| stall-walk, capped | `f1-sw` | passed; 593 idle joins |
| quick: d3d11, native Vulkan, native D3D12, guest | `f2` | passed, all four |
| pose-watch | `f2` | passed |
| crowd-anim timing | `tA-br1/2`, `lh-tA-base1/2`, `tA-off1/2` | sections 3 and 4 |
| `-DSC_UNITY_BUILD=OFF` | `build/NoUnity` | EngineJobs.cpp, Lane.cpp and MainTick.cpp compiled alone, /W4 /WX, no warning (objects only) |

## 6. Decisions made by the agent (to confirm)

1. **The overlap stays on by default**: the hang's cause is found and fixed, so the fallback (overlap off by default) was not
   needed.
2. **The wait reads progress before its done check**, the standard order for a futex-style wait; no timeout or polling fallback
   was added, since a timeout would hide the next defect of this kind.
3. **Idle callbacks starve for at most 100 ms**: the tick joins a done tail at once and any tail after 100 ms. At a capped rate
   that costs a waited join about six times a second; a game-thread command waits up to 100 ms instead of minutes.
4. **The idle join counts as its own reason** in the lane's report, so the cost is visible.
5. **The fix and the idle join are separate commits**; the idle join changes MainTick's hook signature and the lane's use of it in
   one commit, so every commit builds.
6. **No Havok-step change**: the 1.5x difference did not reproduce (section 3).

## 7. Open items and risks

1. The stall probe's 32,768-update buffer truncates the last crowd-anim segment for faster builds; comparisons at n80 should use
   the same window length (or a bigger buffer).
2. Lead frame-timing reported two items outside this branch: at ca292a258, guest with `CS_STALL_PROBE=1` is fatal at plugin load
   (the stall probe detours `SetJobTaskEvent` first, so the copy group's byte check fails); and in guest and d3d11 the decoupled
   lane is slower and uneven (106 fps with 4/13 ms presents against 122 in lockstep), frame-timing later dropped its lockstep change: guest stays decoupled (the user's decision), and the uneven presents are its open item.
3. At a capped rate the tail is joined at the tick about six times a second, so a capped native game gets less overlap than an
   uncapped one. The idle callbacks could instead run at a pass-start join when the tail is done there; not done, since at a cap the
   tail is rarely done at the next pass start either.

## Proposed decision-log line

306 (or next). **lane-hang: the lane-combat hang and AddIdle starvation** ([lane-hang.md](lane-hang.md)). The hang in rw-b5c's
lane-combat run was a lost wake in `EngineJobs::Wait`, not the overlap: a non-helping waiter read the list's progress count after
its done check, so a worker ending the list in between went unseen; the wait now reads the count first (widened window: 3 of 3 hung
before, 0 after; under a CPU burner 0 hangs in 6 lane-combat runs). With a capped rate every main tick had a tail beside it and the
AddIdle callbacks starved; the tick now joins a done tail, or any tail after 100 ms of skipped idle callbacks. The overlap stays on
by default. The Havok step is not slower with the overlap (1.17-1.33 ms at 80 bandits on, off and at ca292a258; rw-b5c's 1.8 was a
4.9 s window cut by the stall probe's buffer).
