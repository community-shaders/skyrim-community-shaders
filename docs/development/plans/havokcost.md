# havokcost: the Havok step's cost, the ragdoll loop and the plugin lease (phase 4, H3)

Lead `havokcost`, branch `fix/havok-cost` (org_integration 3b07bda97), worktree `org-port-worktrees/havokcost`. Spec:
[havok-design.md](havok-design.md) section 6 H3 and section 7; input: [havokq.md](havokq.md) ("Left for H3"). Ids are Address
Library ids, SE / AE. Runs are in `C:\Modding\CS-AB\runs`, named `1201-*-havokcost-*`. Native Vulkan, decoupled lane, 16 CPUs
(Ryzen 7 9800X3D), unless noted.

## Summary

- **Multithreaded Havok works, but only after fixing an engine bug.** `iSimType:HAVOK` 4 (the engine's multithreaded step)
  crashes at the first load as shipped, with Havok's own pool too: the pool setup builds its job queue with SPU queues, which
  index 42 queues in a table of 26 (section 2.1). `CS_HAVOK_THREADS` sets the cinfo byte the engine clears, and then the
  step runs. **This patches engine data**, which the default call U-H4 has to weigh.
- **Step length** (section 2.2): in crowd-anim's standing crowd at n80 the step is 0.67-0.69 ms single-threaded, 0.61 ms
  on 2 threads and 0.64 ms on 4: the parallel part is small and rates do not move. In a fight and after `killall` (ragdolls)
  it is 1.95 ms single-threaded, **1.49 ms on 2 threads and 0.97 ms on 4** (-50%). The killall spike (10-11 ms) barely moves.
- **The ragdoll loop is not worth fanning out** (section 3). The Ragdoll animation loop (SE 40360 / AE 41373) costs 0.005-0.015
  ms in crowd-anim and about 0.04 ms in a fight and after `killall`, with spikes to 2-3 ms. Fanned out per actor it costs the
  same. The "0.75 ms" in the brief was Ragdoll post physics, which already runs per actor and whose time is mostly its wait
  for the step.
- **List 3's write-lock waits** (section 4) are writers starved by readers: `BSReadWriteLock` has no writer preference. Quiet
  CPUs: 0.46 ms of summed wait a lane step at n80 (havokq's 2 ms was with the CPUs saturated). No small safe fix exists.
- **The lease** (section 5) is built: with `CS_HAVOK_SPLIT=async` and Improved Camera loaded, the main tick and Improved
  Camera's `HUDMenu::PostDisplay` hook wait while a step runs. Checked in d3d11 river-footing: it waited twice in a run and
  the player stands on the dock at -153 as with everything off.
- Everything is behind switches, off by default. With them off, nothing installs.

## 1. Changes

| Commit | What |
|---|---|
| 78d30daf0 | `Simulation/PhysicsCost.{h,cpp}` (new): `CS_HAVOK_THREADS`, `CS_HAVOK_POOL`, `CS_HAVOK_RAGDOLL_FANOUT`, `CS_HAVOK_LEASE`, `CS_HAVOK_TIMING`. `Physics.{h,cpp}`: the step's timings install when a cost switch wants them with the split off; `StepRunning`, `InSegment`; the probes time the world lock's outermost read and write holds by caller. Switch rows |
| 144518462 | the `ragdoll-cost` config (README row) |
| 7852abf56 | the switches in `switches.json` |
| d2e6829d5 | the job queue fix, the simulation type through its setter, Havok's TLS slots read after Havok made them |
| (this round) | formatting of the changed lines; these notes |

How the pieces work:

- **`CS_HAVOK_THREADS=N`** (1-8). The simulation type setter (SE 75996 / AE 77829, from Engine::Initialize) is detoured to pass
  4, so every `bhkWorldCinfo` takes simType 3; the shared exterior world is made before kDataLoaded, so a later write is too
  late. The call of the job queue's constructor in the pool setup (SE 77496 +0xE4 / AE 79368 +0xF9) sets the cinfo's no-SPU
  byte. `stepMultithreaded` (SE 60569 / AE 61417, one psi step) is detoured: the stepping thread runs `initMtStep`, sends N-1
  host jobs (ahead of queued ones), runs `hkJobQueue::processAllJobs` as Havok's master, closes a gate and waits for the
  helpers inside it, then `finishMtStep`. A helper joins only while the gate is open, so the step never waits for a helper a
  busy host thread has not started ("late" in the tables, under 1%). A helper sets `hkThreadNumber` to its slot (1..N-1) and
  MXCSR flush-to-zero, as Havok's pool threads do, and skips when the thread lacks Havok's thread memory or timer stream.
  Host threads have both after their first Skyrim job (EngineJobs' stand-in BSThread), so decision 147's crash cannot
  happen. iNumThreads:HAVOK is set to 0, so Havok's own pool has no threads.
- **`CS_HAVOK_POOL=engine`** keeps Havok's own path (its `hkCpuJobThreadPool` with N-1 threads), with the same queue fix.
- **`CS_HAVOK_RAGDOLL_FANOUT=1`**: the loop reads only ProcessLists' handles (+0x30) and count (+0x40), so a stand-in with one
  handle runs the original for one actor. Actors are claimed from an atomic index by the job's thread and up to
  (host threads - 1) helpers, through the same gate.
- **`CS_HAVOK_LEASE`** (on by default; it does nothing without `CS_HAVOK_SPLIT=async`): when Improved Camera's DLL is loaded,
  a main-tick front callback (before the lane's Player3D, whose `UpdateThirdPerson` Improved Camera hooks) and a wrapper of
  `HUDMenu::PostDisplay` (installed only when the slot already points into Improved Camera's DLL) wait while
  `Physics::StepRunning()`. Its counters are in the segment tables.
- **`CS_HAVOK_TIMING=1`**: the `[Physics]` step tables and the ragdoll loop's timing with the split off, for baselines.

## 2. Multithreaded Havok

### 2.1 The engine bug

With `CS_HAVOK_POOL=engine` and no fix (run `e2`, 1201-204059), and with CS's helpers (`t2c`, 1201-203833), the game crashed
at the loading screen on the first multithreaded step, on the stepping thread: `hkJobQueue::processAllJobs` (AE 64231 +0x2C)
-> AE 64238 -> getNextJob AE 64259 +0x107, `movups xmm0,[rdx]` with rdx 0x1E000 (crash logs in the run folders). A dump of
the queue at the first step (`e2q`, 1201-204452) showed 20 job types and queue indices up to 42, while the queue's
`DynamicData` holds 26 queues (0x40 + 26 x 0x18 = 0x2B0 bytes, AE 64220 allocates exactly that). The pool setup AE 79368
clears the no-SPU byte (+4) that `hkJobQueueCinfo`'s constructor (AE 0x140bdba40) sets, so the queue reserves one SPU queue
per job type before the CPU ones. With the byte set the queues are 0 to 22 (log: "queues 0 to 22 (of 26)"), and every
multithreaded run since has passed. SE has the same code (SE 77496); the SE run below shows the same 0-22 layout.

### 2.2 Step length (quiet CPUs unless noted)

crowd-anim (standing NPCs), step proper (bhkWorld slot 0x32, all psi steps of a lane step), mean ms, and main iterations a
second:

| Run | Threads | n0 step / rate | n40 step / rate | n80 step / rate | n80 psi step | helper in queue |
|---|---|---|---|---|---|---|
| base-t 1201-202740 | 1 (simType 2) | 0.429 / 690 | 0.550 / 551 | 0.672 / 454 | - | - |
| mb2 1201-205230 | 1 (simType 2) | 0.459 / 670 | 0.680 / 465 | 0.691 / 425 | - | - |
| mt1 1201-205533 | 1 (simType 3, no helper) | 0.436 / 680 | 0.597 / 516 | 0.742 / 417 | 0.224 | - |
| mt2 1201-205727 | 2, cs | 0.392 / 692 | 0.493 / 550 | 0.606 / 470 | 0.180 | 0.068 |
| mt4 1201-205920 | 4, cs | 0.425 / 684 | 0.541 / 528 | 0.639 / 459 | 0.191 | 0.067 |
| me2 1201-210313 | 2, engine pool | 0.423 / 688 | 0.547 / 532 | 0.614 / 462 | 0.182 | - |
| me4 1201-210507 | 4, engine pool | 0.437 / 685 | 0.580 / 516 | 0.676 / 418 | 0.201 | - |

The multithreaded simulation costs about 10% more on one thread (mt1), and a helper finds only 0.07 ms of a 0.18 ms psi step
to do: standing characters are few large islands, and most of the step is serial. Rates are within the two baselines'
spread.

ragdoll-cost (`fight`: the guard fight with twenty bandits; `ragdoll`: ten seconds after `killall`), step mean (max) ms:

| Run | Threads | fight | ragdoll | ragdoll psi step | helper in queue |
|---|---|---|---|---|---|
| qrcb 1201-221800 | 1 | 0.512 (1.31) | 1.968 (10.98) | - | - |
| qrcb2 1201-222554 | 1 | 0.497 (1.07) | 1.936 (11.57) | - | - |
| qrct2 1201-222045 | 2, cs | 0.384 (0.67) | 1.487 (9.97) | 0.955 | 0.856 |
| qrct4 1201-222151 | 4, cs | 0.338 (0.98) | **0.974** (9.94) | 0.487 | 0.392 |

Ragdolls make many small islands, and the solver spreads them: -24% on two threads, -50% on four. An earlier block with
other processes saturating the CPUs (rcb, rct2, rct4: cl.exe x12 from another build, 27-29 s saturated) showed the same
ordering (2.78 / 2.27 / 1.66 ms). The max (the `killall` step) stays about 10 ms; it is the activation of every body at once.

### 2.3 Behaviour

Multithreaded Havok changes the solver's order (U-H4). What I saw: ragdoll shots (rcb against rct4) both show natural
ragdolls, nothing stretched or floating; their positions differ as any two fight runs do. river-footing with everything on
(threads 4, fan-out, async) lands at the same heights as off within 1 unit at every place (-166 ... -206 against -165 ...
-205; native's known slow dock sink, vis2 item 1); river-footing-frames likewise (-159 ... -177 against -158 ... -175).
lane-combat with everything on: 22 hits on the player, 34 by the player. No visible difference found; lockstep parity was
not measured (physics-parity's off/off spread is already wide, havokq 3.2).

## 3. The ragdoll loop

| Run | Scene | loop ms (max) | actors a loop | fanned out |
|---|---|---|---|---|
| base-t | crowd-anim n0 / n40 / n80 | 0.0054 / 0.0081 / 0.0112 | 60 / 100 / 140 | no |
| allca 1201-220101 | crowd-anim n80 | 0.0148 | 140 | yes (65,002 actors by helpers) |
| qrcb / qrcb2 | ragdoll-cost fight / ragdoll | 0.008 / 0.037-0.043 (2.2-2.8) | 72 / 71 | no |
| qrcf 1201-222256 | ragdoll-cost fight / ragdoll | 0.010 / 0.040 (1.5) | 72 / 70 | yes (32,382 actors by helpers) |

The loop is about 0.04 ms at its busiest; fanning it out moves nothing but the dispatch cost. Its penetration util's world
write lock (AE 78211) was never taken in these scenes (the probes, rcobs and rcfobs, show only two read sites in that
region, 1,207 uses each), so it neither serialises nor gains. The cost the brief quoted (0.75 ms at n80) is
`Job_Ragdoll_post_physics` (SE 38112 / AE 39068): it waits for the step (0,0xD) and then already runs per actor (job list 8).
Fan-out stays behind its switch; I recommend not using it.

## 4. List 3's world write-lock waits

`qcaobs` (1201-222401, observe, quiet), n80, ten seconds (600 lane steps):

| Lane jobs | uses | wait ms | held ms |
|---|---|---|---|
| reads | 737,293 | 95 | 560 (381,749 outermost holds) |
| writes | 163,359 | 273 | 50 |
| `bhkCharRigidBodyController::RotateImpl` write (0x140ed52df) | 74,400 | 144 | 7.5 |
| `bhkCharRigidBodyController::Unk_0B` write (0x140ed48cc) | 70,805 | 117 | 38 |

- **What the writes are.** `RotateImpl` takes the write lock only around `hkpRigidBody::setAngularVelocity` on the NPC's
  character body (0.1 us held). `Unk_0B` holds it across the controller's body update (gravity factor, velocity get and set,
  activation, its contact scan; 0.5 us held).
- **Why they wait.** The writes are held 50 ms in all but wait 273 ms: writers wait for readers. `BSReadWriteLock::LockForWrite`
  (AE 68234) spins with `Sleep(0)` until the count is 0, and `LockForRead` (AE 68233) admits new readers while a writer waits,
  so a writer waits until no list-3 thread holds a read (their reads hold 0.93 ms summed a lane step). With other processes
  saturating the CPUs a reader is preempted while it holds the lock and the waits grow 5x (`caobs`, 1201-211555: 1,319 ms; this
  is havokq's "2 ms a lane step").
- **Quiet cost:** 0.46 ms summed a lane step over list 3's threads, about 0.08 ms each on six host threads.
- **No small safe fix.** Writer preference (new readers wait while a writer waits) deadlocks: the lock records only the
  writer's thread, so a thread that already holds a read and reads again (nested casts) would wait behind the writer that
  waits for it. Removing the writes from the controllers (queueing the angular velocity like S1's drives) changes engine
  controller code per actor; that is design work, not a fix. Expected gain is at most the 0.46 ms summed, which the lane
  step's critical path sees only in part.

## 5. The plugin lease

- `lease-d3d11` (1201-215548, d3d11+river-footing, `CS_HAVOK_SPLIT=async`): "Improved Camera loaded; the main tick and its
  HUDMenu::PostDisplay hook wait while a step runs" (the slot pointed into its DLL, so the wrap went in). 1,881 checks, 2 waits
  (0.27 ms mean, 0.41 ms max): in d3d11 the step runs beside DrawFrame's UI now and then. The player stood at -153 at every
  place, as `off-d3d11` (1201-215631: -152, then -153): the bumper still widens the shape.
- In native the lab turns Improved Camera off (`ImprovedCameraSE` in the native configs' mods off), so the lease logs that
  nothing waits.
- With async still acting as queue (H2's stage), no step runs beside the main tick in native, so the tick wait is a no-op
  until H2 lands. It is one `MainTick::AddFirst` callback and one vtable wrap; `CS_HAVOK_LEASE=off` removes both.

## 6. Correctness runs

| Config | Switches | Run | Result |
|---|---|---|---|
| native-vulkan ragdolls | threads 4, fan-out, async (+lease) | all-ragdolls 1201-211852 | passed; shot fine (CPUs saturated by another build) |
| native-vulkan lane-combat | same | all-lane-combat 1201-212010 | passed; hits 22 on / 34 by the player; shots fine |
| native-vulkan river-footing | same | all-river-footing 1201-212851 | passed; heights as off (2.3) |
| native-vulkan river-footing-frames | same | all-river-footing-frames 1201-214727 | passed; heights as off |
| native-vulkan stall-walk | same | all-stall-walk 1201-215353 | passed |
| native-vulkan crowd-anim | same | allca 1201-220101 | passed; rates 692 / 555 / 462 |
| d3d11 river-footing | async (+lease) | lease-d3d11 | passed (5) |
| quick, four modes | everything off | qk-off 1201-221159 / 221236 / 221605 / 221649 | passed; D3D12 against its reference (2 tiles); d3d11, guest, Vulkan unreferenced, shots looked at (d3d11's is the start-up fade) |
| SE 1.5.97 native-vulkan quick | threads 4, fan-out | se-all 1201-222827 | runs: queue 0-22, 350 psi steps on 4 threads, 1,044 helpers joined, fan-out ran; the harness failed 51 tiles (bright top, dark bottom), the start-up eye adaptation pattern havokq saw on SE; the shot is the normal Riverwood scene |

Each piece also ran alone in the measurement runs (mt*, me*, qrct*, qrcf). The changed .cpp files (`Physics.cpp`,
`PhysicsCost.cpp`, `SwitchRegistry.cpp`) compile as their own objects in this build (none is in a unity batch).

## 7. What is left

- **U-H4 (user):** whether multithreaded Havok may be a default. It needs the engine-data patch (2.1) and changes solver
  order; it pays only where there are many islands (ragdolls, clutter): -0.5 to -1 ms a lane step after a fight, nothing in a
  standing crowd. Recommendation: keep it a switch; if wanted, 4 threads with the cs pool.
- **H2:** the lease's tick wait becomes real once `async` overlaps the step; `Physics::StepRunning()` is its test.
- **List 3's lock:** the writer starvation is a design item (queue the controllers' angular velocity writes into the input
  set, or give the world lock a writer-preferring variant that tracks per-thread reads). Gain at most 0.46 ms summed a lane
  step on quiet CPUs, more under CPU pressure.
- **Ragdoll post physics** (0.8 ms at n80) is mostly waiting for the step; the step's own length is what shortens it.

## Runs

AE stage `havokcost`, SE stage `havokcost-se` (both deleted). Measurement: base-t 1201-202740, t2 1201-203058 (simType not
set), t2b 1201-203621 / t2c 1201-203833 / e2 1201-204059 (crashes, 2.1), e2q 1201-204432 (queue dump), t2d 1201-204924, mb2,
mt1, mt2, mt4, me2, me4 (1201-205230 to 210507); rcb, rct2, rct4, rcf, rcobs, rcfobs, caobs (1201-210821 to 211555, CPUs
saturated by another build); qrcb, qrct2, qrct4, qrcf, qcaobs, qrcb2 (1201-221800 to 222554, quiet). Correctness: section 6,
plus off-rf 1201-220703, off-rff 1201-221059 (native off baselines). RE notes: `D:\Dev\engine-re-havokcost`, branch
`re/havokcost` (physics-movement 4.2, 4.5).

## Decisions

- The multithreaded step's helpers are host jobs behind a gate the step closes, never waited for unless started.
- The lease is on by default but acts only under `async` with Improved Camera loaded; `off` removes it.
- Fan-out is kept behind its switch, not recommended (no gain).
- List 3's lock: characterised, not changed.

## Proposed decision-log line

(next). **havokcost: H3, the step's cost and the lease** ([havokcost.md](havokcost.md)). The engine's multithreaded Havok
path (`iSimType` 4) crashes as shipped (its job queue indexes 42 queues in a table of 26); `CS_HAVOK_THREADS=N` fixes the queue
cinfo and runs the step's helpers as host jobs: the step after `killall` 1.95 -> 0.97 ms on 4 threads, no change in a standing
crowd. The ragdoll loop is 0.04 ms at most, so its fan-out (`CS_HAVOK_RAGDOLL_FANOUT`) gains nothing. List 3's write-lock waits
are readers starving writers (0.46 ms summed a lane step quiet), with no small safe fix. `CS_HAVOK_LEASE` waits at the main
tick and Improved Camera's PostDisplay hook while a step runs under `async`. All off by default; multithreaded Havok as a
default is U-H4.
