# cleanup-core: a cleanup pass over the scheduling and read-window work (2026-11-30)

Lead `cleanup-core`, branch `cleanup/core` (org_integration d26d59d75), worktree `org-port-worktrees/cleanup-core`. OMS branch
`cleanup/core` in `extern/ORGModuleServices` (from 67b8274). /O2 builds (`build/Opt`: the Dev-Fast preset with
`-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170, RTX 5080.

Scope: the CPU scheduling round (cpu-scheduling.md, sched-p01 to sched-p6), the read window and Stage B work (read-window-elimination.md,
rw-stagea, rw-a5, rw-b2, rw-b3, rw-b4, rel-windowlease, rel-playeranim) and alias-fatal's ORG fix. Not touched: `src/Simulation`
(Lane, PoseBack; rw-b5b is changing them). Every change is behaviour-preserving except the removal of writer publish's collect
mode, which was off by default and is gone with its switch.

## Commits

CS `cleanup/core`, in order (nothing pushed):

| Commit | What |
|---|---|
| `refactor(dclf): drop the read window's sampling hops` | FrameValues' `SampledKicked`, `SampleStarted`, `NewestSampleTimes`, the per-job hop ring and its clock reads, the sampled sequence's notify: the window's close and report used them, nothing does now |
| `docs(dclf): comments name the copy group, not the window` | about 20 comments that still said "engine-read window" or "under a lease" |
| `docs(snapshot): main tick comments match the copy group` | Publication's and Retire's comments |
| `refactor(snapshot): drop the copy group's unused render count` | `Group::renders` was written, never read |
| `docs(diag): the palette note sits on OnPaletteSampled` | a detached doc comment in PoseWatch.h |
| `refactor(sched): scheduler comments describe runners and hosts` | Executor.h, Lanes.h and EngineThreads.h described phase 2's arenas and an unraised main thread; `PreparationWorkers()` (all oneTBB workers) renamed `SharedWorkers()`; the stats switch and hot count read once |
| `refactor(dclf): one frustum widening helper for late look` | `ShadowCameras::WidenFrustum`, used by the portal walk; the actor rate line drops a checklist reference |
| `refactor(snapshot): pre-cull uses the shared helpers` | the pre-cull uses `WidenFrustum` and `FrameCounter()`, a named degree constant |
| `perf(grass-collision): reuse the shapes vector across actors` | one vector per capture instead of one per actor |
| `refactor(dclf): writer publish keeps observe, drops collect` | see below |
| `chore: bump OMS for the scheduler cleanup` | OMS 94b727a |
| `docs: plans and threading maps state what was built` | status lines and as-built notes |
| this note | |

OMS `cleanup/core`: 94b727a `refactor(async): scheduler drops unused hooks, counts on demand` (needs pushing with the CS branch).

## Changes by area

### CPU scheduling

- **OMS TbbScheduler.** `Desc::onThreadStart` and `ThreadRole` had no user (sched-p3b chose a lazy `thread_local` for the host
  threads' engine state), so they and their four call sites go; the blocking lane's runner becomes `RunBlocking`. `DomainCount()`,
  `ParallelClass()` and the identity `RowOf` go (no caller in CS, ORG or OMS). The counts only the occupancy sampler reads
  (`Row::ready` per class, `hostsIdleNow`, `hostsInHostJobs`, `hostsInPreparationNow`) are now kept only with
  `Desc::sampleOccupancy` (`CS_SCHED_STATS=1`): up to six shared atomic operations per job less with it off, the same numbers with
  it on. `Accept` moves its scope pointer into the job (one refcount pair less per dispatch). The class comments describe the
  runners and strands, not the per-class arenas phase 6 replaced.
- **CS.** Executor.h, Lanes.h and Lanes.cpp say what the scheduler is now (runners, strands, host threads in the budget).
  `PreparationWorkers()` returned every oneTBB worker, not Preparation's width, so it is `SharedWorkers()`; DCLF's three callers
  are unchanged in behaviour. EngineThreads.h no longer says the main thread waits for phase 3. EngineJobs.h's `InJob` says who
  runs entries (host threads, or a Begin thread inline; never oneTBB workers).

### Read window, Stage A

- The engine-read window's last remnants: FrameValues' hop ring and three accessors only the window's close and report read
  (dead since decision 295), and about 20 comments in DCLF's API and core, Snapshot's Publication and Retire, that still placed
  engine reads "in the engine-read window" or "under a lease".
- `CopyGroup`'s unused `Group::renders`; four blank lines.

### Stage B

- **WriterPublish's collect mode is removed** (`CS_WRITER_COLLECT`, its registry and schema entries, `Collected`, the sampling
  job's collected branch with `SampleRowOther`, the stale counters). Why: it was off by default because its publishes cost more on
  list 6's job threads than they took off the copy group (rw-b3.md, crowd-anim 11-14% fewer updates with it on); B4 and B5 do not
  use it; and the plan that would make it pay (palettes computed by CS from the published bones) is a different publish and collect
  path, not this one. Off, it cost one call and branch per sampled item. Observe mode (`CS_WRITER_OBSERVE=1`) stays as the
  diagnostic: it is the instrument that shows which writers' records could stand in for the copy group's reads, which the
  overlapped lane will need. With collect gone, "publishing" and "observing" are the same, so the per-writer wanted checks and
  the mode struct fold into one switch read, and the actor-update census and bone capture run whenever observe does (they did
  before too, in observe mode).
- **Late look's frustum widening** was the same lambda in the portal walk and the actor pre-cull; it is
  `ShadowCameras::WidenFrustum` now. The pre-cull reads the frame counter through SideEffects' own `FrameCounter()`.
- **Grass Collision**: one shapes vector per capture, cleared per actor.

### Docs

- cpu-scheduling.md's status line said nothing was built; it now says phases 0-6 are, and the arena and sharing sections carry
  as-built notes (runners; Skyrim's lists on K host threads, not the oneTBB workers), which sched-p3b proposed.
- read-window-elimination.md gets a status line naming the decisions that built each stage and where the build departed.
- The five engine-threading maps and their README note that their CS side predates the copy group (they describe the window,
  leases and `WindowWriters` at d1c48b7c6). The maps are research records; their engine side is unchanged, so they were not
  rewritten.

## Kept, and why

- **The stall probe, its look hops, the copy group parts recorder and the pose watch.** Every enum value is used, each is off by
  default and costs one atomic load per call off, and the read-window work's proofs (barrier per round, palettes sampled every
  update) are run with them.
- **WriterPublish's observe mode** (above).
- **EngineJobs' per-round counting and the barrier checks.** Always on and fatal on a mismatch; they are what proves no job is
  lost, and they cost an atomic per entry.
- **The copy group's stats line** (every 600 updates, always on) and the side effects line's hidden-rate audit (a second SIMD cull
  of a few dozen spheres a capture). Cheap, and they are the always-on evidence that the group never waits and no visible actor
  animates at the hidden rate.
- **The two copies of `kMiddleHighSkinProperty`/`kPropertyStamp`** (SideEffects.cpp, DCLF's ActorRate.cpp): a shared header would
  tie Snapshot to a DCLF feature file across the component split; two constants are cheaper than the coupling.
- **`SchedulingLayout()`** and `JobLane::Underlying()`: used only by OMS's tests, harmless.
- **Names that still say "window"** in DCLF code (`SceneTracker::WindowEdits`, its counters): they count edits while the copy group
  is active; renaming touches DCLF's report lines for no behaviour, left for a DCLF pass.
- **alias-fatal's ORG fix**: reviewed against its notes (structural re-plan on a moved placement, standalone memory for
  multi-epoch transients, the history in the fatal). Nothing small and clearly right to change; its open items stand (below).

## Noted for later

- **MainTick order** (rw-stagea open item). Callbacks added with `Add` before Snapshot's install, and every `AddFirst` callback
  (the simulation lane's sync point, the post-render jobs), run before the copy group's join. In a frame-job update the group has
  ended by then; in an update without frame jobs (menus, and the lane's main-only passes) they can run while the group still reads.
  A fix is a dedicated first slot for the join in MainTick, but its order against the lane's sync point is rw-b5b's to decide.
- **Late look's guard while auto-disabled.** `LateLook::GuardAngle()` ignores `autoDisabled`, so after late look turns itself off
  the pre-cull and the portal walk still widen. Returning 0 there is right, but the first render after a re-enable would turn with
  an unwidened capture for one frame; it needs a run of the auto-disable path to show.
- **ActorRate's report** takes the main thread's counters with `std::exchange` on the render thread, "between frames" by comment
  only. Older than this work; make them atomics or a ticket copy.
- **Scheduler timing always on**: run and wait times, external-enqueue timing and the per-class counters are about five clock
  reads and ten relaxed atomics per job even without `CS_SCHED_STATS`. DCLF's capture reads queued/active/high-water, so gating
  them needs a flag and a report change.
- **`SchedulerTaskService::Enqueue` allocates per submit** (a scope ticket, a name string, a lambda past `std::function`'s inline
  buffer). Interned names or a move-only task type would remove them.
- **Grass Collision's static cache** still holds `NiPointer`s at process exit; clear it from an exit hook.
- From the notes, still open and not small: phase 4's file watcher loop and Streamline prewarm `std::async`; the uploader's wakes
  and the deleter's one-post frees (sched-p5); I-1 at 16 CPUs (CBPC) and at 4 CPUs (the floors); texture transforms reading ~5,400
  entries per ticket on the main thread (rw-a5); the seal at 16 CPUs (rw-a5); alias-fatal's ~10.8 MB of standalone memory until a
  frame placement plans every epoch.

## Runs

Stages `cleanup-core` (this branch, dc884e2d7's product code) and `cleanup-core-base` (the main checkout's /O2 build of
ee0687e02, the same product code as d26d59d75: the commits after it change docs and test references only), both with nfg's DXVK
and Streamline DLLs and the features' default presets copied in. cs-test from the main checkout (its lab helper). Both stages
deleted after the runs.

| Config | Run | Result |
|---|---|---|
| native-vulkan+quick | `1130-064328-cleanup-core-native-vulkan-quick-cc1` | passed; shot against its reference: 0 wrong tiles, correlation 0.91 |
| guest+quick | `1130-065723-...-guest-quick-cc1` | passed; 2 wrong tiles of 144 (a guard in motion), within the check |
| d3d11+quick | `1130-070335-...-d3d11-quick-cc1` | passed; no reference for d3d11, the shot looked at: same scene as native |
| native-d3d12+quick | `1130-071920-...-native-d3d12-quick-cc1` | passed; 0 wrong tiles, correlation 0.97 |
| native-vulkan+stall-walk | `1130-073737-...-stall-walk-cc1` | passed; 88,342 rounds, 30.6M jobs, every round matched; barriers 3,855 of 3,855; 0 engine reads outside a member |
| native-vulkan+pose-watch | `1130-074120-...-pose-watch-cc1` | passed; player and NPC palettes sampled and changed 61 of 61 updates a second |
| native-vulkan+crowd-anim | `1130-075450-...-crowd-anim-cc1` | passed; 93,635 rounds matched, barriers 4,071 of 4,071 |

Census `native-vulkan+sched-census+sched-invariant`, `--set 'saved_settings.Advanced={"Update Rate Cap"=0}' --set run.affinity=4`,
updates a second per segment (still / turn / walk) from `stall-updates.csv` between the marks. Both "failed" on the invariant's
4-CPU limits (I-1 over P in 66-82% of samples, I-2's submission thread 2.2-2.9% ready), as every 4-CPU census does (sched-p6.md).
`cpu_load`: 0 s saturated in all four.

| Pair | Base d26d59d75 | Branch |
|---|---|---|
| 1, base first (`ccu4`; other processes up to 9.0-9.3 CPUs) | 337 / 288 / 398 | 259 / 289 / 409 |
| 2, branch first (`ccu4b`; others up to 4.1-4.3 CPUs) | 330 / 288 / 419 | 338 / 291 / 417 |

The first pair's still segment was 23% lower on the branch, but every part of the update grew alike, the engine's own jobs
included (Actor movement +65%, Cell animations +49%), which no change here touches, and its turn and walk segments matched. The
repeat in reverse order, on a quieter machine, matches within 3% in every segment: no rate loss.

OMS: `ORGTbbSchedulerTests` and `ORGSchedulerTaskServiceTests` (standalone `tests/Async` build) pass ten times, and five times on
2 CPUs.

Builds: /O2 (`build/Opt`) and `-DSC_UNITY_BUILD=OFF` (`build/NoUnity`) clean; `tools/check-debug-sections.py` and
`tools/check-hardcoded-ui-strings.py --check` pass.

## Decisions made by the agent (to confirm)

1. **Writer publish's collect mode goes; observe stays.** Collect was a production path kept off; observe is the diagnostic that
   the overlapped lane will need. A future collect of palettes is a different path.
2. **The engine threading maps get a note, not a rewrite.** They are dated research records; their engine side holds.
3. **`PreparationWorkers()` is renamed, not changed.** Its callers size DCLF's builds from all oneTBB workers; switching them to
   Preparation's width would change behaviour.
4. **The MainTick order and late look's auto-disabled guard are noted, not fixed**: the first touches the simulation lane's
   sync point (rw-b5b's), the second needs a run of the auto-disable path.
5. **The census comparison is one back-to-back pair plus a repeat in reverse order**, because the first pair's still segment
   moved with the machine's other load.

## Proposed decision-log line

304 (or next). **cleanup-core: the scheduling and read-window work tidied** ([cleanup-core.md](cleanup-core.md)). The engine-read window's
last code (FrameValues' sampling hop ring and accessors) and its comments are gone; writer publish's collect mode
(`CS_WRITER_COLLECT`, off by default since decision 298) is removed and observe mode stays as the diagnostic; OMS's scheduler
drops its unused thread-start hook and keeps the occupancy-only counts only with `CS_SCHED_STATS`; the executor's comments,
cpu-scheduling.md and the read window plan describe what was built, and the engine threading maps note that their CS side
predates the copy group. No behaviour change otherwise; quick in four modes, stall-walk, pose-watch, crowd-anim and the uncapped
4-CPU census match d26d59d75.
