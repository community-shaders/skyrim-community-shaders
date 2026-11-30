# One CPU scheduler for Skyrim's jobs, CS's tasks and CS's threads: roadmap

Status (2026-11-30): phases 0-6 are built (see "Progress" at the end; phase 7 is open). The plan below is the one written by
lead `sched-plan` on 2026-11-29 (round notes: [sched-plan.md](sched-plan.md)); where the build departed from it, "As built"
notes say so. Decisions here are numbered S-1 ...; the director numbers the decision-log entries.

## Goal

Decision 282: with native's update rate uncapped the game thread ran 230-300 updates a second and the render thread's rate
fell from about 176 to 88-170 renders a second. The cores are contended. Decision 241 showed the same shape from outside:
other processes that keep every CPU busy collapse the game update in every mode.

There is a finite number of CPUs, and today three schedulers share them without knowing about each other:

- **Skyrim's job system** (JobListManager): its own worker threads, one per physical core on AE (8 here), plus tasklet,
  Havok, IO and audio threads.
- **CS's executor** (`org::async::Executor`, OMS): 14 + 3 + 2 + 2 threads on 16 CPUs, with its own priority boosts.
- **Every other thread CS, ORG, OMS, BasicRHI, DXVK and the plugins start**, each sized from `hardware_concurrency`
  as if it owned the machine.

The goal, after BasicRenderer's model (`BasicRenderer/src/Runtime/Scheduling/TaskSchedulerManager.cpp`, which owns every
task):

- **One worker budget.** One oneTBB scheduler with a fixed number of workers sized from the CPUs the process may use, minus
  the few dedicated threads that are hot. Skyrim's job lists and CS's tasks run on the same workers, in arenas with
  priorities, and fill every core dynamically. No fixed split between Skyrim's workers and CS's.
- **Every async job that can run as a task runs as a task.** A thread is dedicated only when it must be: it is hot and on
  the frame's critical path (the game's main thread, CS's render thread), or it spends its life blocked on something other
  than the CPU (a GPU timeline, a driver call, a file), so it does not count against the budget.
- **Provably not over-scheduled.** A measured invariant (below), checked by cs-test, says the game never has more runnable
  threads than CPUs and that frame-critical threads do not wait for a CPU.

Standing rules this plan keeps: game logic stays on the game thread (decision 8); the render thread never waits on the
game and the game never waits on it; no waits, retries or fallbacks to hide errors; no switch whose other value only brings
back an old path.

## Where things stand (census, 2026-11-29)

Measured with the census on the lab machine (Ryzen 7 9800X3D, 8 cores, 16 logical CPUs, RTX), /O2 build (Dev-Fast preset
with `SC_DEVFAST_OPTS=OFF`), native Vulkan, `sched-census` (pinned scene still, a steady look turn, the stall-walk route),
the machine otherwise quiet (`cpu_load`: no saturated seconds). Shares are of the samples (one sample about every 40 ms):
"running" is the share in which the thread ran, "ready" the share in which it was runnable but waiting for a CPU. Cores are
CPU time over wall time.

Per run and segment ("still": pinned scene, standing; "walk": the stall-walk route, cells loading). Columns: updates and
renders a second; the game's CPU in cores; the game's runnable threads, mean / 95th percentile; the share of samples in
which the game alone (then the whole machine) had more runnable threads than CPUs; the ready share of the main thread,
the render thread and ORG's submission thread; then for Skyrim's 8 JobThreads, CS's 14 preparation workers and the CBPC
plugin's 18 threads: their cores / their mean ready share.

| Run | Segment | Upd/s | Ren/s | Game cores | Runnable mean / p95 | Over P: game / machine % | Main ready % | Render ready % | Submit ready % | JobThreads cores / ready % | CS workers | CBPC |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| nv-cap60 | still | 60 | 179 | 2.24 | 2.65 / 9 | 3.0 / 5.8 | 0.1 | 0.1 | 0.0 | 0.62 / 0.4 | 0.20 / 0.5 | 0.15 / 0.8 |
| nv-cap60 | walk | 60 | 179 | 2.14 | 2.31 / 8 | 2.2 / 2.2 | 0.3 | 0.3 | 0.3 | 0.50 / 0.2 | 0.22 / 0.3 | 0.05 / 0.5 |
| nv-unc2 | still | 279 | 167 | 7.49 | 9.44 / 22 | 17.2 / 22.4 | 0.6 | 0.0 | 0.0 | 2.53 / 1.8 | 0.44 / 1.9 | 0.86 / 4.9 |
| nv-unc2 | walk | 369 | 167 | 6.49 | 7.96 / 21 | 14.1 / 17.4 | 0.1 | 0.5 | 0.1 | 2.22 / 2.4 | 0.51 / 1.7 | 1.22 / 3.5 |
| nv-unc-a6 | still | 212 | 170 | 5.20 | 12.24 / 24 | 79.6 / 88.4 | 6.4 | 4.0 | 3.6 | 1.53 / 17.4 | 0.25 / 17.5 | 0.26 / 17.5 |
| nv-unc-a6 | walk | 306 | 167 | 4.62 | 9.91 / 22 | 67.7 / 76.6 | 3.8 | 3.5 | 2.9 | 1.47 / 17.7 | 0.27 / 14.9 | 0.32 / 13.1 |
| nv-unc-a4 | still | 160 | 169 | 3.71 | 16.0 / 29 | 95.4 / 97.4 | 8.3 | 6.0 | 6.9 | 1.14 / 26.8 | 0.14 / 22.4 | 0.15 / 49.0 |
| nv-unc-a4 | walk | 232 | 166 | 3.75 | 16.81 / 32 | 96.6 / 97.9 | 8.7 | 5.9 | 6.6 | 1.05 / 23.4 | 0.14 / 28.7 | 0.19 / 46.0 |
| nv-cap60-a4 | still | 60 | 177 | 2.75 | 9.13 / 24 | 61.2 / 71.4 | 16.7 | 5.6 | 7.2 | 0.58 / 15.9 | 0.12 / 15.9 | 0.07 / 18.1 |
| nv-cap60-a4 | walk | 59 | 178 | 2.23 | 9.37 / 28 | 55.4 / 63.3 | 11.8 | 6.1 | 5.7 | 0.43 / 12.6 | 0.12 / 23.4 | 0.05 / 18.3 |
| guest | still | 170 | 170 | 4.83 | 5.85 / 19 | 10.7 / 12.3 | 0.0 | - | 0.7 | 1.57 / 1.6 | 0.53 / 0.9 | 0.73 / 3.2 |
| guest | walk | 172 | 172 | 4.35 | 5.32 / 18 | 6.5 / 8.3 | 0.4 | - | 0.5 | 1.21 / 1.4 | 0.56 / 1.0 | 0.57 / 1.9 |
| d3d11 | still | 46 | 46 | 2.02 | 2.03 / 7 | 1.1 / 1.2 | 0.1 | - | 0.0 | 1.19 / 0.3 | 0.00 / 0.0 | 0.17 / 0.3 |
| d3d11 | walk | 50 | 50 | 2.10 | 2.24 / 8 | 2.1 / 2.2 | 0.1 | - | 0.0 | 1.14 / 0.5 | 0.00 / 0.0 | 0.18 / 0.6 |

Thread counts (one second mid-run): native 208 (Skyrim 28, CS/ORG/OMS 61 of which 27 are idle `BS::thread_pool` threads,
drivers, DXVK and Windows 63, plugins 56: devbench 35, CBPC 18), guest 236, d3d11 222.

What the census shows:

1. **At cap 60 on 16 CPUs nothing waits for long.** The game uses 2.1-2.2 cores; the main, render and submission threads are
   ready under 0.3% of the time. But the game alone has more runnable threads than CPUs in 2-3% of samples (p95 8-9, bursts
   above 16): CS's 14 preparation workers and Skyrim's 8 JobThreads wake together.
2. **Uncapped on 16 CPUs the game over-subscribes the machine.** 280-370 updates a second, 6.5-7.5 cores, 8-9 runnable threads
   on average, 21-22 at p95, more runnable than CPUs in 14-17% of samples. The hot threads still barely wait (under 0.6%):
   they win on priority (dynamic boosts above the normal workers). Renders fall from 179 to 167 a second (-7%) without the
   render thread waiting for a CPU (decision 282 saw drops to 88 in latency-look's look segments; this scenario did not
   go below 166). Two things that scale with the update rate and are not CS's scheduler: the NVIDIA
   Vulkan driver's worker thread (`nvoglv64`, below normal) goes from 0.06 to 0.86 cores and is ready 6% of the time, and
   the CBPC plugin's 18 threads go from 0.15 to 0.9-1.2 cores at 30,000-37,000 context switches a second each.
3. **At 6 CPUs uncapped** the game has 10-12 runnable threads on average and is over-subscribed in 68-80% of samples.
   Skyrim's JobThreads and CS's workers wait for a CPU about two thirds as long as they run (15-18% ready against 20-27%
   running); the main thread is ready 4-6%, the render thread 4%, the submission thread 3-4%. 212-306 updates a second.
4. **At 4 CPUs uncapped** 16-17 threads are runnable on average for 4 CPUs (over in 95-97% of samples). JobThreads are ready
   longer than they run (23-27% against about 20%), CS's workers 22-29%, the blocking workers 41%, CBPC 46-49%, the pipeline
   cache's save thread (lowest priority) 94%; the main thread 8-9%, the render thread 6%, the submission thread 7%. Updates fall
   to 160-232 a second; renders hold at 166-169 (GPU-bound, and the render thread outranks the workers).
5. **At 4 CPUs and the default cap of 60** the game uses only 2.2-2.8 of the 4 cores on average, yet 9 threads are runnable
   on average (p95 24-28) and the CPUs are over-subscribed in 55-61% of samples: every update wakes Skyrim's JobThreads and
   CS's pools at once, then they all sleep. The main thread is ready 12-17% of the time, the render and submission threads
   6-7%. This is the over-scheduling in its plainest form: spare capacity on average, a queue at every burst.
6. **What starves first, in order:** lowest and below-normal background threads (pipeline cache save, blocking workers), plugin
   threads (CBPC), Skyrim's JobThreads and CS's preparation workers together, then the main, render and submission threads.
   Frame work waits because everything is runnable at once, not because one pool is too small: with 4 CPUs the game still
   starts 8 JobThreads, 14 CS workers, 3 frame workers, 2 serial lanes and 2 blocking workers, all sized for 16.
7. **ORG's submission thread is busy and blocks in the driver.** 0.36 cores at cap 60, 0.6 uncapped, 52-62% running; its
   stacks sit in `vkQueueSubmit` and present (`q_submit` -> `nvoglv64`). It uses more CPU than the render thread (0.23-0.39
   cores).
8. **Guest** at 170 updates and renders a second uses 4.4-4.8 cores and is over-subscribed in 7-11% of samples; `dxvk-cs`
   0.37 cores, never ready. **d3d11** (about 46-50 a second here) uses 2 cores and is quiet.

Caveat: `--affinity` limits the CPUs after the process starts, so every pool still has its 16-CPU size; a real 4-core
machine starts fewer threads (Skyrim: 4 JobThreads on AE; CS: 2 preparation workers). The simulation is the worst case
for thread counts, and the right case for the plan (pools sized from a count, not from what is free).

## Skyrim's job system (Ghidra, AE 1.6.1170 and SE 1.5.97)

Full notes with every address: `sched-plan.md`, section "Skyrim's threads". "id" is an AE Address Library id.

- **It is id Tech 5's `idParallelJobList`** (Doom 3 BFG): job lists of `(fn, data)` pairs with signal and sync points,
  a 256-entry submit ring, per-thread list states, and waiters that help. CommonLib's `BSJobs.h` names match it.
- **JobThreads.** Created by JobThread init (AE 0x140cf6a90, id 69362; SE id 67999) from Main init (AE id 36547):
  `min(iMaxJobThreads, X)`, capped at 32, where X is the **physical core count on AE** and the **logical CPU count on SE**
  (8 or 16 on this machine). `iMaxJobThreads:General` (default 32) is read once. Every BSThread starts below normal; the
  JobThreads are raised to normal. No affinity, no ideal processor (the hooks are empty stubs), no OS-visible name.
- **Two rings.** Threads 0-5 serve ring A, threads 6+ ring B, which only "wide" lists use (flag 0x40: 7+ threads and a list
  asking for 7+). Every frame list and dynamic list asks for the constant **6** (AE 0x142011e48). So the frame jobs use six
  workers whatever the CPU; only the wide culling and scene-accumulation lists use more (the census finds JobThreads 7 and 8
  almost idle in every mode).
- **Dispatch.** `JobList::Begin` -> `Submit` (id 69376) runs a list inline when it asks for 0 threads; otherwise
  `NotifyJobThreadForBegin` (AE 0x140cf94f0, id 69398; SE id 68047) pushes it into the ring and releases the semaphore
  once per thread. Workers block in `WaitForSingleObject` (AE 0x140cf61bf), claim jobs by compare-and-swap on the list's
  cursor and call `fn(data)`: **jobs get no thread index**. A worker that meets an unmet sync point re-pushes the list and
  moves on.
- **Waiting.** `JobList::Finish` (AE id 69353, SE id 67992) -> Wait (AE 0x140cf76b0, id 69377): a JobThread waiting on a
  list **helps** (runs that list's jobs only; `bJoblistActiveWait`, default true). **Any other thread, the main thread
  included, spins on `SwitchToThread()`** until the list's last signal count reaches zero, then blocks on the sign-off
  event. `WaitForJobTask` (AE id 69516, SE id 68167) and `WaitForFrameJobs` (AE id 35409) are plain kernel waits on stage
  events and the serving thread's done event.
- **The serving thread** (JobListManager, AE ThreadProc 0x1405fc870, id 35423; SE id 34567): one BSThread, **below normal**.
  Each update it runs the 7 serving lists in order: Begin, block on the list's done event, run its end function, next.
- **Other engine threads:** 6 tasklet workers (BSWin32TaskletManager, normal, `Sleep(1)` after every tasklet), 1 IOManager
  task thread (above normal), Havok `hkCpuJobThreadPool` (`iNumThreads:HAVOK`, default 1), audio (highest), HID input (time
  critical), background process, save/load, Bink, Bethesda.net threads. No separate engine render thread.
- **Per-thread state jobs rely on:** the scrap heap (TLS), the Havok thread memory router (made for every BSThread by
  `HavokThreadMemorySink`, AE id 79103, on the BSThread start event), and TLS memory-context tags. Worker identity matters
  only to Finish's "am I a JobThread" lookup.

### Hook points for one scheduler

| Hook | Where | What it gives | What breaks without care |
|---|---|---|---|
| Dispatch | `NotifyJobThreadForBegin` (AE id 69398, SE id 68047): the only place a submitted list reaches the rings | Each submitted list becomes up to `usedThreads` frame-arena tasks. Each task does what Submit's inline path does: sign up (`numThreadsSignedUp` +0x98), `RunJobsInternal` (AE id 69378) with a fresh list state at the list's version (+0xA0), sign off, `SetEvent(+0x68)` at zero. A task that returns "stalled" (0x10) at a sync point re-enqueues itself; "version changed" (0x20) ends | Nested `Finish` inside a job must help (next row), or the pool can deadlock with every worker waiting on lists queued behind them. Workers need Skyrim's per-thread state. The serving order and stage events stay as they are |
| Wait | `JobList::Finish`/Wait (AE ids 69353/69377, SE id 67992 and its Wait) | Every waiter, worker or not, runs the awaited list's jobs itself, then blocks on the sign-off event. The main thread's `SwitchToThread` spin goes | Waiting must stay on that list's jobs (as Skyrim's own helping does), so the main thread never runs unrelated work |
| Worker state | TBB arena observer `on_scheduler_entry` (once per thread) | Scrap heap and Havok thread memory set up on every TBB worker before it runs a Skyrim job | Without it, Havok queries in ragdoll, animation and physics jobs crash |
| Worker count | `iMaxJobThreads` (AE value 0x142012418, SE 0x141deec50) written at plugin load | With dispatch hooked, JobThreads never wake: 1 is enough. Never 0: lists asking for 6 would then never run | Nothing, once dispatch is hooked |
| Idle point (alternative) | JobThread vtable slot 1 (AE 0x1419a7288) or the wait at AE 0x140cf61bf | JobThreads could also take TBB work while idle | Rejected: two pools again (decision S-3) |

## CS's scheduling today

- **TBB is linked but never schedules.** oneTBB 2022.3 is a static dependency (`cmake/RenderGraph.cmake:97`), used only
  for concurrent containers. No `task_arena`, `parallel_for`, `global_control` or observer anywhere.
- **The OMS executor** (`extern/ORGModuleServices/src/Async/Executor.cpp`, configured in `src/RenderGraph/Async/Lanes.cpp`)
  runs everything: a coordinator thread (above normal), `hardware_concurrency - 2` preparation workers (below normal), a
  serial "scene" lane (above normal), 2 blocking workers (lowest) and `max(2, preparation / 4)` frame-critical workers
  (above normal). It implements `GraphScheduler` (`ORGModuleServices/Async/GraphScheduler.h`), which ORG's task service
  and DCLF use, so it can be replaced behind that interface.
- **Priority boosts** paper over the contention: a frame-critical job raises its worker, a `ParallelFor` helper takes its
  caller's priority, and `WaitBoost` raises every worker while a non-worker thread waits ("the 35-41 s graph installs,
  2026-11-25": below-normal workers under busy normal threads got the CPU only from Windows' starvation boost).
- **Waits on CS's own work:** `ParallelFor` callers (the scene lane, frame-critical jobs, ORG's frame recording, DCLF stages
  kicked from the render thread) run chunks and then `atomic::wait` for chunks a helper holds; the frame values chain's
  `WaitSignalSubmitted` / `ProducerDone` / `*IfDone` on the render side; the command-list pool's 20 ms reset wait; scope
  `Wait()` at teardown.
- **Other pools sized as if they owned the machine:** the ShaderCache compile pool (`BS::thread_pool`, 14 threads), the
  water cache pool, three grass pools, DXVK's shader compilers in guest (16 threads), and the plugins' own threads.
- **Priorities set:** cs-test runs the game in the above-normal class (decision 241). Nothing sets the main thread's or the
  native render thread's priority; ORG's submission thread is normal.

The full thread inventory with each thread's fate is below.

## Target architecture

### Threads

| Class | Threads | Why |
|---|---|---|
| Hot dedicated (counted in the budget) | the game's main thread; CS's render thread (native); in guest, DXVK's `dxvk-cs` | Each is the frame's critical path and runs most of the time; a task would only add queueing. Above normal |
| Dedicated, mostly blocked (not counted) | ORG's submission thread, ORG's async-epoch host thread, the Runtime deleter, the copy-queue submitter, guest's compute and copy submitters, DXVK's submit and queue threads, Skyrim's serving, IO, audio and input threads, the hang watchdog, the blocking lane (2) | Each blocks on a GPU timeline, a driver call (submit, present), a file or a lock, and runs briefly. The census checks that they stay mostly blocked |
| The worker budget | `W = P - H` oneTBB workers, where P is the CPUs in the process's affinity mask (`tbb::info::default_concurrency()`) and H the hot dedicated threads | Every CPU task: Skyrim's job lists, CS's frame-critical, preparation and background tasks |

### Arenas

As built (sched-p2.md, sched-p6.md): each job class has one FIFO queue and as many one-slot runner arenas as jobs it may run
at once (frame-critical `max(2, W/4)`, Preparation `max(2, W/2)`, Background `W/4`, or W while no world frame renders), so a
job wakes at most one worker; the Coordinator and Scene strands are one-slot arenas at high priority. The table below is the
plan's three-arena design.

All three share the same W workers (oneTBB's market moves workers between arenas by priority at task boundaries).

| Arena | TBB priority | OS priority (observer) | Concurrency | What runs there |
|---|---|---|---|---|
| frame | high | normal | W + 1 master slot | Skyrim's job lists (all serving, dynamic, culling and accumulation lists); CS's frame-critical jobs (frame values sampling and uploads, DCLF CPU culls and forward sort, command-list pool growth); the serial lanes as strands (coordinator, scene pass); ParallelFors started from the render thread or the main thread |
| normal | normal | normal | W | Preparation: graph builds, frame revisions, DCLF snapshot builder, program builds, texture imports, ORG's non-frame tasks |
| background | low | below normal | `B = max(1, W / 4)` | Long tasks that cannot be split: shader compiles (fxc, dxc), pipeline cache and manifest saves, water caches, screenshot encodes, BC7 and mip jobs, the delayed periodic tasks (texture streaming tick, shader store save) |

Rules for tasks:

- Frame and normal tasks are short: a job or a chunk of a ParallelFor, about 1 ms or less, so a worker returns to the
  market often and a high-priority arena gets it quickly.
- Long tasks go to the background arena only. Its concurrency cap bounds how many workers a burst of compiles can hold,
  so frame work always has `W - B` workers plus the helping waiters.
- No task blocks on I/O, a GPU fence or a lock another thread holds for long. That work is the blocking lane's (2 threads,
  lowest priority, outside the budget because they wait).
- A thread that waits for tasks helps with them: the main thread runs the job list it waits on (Finish hook); a
  ParallelFor caller runs chunks (as today); the render thread's waits on the frame values chain run that chain's task in
  `frameArena.execute` when it has not started.
- Enqueues from threads outside the arenas (the serving thread, the main thread, the render thread) go straight to
  `task_arena::enqueue`. BasicRenderer found that oneTBB's market mutex made its render thread wait 100-340 ms under
  streaming load and moved such enqueues to a launcher thread (WPR, 2026-11-07); phase 2 measures this here before
  copying the launcher (open question Q-4).

### How Skyrim's jobs and CS's tasks share workers

As built (sched-p3b.md, sched-p6.md): Skyrim's lists do not run on the oneTBB workers. The engine keeps per-thread state in
fixed-size tables (TES's per-thread queues hold 10), so the lists run on K scheduler-owned host threads (`CS host worker N`;
K = clamp(W/2, 2, 6), 3 at two free CPUs), counted in the budget, and the oneTBB workers are the rest (at least two). The host
threads take Preparation jobs while no list waits, keeping one free for the lists. The paragraph below is the plan's design.

Skyrim's lists become tasks in the frame arena through the dispatch hook; CS's frame-critical tasks run in the same arena;
CS's preparation and background work runs in the lower arenas and gets every worker the frame arena does not need. When
Skyrim submits a list that asks for 6 threads, up to 6 tasks are enqueued; on 4 CPUs they run on fewer workers plus the
waiting main thread, on 32 CPUs nothing changes for Skyrim (its lists never asked for more than 6) and the other workers
serve CS. There is no cap on Skyrim's share and no reservation for CS: the market fills cores by priority.

### Priorities

- Above normal: the main thread, the render thread, the submission thread, Skyrim's serving thread (it orders the frame
  lists; today it is below normal and competes with CS's below-normal workers).
- Normal: frame and normal arena workers.
- Below normal: background arena workers (set by the arena observer on entry, restored on exit).
- Lowest: the blocking lane.
- The executor's boosts (`WorkerBoost`, `WaitBoost`, frame-critical raise) are deleted: arena priority does their job.

### Behaviour by CPU count

| Logical CPUs P | Hot H | Workers W | Background cap B | Frame work gets | Notes |
|---|---|---|---|---|---|
| 4 | 2 (main, render) | 2 | 1 | 1-2 workers + the waiting main thread | Skyrim's lists asked for 6 and get what is free; today 4 JobThreads + 2 CS workers + 2 frame workers + ... compete for 4 CPUs |
| 6 | 2 | 4 | 1 | 3-4 + main | |
| 8 | 2 | 6 | 1 | 5-6 + main | Skyrim's 6 fit exactly |
| 16 | 2 | 14 | 3 | up to 14 | Today: 8 JobThreads + 21 executor threads + 14 ShaderCache threads + DXVK's 16 compilers (guest) |
| 32+ | 2 | 30 | 7 (capped at 8) | up to 30 | Skyrim's lists never use more than 6 (plus the wide culling lists) |

Guest and d3d11 have no CS render thread: H is 1 (main) in d3d11 and 2 (main, `dxvk-cs`) in guest.

## The invariant: proof of no over-scheduling

Checked by `threads.py` from the census of a run (one sample of every thread's state about every 40 ms):

- **I-1, the game never over-subscribes the CPUs.** Over each 1-second window, the 95th percentile of the game's
  runnable threads (running or ready) at normal priority or above is at most P, and over a segment the share of samples
  above P is under 1%.
- **I-2, frame-critical threads do not wait for a CPU.** Over every segment, the ready share (runnable, not running) of
  the main thread, the render thread and the submission thread is under 2%, and the frame arena's workers' summed ready
  share is under 5% of their running share.
- **I-3, no thread outside the inventory.** Every game thread with 0.01 cores or more maps to a role in the inventory
  (the census labels threads by name, by CS's creating lambda and by Skyrim's thread procedure). A new CS, ORG or OMS
  thread without an inventory row fails; plugins' and drivers' threads are reported, not failed.
- **I-4, the machine is quiet.** The check holds only when `cpu_load` reports no saturated seconds from other processes
  (decision 241); otherwise it is inconclusive, not failed.

How cs-test checks it (phase 0): a run option `census = true` starts `threads.py record` beside the game, the run's
`result.json` gets a `sched` block (per segment: I-1 to I-3 numbers and the top threads), and `expect.sched` holds the
limits. The regression set is this round's: `native-vulkan+sched-census` uncapped at 16, 6 (`--affinity 6`) and 4 CPUs,
at cap 60 with 4 CPUs, `guest+sched-census` and `d3d11+sched-census`.

## Thread inventory and fates

Counts are on 16 logical CPUs. "Becomes a task" means the thread is deleted and its work runs on the shared scheduler.

| Thread or pool | Created at | Count (16 CPUs) | Priority today | Mode | Fate |
|---|---|---|---|---|---|
| Game main thread | engine | 1 | normal | all | **Dedicated** (decision 8). Raised to above normal (phase 1). Helps the job lists it waits on (phase 3). |
| "CS native render thread" | `src/RenderGraph/Engine/Native/RenderThread.cpp:502` | 1 | normal (not set) | native | **Dedicated.** Raised to above normal (phase 1). Joins the frame arena as a master for its own ParallelFors (phase 2). |
| GraphHost submission thread | `extern/OpenRenderGraph/src/Host/GraphHost.cpp:520` | 1 | normal (not set) | both | **Keep dedicated, mostly blocked** (in the driver's submit and present), named, above normal (phase 1); decision S-4. |
| GraphHost async-epoch host thread | `GraphHost.cpp:2869` | 1 | normal | both | **Keep dedicated, waiting**: it blocks on GPU timelines. Its CPU work (ticket completion, lease retirement) stays short; named (phase 1). |
| Frame placement worker | `extern/OpenRenderGraph/src/Host/FramePlacement.cpp:51` | 1, lazy | normal | both | **Becomes a task** (normal arena, coalesced). |
| Runtime deleter | `extern/OpenRenderGraph/src/Render/Runtime/Runtime.cpp:124` | 1 per Runtime | normal | both | **Keep dedicated, waiting** (driver frees block on the GPU); lowered to below normal, named. |
| Resource cleanup queue (detached) | `extern/OpenRenderGraph/src/Render/Runtime/ResourceCleanupQueue.cpp:37` | 1 per queue | normal | both | **Merges into the Runtime deleter.** |
| Copy-queue upload submitter (jthread) | `extern/OpenRenderGraph/src/Render/Runtime/CopyQueueUploadService.cpp:143` | 1, lazy | normal | both | **Keep dedicated, waiting** (queue owner); its 1 ms completion poll becomes a timeline wait (phase 5). |
| ShaderStore saver | `extern/ORGModuleServices/src/ShaderStore.cpp:571` | 1 | normal | both | **Becomes a delayed task** (background arena). |
| CompletionFlight fallback thread | `extern/ORGModuleServices/src/CompletionFlight.h:89` | 1 per launch | normal | both | **Deleted**: every compiler and pipeline registry gets the scheduler's submitter. |
| NvPerf service | `extern/OpenRenderGraph/src/Telemetry/NvPerfCapture.cpp:1024` | dev only | normal | dev | Keep (diagnostic, off in Release). |
| Streamline prewarm (`std::async`) | `extern/BasicRHI/rhi_dx12.cpp:12923` | 1, D3D12 | normal | native D3D12 | **Becomes a task** (background). |
| "CS coordinator" (Executor domain 0) | `extern/ORGModuleServices/src/Async/Executor.cpp:381`, `src/RenderGraph/Async/Lanes.cpp:60` | 1 | above normal | both | **Becomes a serial lane (strand) in the frame arena.** |
| "CS worker N" (Preparation) | `Executor.cpp:381`, `Lanes.cpp:77` | hw-2 = 14 | below normal, boosted | both | **Becomes the TBB workers** (normal arena for its jobs; ParallelFor in the caller's arena). |
| "CS serial lane" (Scene) | `Executor.cpp:381`, `Lanes.cpp:54` | 1 | above normal | both | **Becomes a strand in the frame arena**; its ParallelFors in the frame arena. |
| "CS blocking worker N" (Streaming) | `Executor.cpp:381`, `Lanes.cpp:72` | 2 | lowest | both | **Keep as the blocking lane** (outside the budget, waiting on I/O and graph locks; decision S-6). |
| "CS frame worker N" (frame-critical) | `Executor.cpp:388`, `Lanes.cpp:66` | max(2, 14/4) = 3 | above normal | both | **Deleted**: frame-critical jobs go to the frame arena (high priority); the waiter helps. |
| "CS ORG compute submit" / "CS ORG copy submit" | `src/RenderGraph/RenderGraphRuntime.cpp:841` | 1 + 1 | above normal | guest | **Keep dedicated, waiting** (queue owners on DXVK's queues). The copy submitter's CPU wait on batch waits (`WaitForPoints`) goes (phase 5). |
| "CS texture streaming" | `src/TextureStreaming/Streamer.cpp:1104` | 1 | lowest | both | **Becomes a delayed task** (250 ms tick, background arena). |
| "CS DCLF texture import" | `src/Features/DrawcallLimitFix/Core/Gpu/GpuTextures.cpp:901` | 1 | normal | both | **Becomes tasks** (normal arena; one in flight per import batch). |
| ShaderCache management jthread | `src/ShaderCache.cpp:2595` | 1 | below normal | both | **Deleted**: admission becomes the background arena's concurrency limit. |
| ShaderCache compile pool (`BS::thread_pool`) | `src/ShaderCache.h:675` | hw-2 = 14 | below normal per task | both | **Becomes background-arena tasks** (bounded concurrency). |
| File watcher queue jthread | `src/ShaderCache.cpp:2634` | 1 when on | below normal | dev | **Becomes a delayed task**; efsw's own watcher thread stays (library, waiting). |
| Water disk-cache pool + monitor | `src/Features/UnifiedWater/WaterCache.cpp:284, 315` | P-cores-4, +1 | normal | both, one-shot | **Becomes background-arena tasks + a continuation.** |
| Grass loader / allocator / preparation pools | `src/Features/GrassOptimizations/GrassMeshLibrary.cpp:181`, `GrassBucketBuffers.cpp:290, 326`, `GrassBucketStore.cpp:343` | 3 | normal | guest/d3d11 path | Loader and preparation **become tasks**; the allocator (D3D11 buffer creation stalls) **joins the blocking lane**. GrassOptimizations is slated for retirement in native (native-parity plan). |
| Screenshot worker (+ libavif/aom encoder threads) | `src/Features/ScreenshotFeature.cpp:1027`, `Screenshot/Avif.cpp:104` | 1 (+ up to 4) | normal | both | **Becomes a background task**; aom's threads set to 1 (the encode runs as one task). |
| Pipeline cache save, DCLF manifest save, old-cache cleanup, DCLF capture packaging, menu `std::async` | `src/RenderGraph/PipelineCache.cpp:88`, `PipelineKeySource.cpp:195`, `src/Utils/SharedShaderStore.cpp:21`, `Diagnostics/Capture/Capture.cpp:397`, `src/Menu/AdvancedSettingsRenderer.cpp:94` | 1 each, short-lived | lowest/normal | both | **Become background tasks** (delayed where they sleep first). |
| Hang watchdog | `src/HangWatchdog.cpp:281` | 1 | normal | both | **Keep dedicated** (must not depend on the pool), waiting. |
| Test, probe and diagnostic threads (CS_TEST_CRASH, CS_PASS_SAMPLE, CS_AB_PROBE, VkTrace, Tripwire report, dxvk-cs finder, test status writer, exit timer) | `src/CrashDump.cpp:209`, `src/GpuEventTimers.cpp:707`, `src/Vram/MemProbe.h:136`, `src/Features/Upscaling/VkDriverTrace.cpp:230`, `src/RenderGraph/Engine/Tripwire/Tripwire.cpp:2585`, `Core/Render/Direct/Sites.cpp:1384`, `src/Testing/Status.cpp:270, 308` | switches | various | dev/test | Keep (off by default, sleeping); counted by the census as "diagnostic". |
| Tracy client worker and symbol threads | Tracy (Release: on demand) | 2 | normal | all | Keep (idle until a profiler connects). |
| DXVK `dxvk-cs`, `dxvk-submit`, `dxvk-queue`, `dxvk-descriptor`, `dxvk-cache`, fence waiters, `dxvk-adapter` | `extern/dxvk/src/...` | ~8 | normal | guest | Keep (queue owners, waiting). `dxvk-cs` is guest's hot thread. |
| DXVK `dxvk-shader-*` | `extern/dxvk/src/dxvk/dxvk_pipemanager.cpp:117` | hw (16) | lowest | guest | **Capped through `dxvk.numCompilerThreads`** to the background budget (phase 5). |
| Streamline / NGX / FSR-FG / NVIDIA driver threads | DLLs | varies | varies | per feature | Outside CS's control; counted by the census as "driver". |

## Phases

Each phase lands on its own and is testable with the census. Phases 2-4 are the bulk.

### Phase 0: the census in cs-test, and the baseline

- Scope: `threads.py` (done in this round) becomes a run option: `census = true` in a config or `--set run.census=true`
  starts the recorder for the game's PID, `result.json` gets `sched`, `expect.sched` holds I-1 to I-3's limits, the
  summary clause names the worst thread. The inventory's roles become a table the report reads (`tools/cs-test/data/`).
- Files: `tools/cs-test/threads.py`, `cstest/runner.py`, `cstest/outcome.py`, `configs/sched-census.toml`, README.
- Removes nothing. Test: the regression set (above), twice, to see the spread.
- Risks: the sampler itself uses about half a core (`NtQuerySystemInformation` over every thread of the machine, about
  15-25 ms a call); keep the 40 ms interval and report its CPU.
- Depends on nothing.

### Phase 1: names and priorities (small; the interim step)

- Scope: name every CS, ORG and OMS thread at its creation site (`SetThreadDescription`; the submission, async-host,
  deleter, cleanup, copy-submit, placement, shader-store, texture-import and ShaderCache threads are unnamed today);
  raise the main thread, the render thread and ORG's submission thread to above normal; raise Skyrim's serving thread to
  above normal (it is a BSThread; set it from CS at the first update through the JobListManager singleton's thread handle).
- Files: `RenderThread.cpp`, `GraphHost.cpp` (ORG submodule), `Runtime.cpp`, `ResourceCleanupQueue.cpp`,
  `CopyQueueUploadService.cpp`, `FramePlacement.cpp`, `ShaderStore.cpp` (OMS), `GpuTextures.cpp`, `ShaderCache.cpp`,
  `Snapshot/Publication.cpp` (main thread).
- Removes nothing; it is the interim measure while phases 2-3 land, and it is not a cap or a split.
- Test: census uncapped and at 4 and 6 CPUs before and after; I-2 for the main, render and submission threads.
- Risks: above-normal hot threads can starve normal workers that they wait for (priority inversion). The render thread's
  waits on the frame values chain are the case to watch; phase 2's helping removes it.
- Depends on phase 0.

### Phase 2: the OMS scheduler on oneTBB

- Scope: a `GraphScheduler` implementation on oneTBB (`TbbScheduler`, OMS `src/Async/`), after BasicRenderer's
  `TaskSchedulerManager`: `global_control::max_allowed_parallelism = W + 1`, the three arenas, arena observers for OS
  priority, CS's domains mapped to arenas (Preparation -> normal, FrameCritical -> frame, Coordinator and Scene -> strands
  in the frame arena, Streaming -> the blocking lane), `ParallelFor` on `tbb::parallel_for` inside the caller's arena
  (callers outside any arena enter the frame arena with `execute`), delayed jobs on one timer thread that only enqueues.
- Files: `extern/ORGModuleServices/src/Async/*` (new scheduler, the executor deleted), `src/RenderGraph/Async/Lanes.cpp`,
  `src/Async/ExecutorTaskService.cpp`, ORG's `CommandListPool.cpp` (its 20 ms reset wait becomes a helping wait).
- Removes: the executor's 21 threads and their boosts (`WorkerBoost`, `WaitBoost`, the frame-critical raise), the
  `frameCriticalWorkers` threads.
- Test: `native-vulkan+quick`, `native-d3d12-quick`, `guest+quick`, perf-taa in each mode (one sample each), the census
  set; I-1 and I-2 against phase 1's numbers.
- Risks: oneTBB's market mutex on enqueues from outside an arena (Q-4); strands must keep the serial lanes' order
  exactly; `ParallelFor`'s exact chunk boundaries (callers index results by `begin / grain`) must be kept with a
  `simple_partitioner` and a fixed grain; exceptions stay fatal.
- Depends on phase 0. Phase 1 helps measure it.

### Phase 3: Skyrim's job lists on the scheduler

- Scope: the dispatch and wait hooks above (SE and AE pairs), the worker-state observer, `iMaxJobThreads` set to 1 at
  plugin load, a census role for the TBB workers that ran Skyrim jobs (Tracy zones per list from the existing frame-job
  thunks in `EngineZones.cpp`).
- Files: a new `src/Scheduling/EngineJobs.{h,cpp}` (hooks), `src/EngineZones.cpp` (the job-name table, reused),
  CommonLib's `BSJobs.h` layout.
- Removes: Skyrim's 8 JobThreads' work (the threads stay, blocked), the main thread's `SwitchToThread` spins in Finish,
  the second worker group.
- Test: every mode (the engine's jobs run in guest and d3d11 too): `d3d11+sched-census`, `guest+sched-census`,
  `native-vulkan+sched-census` uncapped and at 4 CPUs; `stall-walk` (cell loads), `judder-walk`, a Havok-heavy scene
  (ragdolls: a fight with `tcai` off), `latency-look`; the stall probe's frame-job table must show every job still runs.
  Stage events (`WaitForJobTask`) and `WaitForFrameJobs` times are the checks.
- Risks: a job that assumes a BSThread (thread-local state not covered by the observer) crashes or corrupts; a list whose
  sync points stall many times spins through the arena (re-enqueue), which needs a bound in the census; SE's two rings and
  its 16-thread count differ from AE's; mods that hook the job system (none known; check SKSE plugins that patch
  `JobListManager`).
- Depends on phase 2.

### Phase 4: CS's own threads become tasks

- Scope: every "becomes a task" row of the inventory: texture streaming's tick, DCLF's texture importer, frame placement,
  the shader store saver, CompletionFlight's fallback thread (every compiler and pipeline registry gets the scheduler's
  submitter), ShaderCache's compile pool and its management thread (admission becomes the background arena's cap), the
  water cache pool and monitor, the grass loader and preparation pools, the screenshot worker (aom with one thread),
  the one-shot save and cleanup threads, the menu's `std::async`.
- Files: as in the inventory.
- Removes: about 25 threads plus the 14-thread ShaderCache pool.
- Test: `shader-reload`, `fxc-corpus` (compiles), `screenshot-clean`, `vram-loads` (texture imports), the census;
  compile throughput with a cold cache must not drop by more than the background cap explains.
- Risks: compile admission at P-cores / 2 today vs the background cap B: a cold-cache load may get slower on 16 CPUs if
  B = 3 (Q-2 proposes the menu's cap at load time).
- Depends on phase 2.

### Phase 5: waiting threads that poll or wait on the CPU

- Scope: the copy-queue submitter's 1 ms completion poll becomes a timeline wait; guest's copy submitter's CPU wait on a
  batch's waits (`WaitForPoints`) goes (the batch waits on the GPU); the resource cleanup queue merges into the Runtime
  deleter; DXVK's `numCompilerThreads` follows the background cap in guest (set through `DXVK_CONFIG` before DXVK loads,
  as `src/Features/RenderDoc.cpp` does); find what per-update work drives the NVIDIA driver's worker thread from 0.06 to
  0.86 cores uncapped (Q-7).
- Files: `CopyQueueUploadService.cpp`, `RenderGraphRuntime.cpp`, `ResourceCleanupQueue.cpp`, `Runtime.cpp`, the
  DXVK configuration CS sets.
- Removes: one thread, the polls. Test: `native-vulkan+quick`, `guest+quick`, the census (these threads' context switches).
- Depends on phase 0 only.

### Phase 6: the serving thread and the rest of the engine's pools (by evidence)

- Scope: only what the census shows as contended after phase 3: the serving thread's list chain as task continuations
  (its blocking wait per list becomes the next list's enqueue), the tasklet manager's 6 workers through the same dispatch
  pattern, Havok's worker pool.
- Depends on phase 3.

### Phase 7: low-core validation and the release check

- Scope: the census set at 4, 6 and 8 CPUs and on the RX 6600 machine; a hybrid Intel machine if one is available (Q-5);
  thresholds in `expect.sched` set from the results; the handoff document's scheduling section.
- Depends on phases 3 and 4.

## Order and dependencies

```
phase 0 (census in cs-test, baseline)
  -> phase 1 (names, priorities; interim)
  -> phase 2 (OMS scheduler on oneTBB)
       -> phase 3 (Skyrim's job lists on it)
            -> phase 6 (serving thread, tasklets, Havok: by evidence)
       -> phase 4 (CS threads become tasks; parallel with 3)
  phase 5 (polls and CPU waits; any time after 0)
  -> phase 7 (low-core validation; after 3 and 4)
```

Phases 3 and 4 suit two leads at once (engine hooks vs CS code). Phase 2 is one lead: it changes the scheduler every other
phase builds on.

## Decisions (decided by the agent, to confirm)

- **S-1. Skyrim's jobs run through the shared oneTBB scheduler** (the director's relayed user preference, binding): the
  dispatch hook turns each submitted list into frame-arena tasks. No cap on Skyrim's workers and no fixed split between
  Skyrim and CS, as the target or as an interim step: a static count is wrong on every machine but the one it was tuned on.
- **S-2. TBB's workers run Skyrim's jobs; Skyrim's JobThreads do not join TBB** (to confirm). Making JobThreads arena
  participants (hooking their idle wait) keeps two queues, Skyrim's rings and TBB's, and a count fixed at Main init. With
  dispatch hooked, `iMaxJobThreads = 1` leaves one blocked JobThread.
- **S-3. Waiters help on the list they wait for, then block** (to confirm): the Finish hook replaces both Skyrim's
  JobThread helping and the main thread's `SwitchToThread` spin. Nested lists inside jobs cannot deadlock the pool.
- **S-4. ORG's submission thread stays dedicated, above normal, outside the worker count** (to confirm). It owns submission
  order (the sequencer), its stacks sit in `vkQueueSubmit` and present, so as a task it would hold a worker inside driver
  calls; it is ready only 3-7% at 4-6 CPUs. It is not counted in H because it blocks often (38-48% of samples not
  running even uncapped); phase 7 revisits this on 4-core hardware.
- **S-5. Hot threads H: the main thread and the render thread in native, the main thread and `dxvk-cs` in guest, the main
  thread in d3d11; W = P - H** (to confirm). The main thread runs 52-69% of samples uncapped, the render thread 31-41%,
  `dxvk-cs` 40%.
- **S-6. Three arenas (frame high, normal, background low with B = max(1, W / 4) concurrency), OS priority set by arena
  observers** (to confirm), after BasicRenderer's three arenas. Long, unsplittable tasks only in the background arena.
- **S-7. A blocking lane of 2 lowest-priority threads stays outside the budget** for work that waits on files or the
  graph's locks (to confirm): the 2026-11-21 deadlock (ORG tasks queued behind blocking jobs) is why it is separate.
- **S-8. The OMS executor is replaced behind `GraphScheduler`, not wrapped** (to confirm): its domains, boosts and
  frame-critical threads go; callers keep their interface.
- **S-9. The same scheduler in every mode** (to confirm): Skyrim's jobs and CS's executor run in guest and d3d11 too, and the
  census shows the same bursts there. Guest's rendering order does not change; only where CPU work runs. See Q-1.
- **S-10. The interim step is phase 1 (names and priorities), not a cap** (to confirm): raising the main, render and
  submission threads helps where they wait (12-17% ready for the main thread at 4 CPUs and cap 60), but the bursts that make
  them wait come from the pools, which only phases 2-3 fix.
- **S-11. The census runs outside the game** (to confirm): no in-process switch; `threads.py` reads the OS's thread states.
  An in-process sampler would be one more thread in what it measures.

## Open questions (recommended answer first)

- **Q-1. Route Skyrim's jobs in guest and d3d11 as well as native?** Recommended: yes (S-9). The alternative, native only,
  keeps a second scheduler in the modes most users run. Check: `d3d11+sched-census` and `guest+sched-census` before and
  after phase 3, and the stall probe's frame-job table.
- **Q-2. Background cap during loading screens and the main menu?** Recommended: B = W while no world frame renders (the
  frame arena is idle then), so cold-cache compiles keep today's throughput; back to W / 4 at the first world frame. This is
  a state-driven limit, not a split.
- **Q-3. Reserve a CPU (CPU sets) for the render thread, as BasicRenderer can?** Recommended: not at first. The census shows
  the render thread rarely waits; reserving a CPU removes one from the budget on 4-core machines. Revisit in phase 7.
- **Q-4. Enqueue from outside the arenas directly or through a launcher thread?** Recommended: directly, with a Tracy zone
  on each external enqueue; copy BasicRenderer's launcher only if the zone's p99 exceeds 0.1 ms in the census runs. A
  launcher adds a thread hop to every Skyrim list dispatch.
- **Q-5. Hybrid CPUs (P and E cores)?** Recommended: constrain the background arena to efficiency cores when the machine has
  them (`task_arena::constraints::core_type`) and keep the frame arena unconstrained. Needs a hybrid Intel machine to test.
- **Q-6. The uncapped default (decision 282) before the scheduler lands?** Recommended: keep the cap at 60 by default until
  phase 3 passes the census at 4 and 6 CPUs. Uncapped, the game makes 280-370 updates a second for 167 renders: the
  scheduler stops the over-subscription but not the wasted updates (D-2's display-rate question).
- **Q-7. The NVIDIA driver thread that grows with the update rate (0.06 -> 0.86 cores)?** Recommended: find what per-update GPU
  work feeds it (the frame values sampling job is kicked per ticket by the game half, handoff section 6) in phase 5; it is outside
  CS's scheduler but CS's work drives it.
- **Q-8. Plugins' own threads (CBPC: 18 threads, about 1 core and 600,000 context switches a second uncapped)?** Recommended:
  report, do not hook. The census names them; a companion-mod note (`companion-engine-fix-candidates.md`) can mention that
  CBPC's pool scales with the update rate.
- **Q-9. Havok's `iNumThreads` (default 1) and the tasklet manager's 6 threads?** Recommended: leave them until phase 6; the
  census shows the tasklets idle (0.01 cores) and Havok's pool is one thread.

## Director's review (2026-11-29, decision 283)

Accepted, with these changes:

- **S-1 to S-11 accepted.** Q-1 to Q-4 and Q-6 to Q-9 as recommended.
- **Phase 1 does not raise the main thread.** Today the main thread spins on `SwitchToThread()` in `JobList::Finish` while
  normal-priority JobThreads run the list; above normal on 4 CPUs that spin can starve the workers it waits for. Phase 1 raises
  the render thread, ORG's submission thread and Skyrim's serving thread only. The main thread is raised in phase 3, in the same
  change as the Finish hook that removes the spin.
- **Phase 3 proves no job is lost before it lowers `iMaxJobThreads`.** Step one routes lists through the dispatch hook with
  per-list counts of jobs run and sign-offs, compared with the engine's own list bookkeeping (and the stall probe's frame-job
  table) in d3d11, guest and native; any mismatch is fatal. Only then does `iMaxJobThreads` go to 1. Every SE id the phase uses is
  checked in Ghidra first, and the arena observer is built from a full reading of `BSThread`'s start path (every TLS slot and
  per-thread object a job can touch), not only the scrap heap and Havok memory.
- **Q-5 (hybrid CPUs) moves to phase 7.** No hybrid machine is available; no untested core-type code lands before then.
- **The wasted updates uncapped** (280-370 updates for 167 renders) are D-2's question (a display-rate cap), taken up after
  phase 3 with the census.

Lead order: wave 1 is phase 0 + 1 (one lead) and phase 5 (one lead); wave 2 is phase 2 (one lead, alone on the scheduler);
wave 3 is phases 3 and 4 in parallel; then phase 6 by evidence and phase 7.

## Progress

- **Phases 0 and 1: done** (2026-11-29, decision 284, [sched-p01.md](sched-p01.md)). The census is a cs-test run option; every
  thread is named; render, submission and serving threads are above normal.
- **Phase 5: done** (2026-11-29, decision 285, [sched-p5.md](sched-p5.md)). Follow-ups (uploader and deleter wakes, the census's
  "still" mark) go to phase 4.
- **Phase 3: done** (step one decision 286, [sched-p3.md](sched-p3.md); step two decision 290, [sched-p3b.md](sched-p3b.md)).
  Skyrim's lists run on scheduler-owned host threads, not oneTBB workers (engine TLS table limit). Follow-up: idle host threads
  take engine-safe tasks, or K adapts.
- **Phase 2: done** (decision 287, [sched-p2.md](sched-p2.md)). The idle search cost was cut in decision 291.
- **Phase 4: done** (decision 289, [sched-p4.md](sched-p4.md)). Open: one-worker machines (a compile can starve the normal
  arena), the shader file watcher and the Streamline prewarm `std::async`.
- **Shared budget, prompt sleep, launch-time affinity: done** (decision 291, [sched-p6.md](sched-p6.md)). Phase 6 not needed
  (the engine's other pools are uncontended). I-1 at 16 CPUs fails on CBPC alone. Next: phase 7.
