# rel-windowlease: the engine-read window's other lease users, and the close's wait

Lead `rel-windowlease`, branch `rel/windowlease` (org_integration d1c48b7c6), worktree `org-port-worktrees/rel-windowlease`. /O2 builds
(`build/Opt`: the Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170, RTX 5080. Stages
`rel-windowlease-base` (d1c48b7c6), `rel-windowlease-diag` (the counters alone) and `rel-windowlease` (the fixes), deleted after
the runs. No submodule changed.

Commits: 2666b23f8 `feat(diag): engine-read leases by user, sampling hops`; de5f8c17f `fix(dclf): no live walk on a refused lease`;
31d3cdc54 `perf(dclf): the game thread runs an unstarted sampling`; 7c54a57f3 `perf(dclf): run an unstarted sampling only at the
close`; then these notes. Nothing pushed.

The brief (decision 292's follow-ups): measure every engine-read lease user's refusals at 4 and 16 CPUs and fix any that starve or
draw stale state; win back decision 292's update loss; prove it with the census. Mid-task the director added two findings of the RE
lead (`docs/development/engine-threading/cs-engine-reads.md`): D1, Classification's lease misuse, and D2, the window opening while the
engine's animation list still runs. D2 was then downgraded (the animation job writes bone local transforms only) and the update-rate
work declared interim: the RE plan (`plans/read-window-elimination.md`) replaces leases with one copy group at a render-safe barrier.

## 1. The instrument

The window's report line (`[DCLF] engine-read window:`, with `dclf.stats`) now has, per report:

- **Leases by user** (`EngineReadWindow::LeaseUser`, passed to `Lease`): granted, refused while closed or while a writer suspended
  the window, the intervals (close to close) with a refusal, the intervals with a refusal and no lease granted ("starved"), and the
  longest run of starved intervals. A run that keeps growing is work that never gets done.
- **The sampling job at each close**: done before it, running (and the close's wait), not started (and the wait); the job's hops
  (kick to start, start to its chain turn, the turn to sampled, kick to the close's start).
- The jobs the closing thread ran itself, and their leases.

`ana.py` (scratchpad, `rwl/`) reads a run: `cpu_load`, updates/s per census segment (stall probe marks), the close waits, the users,
the hops and the pose watch's drawn-side totals.

## 2. Lease users and their refusals

Census runs (`native-vulkan+sched-census+sched-invariant`, updates uncapped, pose watch and `dclf.stats` on), whole runs of about
16,000 (4 CPUs) and 22,000 (16 CPUs) closes. "Starved": an interval with a refusal and no lease granted; "longest": the longest run
of them.

| User | What a refusal leaves | 4 CPUs (`rwl-diag-u4`): granted / refused, intervals refused, longest starved | 16 CPUs (`rwl-diag-u16`) | Verdict |
|---|---|---|---|---|
| Sampling: items, roots, keys, shading | owed to the next window | 1.03M / 0, 686k / 0, 19.5k / 0, 5.8k / 0 | 1.41M / 0, 948k / 0, 25.7k / 0, 7.8k / 0 | none since decision 292's wait |
| Fade bounds, fade seeds (pools in the sampling job) | last frame's row / owed | 135k / 0, 10.4k / 0 | 213k / 0, 10.4k / 0 | none |
| Primary cull's cut plans | the entry counts as Rejected, so the engine's lists cull and draw it; requeued | 14.4k / 480, 3 intervals, longest 1 | 15.2k / 0 | converges; costs the list filter for an update |
| Frame-start captures (pins, category capture post, fade node answers) | the job resumes at its next item in the next window | 1.4k / 9, 9 intervals, longest 1 | 1.5k / 0 | converges; one update's delay in an asynchronous pipeline |
| Cull counters (diagnostic) | that report's CPU sample is dropped | 297k / 82, 82 intervals, longest 1 | 241k / 82 | diagnostic only |
| Light filter | the light culls walk every category node natively until a filter lands | no leases in these scenes | none | not exercised |
| Classification (live sun and light entries) | see D1 | no leases: the live paths are unreachable | none | D1 fixed |

The fix runs agree (cut plans 0-43 refused, frame start 13-21, the longest starved run 2 once). No user starves and none draws stale
state: each refusal either falls back to a correct slower path (cut plans, light filter) or delays an asynchronous step by one
update (frame start), and the drawn sampling users are no longer refused. All refusals came from the close, none from a writer's
suspension, and only at 4 CPUs. The counters cannot tie a refusal to the animation job's equipment attaches (FUN_1402f75f0) that the
director flagged beside DCLF's structure walks; that is not measured.

Pose watch (drawn side, whole runs): the player's palette was sampled in every update but one or two in every run (17,586 of 17,587
to 24,339 of 24,340), NPCs 86-89% (the walk, with no NPC in range or moving, as in rel-playeranim), no player item refused.

## 3. Where the close's wait comes from

The sampling job's hops (means per close):

| Run | kick to start | start to chain turn | turn to sampled (the job's work) | kick to close | at the close: done / running / not started | close's wait |
|---|---|---|---|---|---|---|
| `rwl-diag-u4` (4 CPUs) | 241 us (17% over 500, max 115 ms) | 68 us | 949 us | 533 us | 1% / 80% (652 us) / 19% (1,322 us) | 768 us |
| `rwl-diag-u16` (16 CPUs) | 22 us | 47 us | 423 us | 353 us | 4% / 96% (182 us) / 0 | 174 us |

So the wait is not mainly a late start, as decision 292 supposed from the capture-to-start lag (that lag includes the game half's own
work before the kick). The job usually starts within a quarter of a millisecond, and the close comes only about 0.5 ms after the
kick. The job itself, about 0.95 ms of sampling at 4 CPUs (0.42 ms at 16), is longer than the rest of the game frame after the kick,
and at 4 CPUs every thread waits for a CPU (74-80% of census samples are over the CPUs). In 19% of closes at 4 CPUs the job had not
started: the two frame-critical runner slots (max(2, workers / 4), 2 at every CPU count here) were busy with the render side's
frame-critical jobs.

## 4. Fixes

### D1: no live walk on a refused lease (de5f8c17f)

`Coordinator::ResolveSunEntry` and `LightEntryOf` (`Core/Scene/Coordinator/Classification.cpp`) took a lease and walked the live
parent chain whether or not it was granted. A refused lease now keeps the mirror's answer, which reads no engine memory. Today the
live paths are unreachable (`AddGeometry` is called only with `a_live = false`, the other callers use the default), which is why the
counters show no classification lease; the fix removes the hazard for when a live walk returns.

### The closer runs an unstarted sampling job (31d3cdc54, 7c54a57f3)

`EngineReadWindow::Close` first runs the window's sampling job itself when no frame-critical runner has started it
(`FrameValues::RunSampleIfUnstarted`): the kick moves the job into a shared record, and the first of the runner and the closer to
claim it runs it; the other does nothing. The closing thread runs it under `EngineReadWindow::WindowJob`, so its leases count as the
game half's (`window job leases` in the report), and the main-thread lease count stays a check on render-side code. The game thread
is inside the window, before any engine writer it starts, and runs nothing else meanwhile; a worker runs the same job beside it
otherwise.

A first version also ran it after a routed frame's UI job wait (31d3cdc54). It took 22% of the jobs from runners that were about to
start them (1,350 us a run on the game thread against 938 on a worker), moved that time into the game frame (1.42 to 1.75 ms) and
left updates unchanged; 7c54a57f3 keeps only the close. Two larger options were set aside: the closer helping a running job's
parallel loops, and gating the job on the engine's list 3 (D2) through EngineJobs' round ends (written, never built). The director
downgraded D2 (the animation job writes bone local transforms; world transforms are written in lists 4 and 6, after the close or
under the window writers) and asked to keep this work small, since the read-window elimination plan (A2-A4) removes the close's wait.

## 5. Update rates, before and after

Updates a second, census segments still / turn / walk, uncapped, /O2, all with the pose watch and `dclf.stats` (quiet: 0 s saturated
in every run; other processes at most 4.8-8.8 CPUs).

| Set | Base d1c48b7c6 | Diag (counters only) | UI wait + close (31d3cdc54) | Close only (7c54a57f3, final) |
|---|---|---|---|---|
| 4 CPUs | 154 / 154 / 215 (`base2`), 157 / 149 / 212 (`base3`) | 160 / 149 / 211 | 154 / 147 / 217, 161 / 153 / 217 | 168 / 158 / 220, 159 / 151 / 202 |
| 16 CPUs | 261 / 251 / 324 | 263 / 249 / 326 | 277 / 252 / 323 | 257 / 239 / 330 |

The close's sampling wait per close: 4 CPUs base 732-788 us, final 728-814 us (an unstarted job run by the closer takes 1,279 us,
as a wait for one did, 1,322); 16 CPUs base 159 us, final 149 us. The worst close in a report: 4 CPUs base up to 22-55 ms, final up to
14 ms (one run each; not significant).

Reading: no change outside the run-to-run spread (about 5-10% at 4 CPUs). Decision 292's 10-15% is not won back here, and cannot be
by scheduling: the cost is the sampling job's own work on a saturated 4-CPU machine, which the old race skipped by refusing it. It
goes away when the close stops waiting (the RE plan's copy group off the main thread) or the job gets cheaper.

## 6. Runs

| Config | Stage | Labels | Result |
|---|---|---|---|
| census u4/u16 (pose watch, no stats) | base | `rwl-base` | no window lines (`dclf.stats` off); 4 CPUs 128 / 130 / 181 with other processes at 8.7 CPUs: void |
| census u4/u16 | base | `rwl-base2`, `rwl-base3` (u4) | numbers above |
| census u4/u16 | diag | `rwl-diag` | numbers above |
| census u4/u16 | UI wait + close | `rwl-fix-u4`, `rwl-fixb` | numbers above |
| census u4/u16 | final | `rwl-close`, `rwl-closeb-u4` | numbers above |
| native-vulkan+quick, guest+quick, d3d11+quick, native-d3d12-quick | final | `rwl-v-*` | passed, reference shots matched |
| native-vulkan+stall-walk | final | `rwl-v-native-vulkan-stall-walk` | passed; 87,782 rounds, 30.5M jobs, every round matched |

Job counting (phase 3) matched in every census run: 375-385k rounds and 132-135M jobs at 4 CPUs (16.3-16.8k frame-job checks), 525k
rounds and 184M jobs at 16 CPUs (22.9k checks). The census runs fail only on the invariant's known limits (I-1, and I-2 for ORG's
submission thread at 4 CPUs, 4.5-5.9% in every build, base included).

## 7. Decisions made by the agent (to confirm)

- **No lease user needed a fix for starvation.** Cut plans, frame-start captures and the light filter keep "refused means the next
  window": every refusal resolved within one or two intervals, and their fallbacks draw correctly.
- **D1 falls back to the mirror** on a refused lease rather than leaving the entry unresolved: the mirror's answer is what the
  non-live path uses, and it reads no engine memory.
- **The closer runs an unstarted sampling job; it does not help a running one, and nothing runs it at the UI job wait.** The UI
  wait run was measured and dropped; helping a running job's loops is a larger mechanism the RE plan would replace.
- **A lease of the sampling job run by the game thread is not a render-side defect** (`WindowJob`). The rule exists to catch
  render-half code (guest's main thread renders inside the window); the sampling job is the game half's, and a worker runs it beside
  the main thread otherwise. The main-thread count still catches everything else and stayed 0 in every run.
- **No list-3 gate** (D2), per the director's downgrade.
- **The report line keeps the per-user counts and hops** as a diagnostic (with `dclf.stats`), for the RE plan's stages.

## 8. Open items

- Decision 292's update loss at 4 CPUs uncapped stays (the sampling job's work, about 0.95 ms an update there). The RE plan's copy
  group off the main thread removes the close's wait.
- Two frame-critical runner slots at every CPU count: 19% of sampling jobs at 4 CPUs had not started at the close, queued behind
  the render side's frame-critical jobs. The close now runs them, so the close no longer waits on that queue.
- Cut plans and frame-start captures are refused only by the close, in about 1 in 30 intervals at 4 CPUs; equipment attaches beside
  their structure walks are not measured.
- The light filter took no leases in these scenes; its refusal path (a whole build discarded at the first refusal) is unexercised.
- The capped case (cap 60, where the close waited 1.2-1.3 ms in rel-playeranim's runs) was not rerun; there the wait adds latency,
  not lost updates.
- The changed files were built only as a unity build; check them with `-DSC_UNITY_BUILD=OFF` before a push.

## 9. Proposed decision-log line

294. **The engine-read window's other lease users converge; the closer runs an unstarted sampling job; D1 fixed**
     ([rel-windowlease.md](rel-windowlease.md)). Counted per user: since decision 292 the sampling job's users (items, roots, keys,
     shading, fade bounds and seeds) are never refused; the primary cull's cut plans (up to 480 of 14k a run at 4 CPUs, none at 16)
     and the frame-start captures (9-21 of 1.4k) are refused only by the close and done in the next interval (the longest run without
     a grant 1-2 intervals), and their fallbacks draw correctly (a refused plan's entry stays in the engine's lists); the light filter
     and Classification took none. The close's wait is the sampling job's own work (0.95 ms at 4 CPUs, 0.42 at 16), not a late start
     (kick to start 0.24 ms, 0.02 at 16); in 19% of updates at 4 CPUs it had not started, behind the render side's frame-critical
     jobs, and the closing thread now runs it (`FrameValues::RunSampleIfUnstarted`, its leases game-side under `WindowJob`). Updates
     do not change outside the run-to-run spread (4 CPUs base 154-157 / 149-154 / 212-215, final 159-168 / 151-158 / 202-220);
     decision 292's loss stays until the read-window elimination plan takes the close off the main thread. D1: Classification's live
     sun and light entries no longer walk engine memory on a refused lease (the mirror's answer). The window's report line counts
     leases per user and the sampling job's hops (`dclf.stats`).
