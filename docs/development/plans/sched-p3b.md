# sched-p3b: Skyrim's job lists as tasks, phase 3 step two (2026-11-29)

Lead `sched-p3b`, branch `sched/p3b` (CS, and OMS `sched/p3b`), worktree `org-port-worktrees/sched-p3b`, from org_integration
454145921 (phases 0, 1, 2, 5 and phase 3 step one), stage `sched-p3b` (/O2: Dev-Fast with `SC_DEVFAST_OPTS=OFF`, `build/Opt`).
Plan: [cpu-scheduling.md](cpu-scheduling.md), phase 3, the invariant and the director's review (decision 283). Step one's
Ghidra tables and design: [sched-p3.md](sched-p3.md). The scheduler: `sched-p2.md`.

## Commits

CS `sched/p3b`: 708cc6f3b feat(sched): Skyrim's job lists run as tasks; 740edfa4e chore: bump OMS for the scheduler's host
threads; 8af703b52 fix(sched): host threads keep up with JobThreads; 4ea021c34 chore: bump OMS for host jobs that go first;
b822069dd merge of org_integration ada6e175f (phase 4); then these notes. OMS `sched/p3b`: b330ca8 feat(async): host threads
for a host's own jobs; a1dbc21 feat(async): host jobs that go ahead of the queue; 50f9246 merge of OMS ce9bb73 (phase 4's).
Nothing pushed.

## What was built

Skyrim's job lists run as tasks on CS's scheduler, and its JobThreads go idle (one is made, and no list reaches it).

- **Dispatch** (`Scheduling::EngineJobs::Dispatch`, Submit's call to NotifyJobThreadForBegin, AE 69376 +0x1F3 / SE 68008
  +0xDF): the list becomes `min(usedThreads, entries, host threads)` tasks (`DispatchHostJob`). Each joins its list's round,
  signs up (`numThreadsSignedUp`), runs RunJobsInternal with a fresh state at the list's version and signs off (SetEvent at
  zero). A list that waits for another list (Begin's second argument) is fatal: no engine caller on either runtime passes one
  (every call site of Begin checked in Ghidra, AE 30 and SE 29: `xor edx,edx`).
- **Sync points**: a task whose RJI call returns 0x10 (it passed a sync point others stalled at) enqueues one task per stall from
  its own position, as the worker loop re-pushes the list, **ahead** of the queued host jobs (`HostOrder::First`). Per round the
  re-enqueues are bounded by `syncs * tasks + syncs * (syncs + 1) * waits` (each stall ends a task and each pass replaces the
  stalls, so live tasks stay at the dispatched ones plus the waiters' stalls); above it is fatal. No run came near it.
- **Rounds and list lifetime**: a task joins a round only while it is open (a per-list round number and a joined count). Wait,
  CallClear and the next Begin retire the round and wait for the tasks inside to leave, so no task touches a list after its Wait
  or Clear (lists may be freed then). Tasks that start later find the round closed and run nothing ("late"). Stale ring
  descriptors are gone: 0 stale sign-ups in every run (step one: up to one in four).
- **Wait** (AE 69377 / SE 68009) is replaced whole (a jump at its entry, its first 10 bytes checked). The engine's early returns
  are kept in order. A host thread (a job waiting on a list it began) runs the list's unclaimed entries from the claim cursor,
  as a JobThread's `bJoblistActiveWait` helping does; then every waiter blocks on the list's progress counter (`atomic::wait`,
  bumped on a 0x10 pass and when the last signal group reaches zero). No `SwitchToThread`. Then the round is retired, the version
  bumped, the engine's own sign-off wait kept, step one's round check, Clear, flag 2.
- **The main thread does not help.** Today it never runs entries (it spins), and some jobs branch on the main thread: AE
  0x14018dd90 (AttachDistant3D) attaches at once on the main thread and queues a task elsewhere. Running entries there while
  other entries of the same list run on host threads would be a race the engine never had. So it blocks. It runs above normal
  from plugin load (the director's condition: the spin is gone in the same change). The census shows priority 12, was 11.
- **The observer** (`Worker::Prepare`, a `thread_local`, before a host thread's first Skyrim job): fatal if the JobThread start
  callback (AE 410358 / SE 523798) is set; `MemoryManager::GetThreadScrapHeap`; a stand-in BSThread (0x50 bytes in BSThread's
  layout: vtable, critical section, duplicated handle, thread id, initialized); Havok's pre-registration with 0x32000
  (AE 79091 / SE 77203); BSThreadEvent{stand-in, start} through the engine's source (AE 410209 + 68462 / SE 523670 + 67164),
  which installs the router. The stop event goes out from the `thread_local`'s destructor.
- **iMaxJobThreads = 1**: Main's init calls JobThread init with the setting's value (AE 36547 +0x9B2 / SE 35548 +0x642, the only
  read of the setting on either runtime); that call is hooked to pass 1, so a user's INI cannot override it. kDataLoaded checks
  that exactly one JobThread was made (fatal otherwise). The worker loop's and SE ThreadProc's RJI sites are fatal if reached.
- **Step one's counting stays on**: every round is checked at its close against the engine's bookkeeping, now also with the
  engine's sign-up count at the wait (final now that no JobThread holds a ring descriptor), and the stall probe's frame-job
  thunks against the hook's counts at each update's end.

OMS (`sched/p3b`): `TbbScheduler` gets **host threads**: `Desc::hostThreads` scheduler-owned threads, named
`CS host worker N`, normal priority, outside the arenas, taking `DispatchHostJob` jobs from one FIFO (`HostOrder::First` pushes
to the front). The blocking lane and the host threads share one lane type (`ThreadLane`, `RunLane`). `OnHostThread()`,
`HostJobs()`, `ThreadRole::Host`, a statistics row `kHostJobRow`. The default worker count leaves the host threads out. Unit
test `TestHostJobs` (fixed thread set, push order, `First`, refusal without host threads, worker accounting); the scheduler
tests pass ten times, also on 2 CPUs.

CS: `Lanes.cpp` sizes the host threads (`EngineJobs::HostThreads(W)`: half the free workers, 2 to 6) and keeps at least two
TBB workers; `thread-roles.json` gets `CS host worker`; DCLF's release guard (a diagnostic switch) no longer counts the engine's
releases inside Skyrim jobs on scheduler threads (`EngineJobs::InJob()`).

## The design chosen, and why

### Not an arena: a fixed set of host threads

The first build put the lists in a dedicated oneTBB arena of 6 slots (the brief's option). d3d11 quick passed, then guest,
native Vulkan and native D3D12 quick all crashed during loading at the same place: `Job_IO` (AE 0x1406d3060) -> IO completion
-> AE 13116 -> **AE 13238, a per-thread table in Win32 TLS of fixed capacity**: each new thread takes the next slot and gets
null past the end, which the caller dereferences. A one-off diagnostic read TES's table (TES +0xa8 -> +0x28): **capacity 10**,
and in native all 14 oneTBB workers ran Skyrim jobs over the run (workers move between arenas, so any of them takes any
task). The JobThreads were a fixed set: six serve ring A, two more only the wide lists. So the engine needs the threads that
run its jobs to be few and fixed; no oneTBB arena, frame-critical or dedicated, can promise that, and patching each such table
would miss the ones not found (Job_IO also hands each thread one bit of a 32-bit mask, AE 0x142013ae0).

So the lists run on host threads, a fixed set the scheduler owns. They are counted in the budget: with W = P - H free, K =
clamp(W / 2, 2, 6) host threads and max(2, W - K) oneTBB workers.

| CPUs | mode | free W | host threads K | oneTBB workers |
|---|---|---|---|---|
| 16 | native, guest | 14 | 6 | 8 |
| 16 | d3d11 | 15 | 6 | 9 |
| 6 | native | 4 | 2 | 2 |
| 4 | native | 2 | 2 | 2 (two over P when all are busy) |

Why at least two host threads: with one (K = W / 2 at least 1, the build before the final one), 4 CPUs uncapped lost a fifth of
its updates (161 / 156 / 197 against phase 2's 203 / 187 / 242; WaitForFrameJobs 3.7 ms against 2.3), because the main thread
does not help. With two: 214 / 191 / 247.

Why at least two oneTBB workers: with one, the 4-CPU census runs hung while loading. DCLF's frame values upload
(`FrameValues::Impl::WaitTurn`) waits in a frame-critical job for another frame job, which cannot start in a one-slot frame
arena (hang report: the main thread in `WaitSignalSubmitted`, the one worker in `WaitTurn`). That is a phase 2 limit too (W = 1
on 3 CPUs in graph mode), now kept off by the floor.

### Re-enqueued tasks go first

With plain FIFO the guest census lost updates (145 a second against phase 2's 167-171) and most of the waiting was on
TES::CellAnimations (3.5 s over 11k rounds), the list with sync points: its post-sync tasks queued behind other lists' long
tasks, where a JobThread interleaves all its lists at entry granularity. With re-enqueues pushed to the front, guest went back to
169/166/171 and CellAnimations' blocked time halved.

### Task count by entries

`min(usedThreads, entries, K)`: small lists no longer wake six threads to find nothing. Sign-offs fell from 297,932 to 21,448
in d3d11 quick (step one counted six wakes per list however small) and TES::CellAnimations' stalls from about 690 a round to 6:
step one's inference holds, those were the helping JobThread spinning through RJI.

## Census: before and after

Before: phase 2's final census runs (sched-p2.md, the same configs, /O2). After: this branch's final build (merged with
org_integration ada6e175f, phase 4 included), except guest and 6 CPUs (the build before the merge and the two-thread minimum;
neither changes those sets' sizes). All quiet (`cpu_load` 0 s saturated). Values are still / turn / walk or their range. Pool
cores: phase 2 = oneTBB workers + JobThreads; after = oneTBB workers + host threads.

| Set | Phase | updates/s | I-1 p95 | over % | main ready % | render % | submit % | pool cores (threads) |
|---|---|---|---|---|---|---|---|---|
| uncapped 16 | p2 | 280 / 271 / 339 | 25-26 | 17-22 | 0.4-2.9 | 0.0-0.6 | 0.0-0.6 | 2.8 (14) + 2.4 (8) |
| uncapped 16 | p3b | 289 / 269 / 357 | 22-25 | 10-17 | 0.4-0.8 | 0.0 | 0.0 | 2.0 (8) + 2.2 (6) |
| uncapped 6 | p2 | 213 / 213 / 294 | 18 | 71-79 | 1.4-3.6 | 0.0-0.4 | 0.0-0.3 | 1.1 (4) + 1.6 (8) |
| uncapped 6 | p3b | 212 / 210 / 280 | 13 | 31-38 | 0.0-0.4 | 0.0-0.7 | 0.8-0.9 | 0.9 (2) + 1.1 (2) |
| uncapped 4 | p2 | 203 / 187 / 242 | 15-16 | 91-93 | 2.6-3.7 | 0.0-0.8 | 1.2-2.9 | 0.6 (2) + 1.2 (8) |
| uncapped 4 | p3b | 214 / 191 / 247 | 12 | 79-84 | 0.7-1.7 | 0.0-0.9 | 0.8-2.6 | 0.7 (2) + 1.0 (2) |
| cap 60, 4 CPUs | p2 | 60 | 14 | 51 | 6.2-8.6 | 0.1-0.5 | 1.8-2.4 | 0.5 (2) + 0.6 (8) |
| cap 60, 4 CPUs | p3b | 60 | 10-11 | 43-47 | 0.3-0.8 | 0.1-0.4 | 1.1-2.9 | 0.5 (2) + 0.5 (2) |
| guest | p2 | 170 / 167 / 171 | 18-20 | 8-12 | 0.6-1.5 | - | 0.7-1.2 | 2.0 (14) + 1.5 (8) |
| guest | p3b | 169 / 166 / 171 | 18-19 | 7-9 | 0.2-0.5 | - | 0.3-0.6 | 1.5 (8) + 1.5 (6) |
| d3d11 | p2 | 46 / 44 / 50 | 7-8 | 0.9-1.5 | 0.0-0.1 | - | - | 0 + 1.1 (8) |
| d3d11 | p3b | 46 / 45 / 50 | 7-8 | 1.0-1.3 | 0.0-0.4 | - | - | 0 + 1.1 (6) |

The main thread waits much less for a CPU everywhere: it is above normal and no longer spins. Over-subscription fell in every
set: no 8 JobThreads beside the pool, and no spinning helpers. Updates are the same or better, except the 6-CPU walk (280
against 294). I-1 still fails its limits. What is left at 16 CPUs is mostly CBPC's 18 threads (1.2 cores, the most ready time
of any group), the driver, and the oneTBB workers' search (phase 2's open item).

## Stall probe: WaitForJobTask and WaitForFrameJobs (ms, mean / p99 per update)

| Set | Phase | WaitForJobTask #1 | WaitForJobTask #2 | WaitForFrameJobs | update ms |
|---|---|---|---|---|---|
| uncapped 16, still | p2 | 0.00 / 0.00 | 0.00 / 0.19 | 1.53 / 2.12 | 3.57 |
| uncapped 16, still | p3b | 0.00 / 0.00 | 0.00 / 0.17 | 1.47 / 2.02 | 3.45 |
| uncapped 16, walk | p2 | 0.00 / 0.00 | 0.03 / 0.27 | 1.21 / 3.10 | 2.95 |
| uncapped 16, walk | p3b | 0.00 / 0.00 | 0.03 / 0.21 | 1.16 / 2.76 | 2.79 |
| uncapped 6, still | p2 | 0.00 / 0.14 | 0.00 / 0.16 | 2.19 / 4.21 | 4.69 |
| uncapped 6, still | p3b | 0.04 / 0.24 | 0.00 / 0.10 | 2.42 / 3.94 | 4.71 |
| uncapped 4, still | p2 | 0.02 / 0.17 | 0.00 / 0.16 | 2.34 / 4.54 | 4.93 |
| uncapped 4, still | p3b | 0.04 / 0.29 | 0.00 / 0.13 | 2.54 / 3.81 | 4.68 |
| uncapped 4, walk | p2 | 0.01 / 0.19 | 0.05 / 0.51 | 1.93 / 7.33 | 4.12 |
| uncapped 4, walk | p3b | 0.02 / 0.28 | 0.05 / 0.45 | 2.15 / 7.24 | 4.05 |
| cap 60 4 CPUs, walk | p2 | 0.02 / 0.49 | 0.12 / 1.69 | 0.52 / 10.71 | 16.73 |
| cap 60 4 CPUs, walk | p3b | 0.06 / 0.63 | 0.15 / 2.37 | 0.50 / 6.13 | 16.68 |
| guest, still | p2 | 0.00 / 0.00 | 0.00 / 0.15 | 0.16 / 0.46 | 5.87 |
| guest, still | p3b | 0.00 / 0.00 | 0.00 / 0.14 | 0.18 / 0.42 | 5.91 |
| d3d11, still | p2 | 0.00 / 0.00 | 15.51 / 19.07 | 0.30 / 0.55 | 21.76 |
| d3d11, still | p3b | 0.00 / 0.00 | 15.37 / 19.00 | 0.29 / 0.56 | 21.67 |

At 4 and 6 CPUs WaitForFrameJobs' mean rises by up to 0.2 ms (two host threads where there were eight JobThreads). Its tail
falls and the update is no slower. d3d11's WaitForJobTask #2 is the render wait, the same before and after.

## Runs

AE 1.6.1170, /O2, stage `sched-p3b`, every run with the census. "Matched" means every round matched the engine's bookkeeping and
every frame-job check was equal. No run had a mismatch, a stale state that ran, a re-enqueue past its bound or a JobThread RJI.

| Config | Label (sched-p3b-...) | Result | Rounds | Jobs | Frame-job checks |
|---|---|---|---|---|---|
| d3d11+quick (oneTBB arena build) | d3d11-quick | passed | 2,736 | 807,323 | - |
| native-vulkan, guest, native-d3d12 quick (arena build) | nvk-quick, guest-quick, d3d12-quick | **crashed** (TES's per-thread queues, above) | | | |
| native-vulkan+quick (diagnostic build) | nvk-diag | crashed; capacity 10 logged | | | |
| the four quick configs (host threads) | nvk-quick2, guest-quick2, d3d12-quick2, d3d11-quick2 | passed | 2,481-2,936 | 807k-899k | - |
| native-vulkan+stall-walk | nvk-walk (census void: CPUs busy), nvk-walk2 | passed, matched | 89,973 | 31.2M | 4,003 |
| d3d11+stall-walk | d3d11-walk, d3d11-walk2 (census void both) | passed, matched | 80,002 | 23.0M | 2,888 |
| native-vulkan+judder-walk | nvk-judder | passed, matched | 174,912 | 59.4M | 7,717 |
| native-vulkan+latency-look | nvk-look | passed, matched | 42,558 | 15.3M | 1,898 |
| native-vulkan+ragdolls, d3d11+ragdolls | nvk-ragdolls, d3d11-ragdolls | passed, matched; the shots show the ragdolls | 22,672 / 26,885 | 7.9M / 7.8M | 1,000 / 946 |
| census, first host-thread build | c-unc16, c-unc6, c-unc4, c-cap60a4, c-guest, c-d3d11 | matched; c-unc4 and c-cap60a4 **hung** (one oneTBB worker, above); c-unc6 sized for 16 CPUs (affinity race) | | up to 151M | up to 18,925 |
| guest census, re-enqueues first | c-guest2 | matched | 325,912 | 97.8M | 12,096 |
| census, re-enqueues first | c-unc16b, c-unc6b, c-unc4b (1 host thread), c-cap60a4b (1 host thread) | matched | | up to 148M | up to 18,510 |
| census, final build | c-unc16c, c-unc4c, c-cap60a4c, c-d3d11c | matched | up to 572,097 | up to 200M | up to 24,919 |
| quick, final build | f-nvk, f-guest, f-d3d12, f-d3d11 | passed | 2,506-2,909 | 807k-899k | - |

Every census run "fails" on its I-1 limits as phase 2's did, and on I-3 for `CS host worker`, which the main checkout's roles
file lacks (this branch adds it). `c-d3d11b` failed at step 8 (`no wait condition 'elapsed'`): the main checkout's sched-census
had phase 4's new wait before this branch merged it, so that run is void.

## SE 1.5.97

Step one's recipe (`CS_TEST_MO2`, `CS_TEST_LAB=D:\CSLab-SE`, `CS_TEST_DOCUMENTS`; stage `sched-p3b-se` from `CS AB p3-se` plus
the DXVK and Streamline DLLs; `game.save=SETest`, `game.mods_off=["TressFXSSE"]`; `*TerrainHelper.esp` added to the SE profile for
the runs and taken out after), final build. SE native was skipped (its known hang).

| Config | Label | Result | Lists | Rounds | Jobs + markers | Sign-offs | Tasks |
|---|---|---|---|---|---|---|---|
| d3d11+quick | sched-p3b-se-d3d11-quick | passed, matched | 25 | 2,716 | 207,406 + 2,716 | 20,420 | 12,410 |
| d3d11+stall-walk (probe on) | sched-p3b-se-d3d11-walk | passed, matched | 25 | 160,017 | 11,578,549 + 160,016 | 1,180,653 | 682,434 |

Main's init made 1 JobThread (SE made 16 before), the six host threads ran every list, and no JobThread RJI site was reached
(SE has three: Submit's, the worker loop's and ThreadProc's). Step one's quick run had 209,547 jobs and 161,402 sign-offs; the
sign-offs are now 20,420. The frame-job comparison is AE only (the stall probe's thunks).

## Decisions made by the agent (to confirm)

- **Skyrim's lists run on host threads, not in a oneTBB arena** (neither frame-critical nor dedicated). The engine keeps
  per-thread state in fixed-size tables (TES's per-thread queues: 10, AE 13238), and oneTBB workers, any of which may take any
  task, ran past it and crashed every graph mode. The host threads are scheduler-owned, named, at normal priority, FIFO.
- **The host threads come out of the worker budget**: K = clamp(W/2, 2, 6), oneTBB workers = max(2, W - K). At least two of
  each: one oneTBB worker deadlocks DCLF's frame values (4 CPUs), and one host thread lost a fifth of the updates at 4 CPUs.
- **Only host threads help in Wait; the main thread and other threads block without helping.** Today only JobThreads help,
  and some jobs take a different path on the main thread (AE 0x14018dd90). Step one's design had the main thread help; this
  reverses that.
- **Re-enqueued tasks go ahead of the queue** (`HostOrder::First`), because something waits on a list that is under way.
- **Tasks per list: min(usedThreads, entries before the end marker, K).**
- **No batch limit** for tasks: the engine's limit only interleaves the lists one JobThread holds.
- **iMaxJobThreads is set through Main's init's call to JobThread init, not by writing the Setting.** The INI cannot override
  it, and the Setting keeps its value (logged as 32).
- **A list that waits for another (Begin's second argument) is fatal**: no caller passes one on either runtime.
- **The observer runs lazily at a host thread's first Skyrim job** (a `thread_local`), not in `onThreadStart`: the scheduler may
  start before the engine's BSThread event source exists.
- **Rounds are retired before the version bump, and closers wait for joined tasks**, so tasks never touch a freed list.
- **`EngineJobs::InJob()`** keeps DCLF's release guard (a diagnostic switch) counting only CS's releases. It is a DCLF file;
  only that one condition changed.
- **The branch is merged with org_integration ada6e175f** (phase 4), for the census configs' new wait. It merged without
  conflicts; OMS `sched/p3b` merges OMS ce9bb73.

## Changes to the plan and the handoff (proposed)

- cpu-scheduling.md, "How Skyrim's jobs and CS's tasks share workers" and the arena table: Skyrim's lists do not share the
  oneTBB workers. They run on K host threads out of the budget (because of the fixed-size per-thread tables). "There is no cap
  on Skyrim's share" no longer holds: the cap is K.
- The thread inventory: `CS host worker N` (OMS, worker class) takes the JobThreads' work; one JobThread stays, blocked.

## Risks left

- **Other fixed-size per-thread tables** in the engine or in plugins. K host threads plus the main and serving threads stay
  under the JobThreads' own count, so a table sized for the engine's threads holds. A plugin that finds threads through the
  JobThread array (AE 410367) finds only the idle one; the start callback is checked, the array is not.
- **SE runs six host threads where the engine made 16 JobThreads**; tables sized from that count are larger, so this is safe.
- **Affinity in cs-test**: `threads.py` sets the affinity once the game appears. The scheduler now starts at the first job list
  (Main's init), sometimes before that, and is then sized for 16 CPUs (the first 6-CPU run had 8 workers and 6 host threads).
  Check the `[Scheduler]` line of affinity runs; a launch-time affinity in cs-test would remove the race.
- **The 4-CPU worker floor over-subscribes by one** when the host threads and the workers are all busy.
- **Wait is replaced whole**: a mod that hooks Wait's body is overwritten. Its first 10 bytes are checked, so a patch at the
  entry is fatal.
- **At process exit** host threads are killed without their stop event, as JobThreads are.

## Open items

- I-1 at 16 CPUs (10-17%): CBPC's threads and the oneTBB search (phase 2's item).
- cs-test: launch-time affinity, and the `CS host worker` roles row in the main checkout (this branch adds it).
- WaitForFrameJobs' mean at 4-6 CPUs: a third host thread there would help, at the cost of over-subscription.
