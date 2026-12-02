# havokasync: the asynchronous Havok step (phase 4, H2)

Lead `havokasync`, branch `fix/havok-async` (org_integration 0f102e992), worktree `org-port-worktrees/havokasync`. Spec:
[havok-design.md](havok-design.md) section 6 H2, with sections 2, 5 and 7; inputs [havokq.md](havokq.md) (H1) and
[havokcost.md](havokcost.md) (H3). Ids are Address Library ids, SE / AE; addresses are AE image addresses. Runs are in
`C:\Modding\CS-AB\runs`, named `1202-*-havokasync-*`. Native Vulkan, decoupled lane, 16 CPUs (Ryzen 7 9800X3D), unless noted.

## Summary

- **`CS_HAVOK_SPLIT=async` is built** and off by default. In a decoupled overlapped lane step, list 4 from Cell animations on
  runs in the overlapped tail: the Havok step, Ragdoll post physics, Reset low list helper and Low messages. The lane pass waits
  only for list 4's rows before Cell animations. VM render-safe, IO, the collision damage drain and the player's Ragdoll post
  physics run at the join. The TexcoordOffset flip is owed at the join. Below 8 CPUs, outside native, in lockstep, and while an
  unchecked Havok plugin is loaded (U-H3), async acts as queue.
- **The main tick's lock is off the tick, and so is every other main-thread world use** (section 2.2). The main thread's player
  phase and its main tick never run beside the step proper. The step waits for them (0.05 ms a time). When they find it
  running, they wait for it. The step starts after the next player phase has ended, while the main thread sleeps in the
  update-rate cap, or 0.5 ms after a tick with no player phase. It then runs beside the middle of a main pass, where the main
  thread does not use the world. With probes, the main thread's world locks beside a step went from 1,100-2,300 a segment to 0.
- **Section 5's gate passes on main-thread waits; the rate does not improve** (section 3). Front and tick waits are 0.0000-0.0007
  ms a main-only pass at n0/n40/n80, against the gate's 0.1 ms. Main iterations a second on 16 quiet CPUs: async 699 / 538 / 458
  (four runs), off 686 / 526 / 465 (three runs), within the run-to-run spread. The lane pass loses 1.0 ms at n80 (3.9 to 2.8-3.0
  ms). Main-only passes gain 0.05-0.1 ms (1.37-1.45 to 1.46-1.57 ms), mostly CPU time: the tail now runs about 6.4 ms after its
  release instead of 2.5, beside the main thread. Its gated writers (the read-window stopgap) wait for twice as many windows. On
  4 CPUs async acts as queue by rule (380 / 238 / 166 against off's 392 / 241 / 172).
- **Correctness** (section 4): with async on and off, these pass: ragdolls, lane-combat, river-footing, river-footing-frames,
  havok-paths, crowd-anim, stall-walk, and quick in d3d11, guest, native Vulkan and native D3D12. Footing heights match within 1
  unit. SE 1.5.97 native-vulkan quick passes. U-H3 turned async off on SE: the SE profile loads Precision and TDM. A second run with
  the block list cleared ran 104 steps in the tail. One async crowd-anim run crashed in a navmesh path build (section 6). The same
  function shows in crash logs from three earlier runs with the split off. It did not repeat in 8 later async crowd-anim runs.
- **Contact paths** (section 4.2): only `FOCollisionListener` runs game code on the step's thread. The player's water callback
  runs on the movement jobs, as for NPCs, swimming included. Telekinesis contacts did not occur (the spell grabbed nothing). The
  collision damage drain moved to the join (U-H1).

## 1. Changes

| Commit | What |
|---|---|
| 44e217aa3 | `Simulation/Physics.{h,cpp}`, `Lane.{h,cpp}`: the async step (section 2), `GrassCollision.cpp` (the player's bodies kept beside a step), switch rows |
| cd85ef41e | `havok-paths` config: swim, Telekinesis, Firebolts into clutter, a test mark each |
| 31876e591 | the step also starts 0.5 ms after a tick with no player phase (a lane pass next, or a capped rate) |
| cabad2657, e95b5a09e | the tick's proxy-position cache, tried and removed: the hold moved to the step proper instead (section 2.2) |
| 9b36bda06, 53564f14c | switches.json regenerated (`cs.havok_async_gate`, `cs.havok_async_block`) |
| 28aa3a003 | the step's exclusion before it marks itself stepping; stacks of main-thread locks beside a step (probes) |
| 2351298fc | `StallProbe`: the controller column is not read beside a step |
| 340910647, reverted in 96bd915e7 | a hold from Main::Update's entry, reverted (section 2.2) |
| 9f86d49b7, 09a361cd6 | the update-rate cap's wait marks the main thread idle: the step starts there |
| 1a0578ec2 | the head jobs (Garbage, Ref movement, Havok reset) run at the first main-thread point after list 4: the lane pass's own wait, a pass's entry, a tick, or a join |
| (this round) | these notes |

## 2. How it works

### 2.1 The tail

| List 4 row | `off` / `queue` (rw-b5c) | `async` |
|---|---|---|
| Quest for events, UI, Process lists, low list helpers, Script clear, Wait For Shadow Culling | lane pass | lane pass; reaching Cell animations releases the lane pass's wait (`Lane::Tail::CellAnimations`) |
| Cell animations (SE 38111 / AE 39067): the step, managed nodes, controllers | lane pass | tail, a gated writer whose span lets go during the step proper |
| Ragdoll post physics (job SE 38112 / AE 39068, per actor SE 40431 / AE 41447) | lane pass | tail, each actor a gated writer; the player's call at the join |
| Reset low list helper, Low messages | lane pass | tail |
| VM render-safe (SE 38117 / AE 39073), IO (SE 38128 / AE 39084) | lane pass | the join, as the job threads would run them |
| List 4's end, then Garbage, Ref movement, Havok reset | main thread in the lane pass's wait | main thread at its first point after list 4's end: the lane pass's wait, Main::Update's entry, a tick, or the join |
| Collision damage drain (SE 25298 / AE 25818, end of the TES cell update) | Cell animations' thread | the join (main thread) |

- **Time.** The step reads its time globals (AE 0x14202c688 x4, 0x14202c690 x6, one an `addss`; SE 0x141e083a8 x4,
  0x141e083b0 x5). Cell animations reads `QFrameAnimTime`. Main-only passes rewrite both, so these reads go through the lane's caves
  to the lane step's copies on non-main threads. The keyframed drive's cave (AE 78100) is patched too. The step therefore takes no
  `RestoreStepTime` write, which would change the globals under the main thread's player phase. A count that differs turns async
  off, not the tail.
- **TexcoordOffset.** The controllers write `current ^ 1` beside main passes. Main::Update flips the index at SE +0x210 / AE
  +0x227 (`xor dword [rip+d], 1`, under the unpaused test), before the lane's undo at +0x29A, which left a window where a
  controller wrote the drawn buffer. Under async CS NOPs the xor (bytes checked) and flips at a pass's start: every pass in
  lockstep, and once after a join that owes it when decoupled.
- **The stopgap.** Cell animations and each actor's Ragdoll post physics are `WriterScope` writers under the read window, as
  rw-b5c's tail writers are. This is a stopgap until the publication's `free` (snapsim section 7). The step proper leaves the span
  (`Lane::StepProperBegins/Ends`), since it writes only Havok state, which CS's capture does not read live (section 2.3).

### 2.2 The main thread and the step

One word in `Physics.cpp` holds who uses the world:

- the main thread's player phase, from `Main::UpdatePlayer` to the end of its movement and animation (`FrontBegin/End`);
- the main tick (Player3D, the equip queue);
- a short read (`QuietBegin/End`);
- a join that waits for the tail;
- the update-rate cap's sleep (idle);
- the tail's step proper with its input set.

Rules:

- The step proper waits while a player phase, tick or read runs, unless a join waits.
- A player phase or tick that finds the step running waits for its end.
- The Cell animations job holds the step until one of these holds:
  - a player phase has ended after the release;
  - the main thread sleeps in the update-rate cap;
  - 0.5 ms passed after a tick with no player phase;
  - a join waits.

  `CS_HAVOK_ASYNC_GATE=now` drops this hold.

How it got there, all crowd-anim n80:

| Build | Player phase waits / pass | Tick waits / pass | Main-thread world locks beside a step (probes) |
|---|---|---|---|
| hold from the gate to the step's end, tick waits (ca-async) | 0 | 0.114 ms (580 of 600 steps) | - |
| tick reads the proxy from a cache (ca-tickp) | 0 | 0 | 95 (73 ms): Main::Update's remove flush, StallProbe |
| hold on the step proper only (ca-a2p) | 0.0004 ms | 0.0016 ms | 78 (73 ms): `0x140e891c1` from Main::Update +0xAB, `0x140ed1e7b` from StallProbe |
| plus the StallProbe fix and a hold from Main::Update's entry (ca-a4p, CPUs saturated) | 0.07-0.19 ms | 0.002-0.012 ms | 0 |
| entry hold reverted, quiet CPUs (r-a1..r-a3) | 0-0.0000 ms (0-1 waits) | 0.0001-0.0007 ms (1-4 waits) | - (probes off) |

- **havokq's first lock** (`bhkCharProxyController::Unk_09`, vtable slot 9, 0x140ed1e7b) is Player3D's read of the player's
  proxy position, plus CS's ground hold (decision 340). The step usually starts later than the tick: the gate's hold covers
  Cell animations' work before the step. With the hold on the step proper only, the tick met a running step 11-24 times in
  600 steps.
- **Main::Update +0xAB** (0x140645f4b, `FUN_140e89130`) flushes the world's queued removes under the world's write lock, before
  the player phase (stack: CS's and HDT-SMP's Main::Update hooks). It is correct beside a step: the engine's lock serialises it.
  It has work only now and then (1-6 a segment). Holding the step off from the entry instead made the next pass wait in 588 of 600
  steps (0.09 ms a pass), so that hold was reverted.
- **StallProbe** (timing runs) read the controller's position at the capture and the update end, under the lock. It now skips
  the read beside a step.

### 2.3 CS's Havok readers

| Reader | Under async |
|---|---|
| Grass Collision, the player's bodies (off: live at every capture) | read in a quiet scope; beside a step the last capture's bodies, under the position now. Read mode takes the player's record (Player3D, not beside a step) |
| Grass Collision, NPC bodies | read once a lane step, at the first capture after the join; no step runs then (the next starts after a later player phase) |
| Lightning's ground pick, the editor's LightPicker | `GameThread::Run`, an idle tick callback: idle callbacks run only at ticks with no tail, so never beside a step. Already the design's deferred query |
| StallProbe's controller column | skipped beside a step |
| PoseBack's probe | at the sync point (the join) |

## 3. The measure

crowd-anim, native Vulkan, 16 CPUs, quiet (`r-*` back to back, plus the last pair). Main iterations a second, the lane pass
and the main-only pass (ms), from the `[Lane] window` line 6-16 s after each mark:

| Run | n0 | n40 | n80 | lane pass n80 (frame-job wait) | main-only pass n80 (CPU) |
|---|---|---|---|---|---|
| async r-a1 | 682 | 540 | 481 | 2.71 (0.56) | 1.46 (1.27) |
| async r-a2 | 710 | 554 | 465 | 2.83 (0.59) | 1.49 (1.28) |
| async r-a3 | 707 | 515 | 441 | 2.96 (0.72) | 1.57 (1.34) |
| async (last pair) | 697 | 544 | 445 | 2.98 (0.64) | 1.53 (1.31) |
| off r-o1 | 641 | 510 | 481 | 3.88 (1.73) | 1.37 (1.23) |
| off r-o2 | 693 | 534 | 458 | 3.91 (1.75) | 1.45 (1.31) |
| off (last pair) | 724 | 534 | 456 | 3.98 (1.74) | 1.44 (1.30) |
| 4 CPUs async (c4-a) | 381 | 238 | 166 | 10.25 | 2.79 |
| 4 CPUs off (c4-o) | 392 | 241 | 172 | 9.92 | 2.75 |

Async at n80, per segment: 600 steps in the tail; the step's start held 0.66-0.70 ms for a player phase to end; the step waited
for a player phase or tick 486-588 times (0.05 ms mean). Read windows 29,700 against 13,100 in `off`, with about the same total
wait (1.9 s against 2.0 s a run). The tail ran 6.4 ms after its release (2.5 ms in `off`).

Earlier runs (ca-async, ca-tick, a2, a4) were on builds before the final one, or with other processes saturating the CPUs (a4,
a3p, ca-now: cl.exe, ninja from other builds). They are not in the table.

**What the gain was meant to be and why it is not there.** havok-design expected +10-15% at n80 from removing the list-4 wait
(1.9 ms a lane step). The wait does go: the lane pass's frame-job wait drops from 1.74 to 0.6 ms. But the main-only passes beside
the tail lose about as much, through:

- CPU shared with a tail that is 2.5 times longer;
- the tail's own gated writers waiting for read windows;
- six main-only passes for each lane step at n80, which multiplies a small per-pass cost.

Removing the read window (snapsim's `free`) is the condition for the gain.

## 4. Correctness

### 4.1 Configs

All native Vulkan unless noted, async and off back to back; all passed.

| Config | async | off | Judged by |
|---|---|---|---|
| ragdolls | ragdolls-async | ragdolls-off | shots: guards ragdolled on the road |
| lane-combat | lane-combat-async | lane-combat-off | hits 20 on / 35 by the player (off 16 / 0: the known Firebolt miss); shots of the fight and the ragdolls normal |
| river-footing | river-footing-async | river-footing-off | heights -166 ... -207 against -166 ... -206 (native's known slow dock sink) |
| river-footing-frames | river-footing-frames-async | river-footing-frames-off | the same sequence: settled -182 / -183, -150, falling 2 frames, landed -153, -159 ... -176 |
| havok-paths (new) | havok-paths-async, hp2-async, hp3-async | havok-paths-off (observe) | section 4.2; shots normal |
| stall-walk | native-vulkan-stall-walk-async | -off | passed; 672 steps in the tail, start held 10 times |
| crowd-anim | r-a1..3, last pair | r-o1..2, last pair | section 3 |
| quick, d3d11 / guest / native Vulkan / native D3D12 | *-quick-async | *-quick-off | passed; d3d11 and guest run no tail (not native: async acts as queue); D3D12 ran 114 steps in the tail; shots looked at |
| SE 1.5.97 native-vulkan quick | se-async (U-H3: Precision, TDM loaded: queue), se-async-nb (`cs.havok_async_block=none`: 104 steps in the tail) | - | passed; the normal Riverwood shot; all 10 async read sites and the flip bytes match on SE |

Lockstep parity (physics-parity): async in lockstep is queue, which havokq measured against the off/off spread. Not re-run.

### 4.2 The contact paths (havok-paths, probes)

| Segment | FOCollisionListener contacts | water (player) | water (NPC) | collision damage drain |
|---|---|---|---|---|
| swim, async | step 405 | tail (movement jobs) 236 | tail 1,431 | main thread at the join, 477 |
| swim, observe | step 666 | lane job 233 | lane job 1,413 | lane job (Cell animations' thread) 471 |
| telekinesis | step 224 / 419 | 0 | 1,122 | join / lane job |
| impacts | step 342 / 365 | 0 | 1,797 | join / lane job |

- The player's water callback (`PlayerCharacter::ProcessInWater`, slot 0x9C) ran during the swim. It runs on the movement jobs,
  not on the step's thread, so it needs no journal. Under async the movement jobs are list 3, which is in the lane pass; the
  probe's "tail" class means only that a tail was outstanding.
- Telekinesis: `bhkTelekinesisListener::ContactPointCallback` never ran. The cast held the spell, but nothing was grabbed (the
  apples fell where the crosshair did not reach). Not exercised; the design's journal for it is not built.
- Traps: not exercised (no trap in the lab's scenes). `TESTrapListener` is not journaled.
- `FOCollisionListener` runs on the step's thread only. Its damage array drains at the join under async. Its impact queue is
  consumed lane-class, after the join.

## 5. What is left

- **The rate.** Within noise of `off` (section 3). The lane pass shortens, but the tail now runs about 6 ms after its release (2.5 ms in `off`). Its gated
  writers wait for read windows (twice as many windows), and its threads share cores with the main thread. Removing the read
  window (snapsim's `free`) is what would let async pay off; until then async is not worth a default.
- **U-H1** (contact events at the join): only the collision damage drain moved. No player-facing callback runs on the step's
  thread in the lab's scenes. Telekinesis and traps were not exercised.
- **U-H3**: async acts as queue while `Precision.dll`, `activeragdoll.dll` (PLANCK), `SmoothCam.dll` or
  `TrueDirectionalMovement.dll` is loaded (`CS_HAVOK_ASYNC_BLOCK` replaces the list). The list is unchecked against the plugins'
  real DLL names, apart from PLANCK's.
- Unlocked main-thread reads beside a step that S0's watch named: the player's body accessors in the tick (now never beside the
  step proper) and the proxy phantom in the player phase (never beside it). The watch was not re-run under async.
- The pathing crash in `q-a2` (section 6) is pre-existing.

## 6. Crashes

- `1202-025106-havokasync-native-vulkan-crowd-anim-q-a2` (async): an access violation 5 frames after world-ready on a pathing
  tasklet thread: `jmp [rax]` with rax 0 at SkyrimSE+0x119A670 (AE 90350 +0x20), in a navmesh path build (`PathingTaskData`,
  `BSPathBuilder`). The same function appears in the crash logs of `1125-165824-p2-shadow-guest-quick-p2-shadow-after1`,
  `1127-070619-s7-thread-...-window-resize-stress-taa` and `1128-175736-rel-stall-guest-stall-walk-rel-stall-guest-c1`, all with
  the Havok split off. Not chased: it did not repeat in the 8 async crowd-anim runs after it.

## Runs

Stage `havokasync` (AE) and `havokasync-se` (SE, D:\CSLab-SE), both deleted at the end. AE runs 1202-013011 to 1202-033207:
warm-async, ca-async, ca-off, ca-now (saturated), ca-tick, ca-tickp, ca-a2, ca-off2, ca-a2p, ca-a3p, ca-a4 / ca-off4 / ca-a4p
(saturated), ragdolls-*, lane-combat-*, river-footing-*, river-footing-frames-*, havok-paths-*, hp2-async, hp3-async, q-a1, q-o1,
q-a2 (crash), q-o2, c4-a, c4-o, r-a1, r-o1, r-a2, r-o2, r-a3, native-vulkan-stall-walk-*, {d3d11,guest,native-vulkan,native-d3d12}-quick-*,
native-vulkan-crowd-anim-*; list-switches sw, sw2. SE: 1202-031433 se-async, se-async-nb.

## Decisions

- The step proper, not Cell animations, holds the main thread off; the main thread's player phase and tick hold the step off.
- Main::Update's entry flush is left to the engine's lock.
- The read-window stopgap gates Cell animations (minus the step proper) and each actor's Ragdoll post physics.
- The player's Ragdoll post physics, the damage drain, VM render-safe and IO run at the join.
- These hooks are lane scheduling hooks in Lane.cpp's tail section, not SWF hook families (main, 2026-12-02).

## Proposed decision-log line

(next). **havokasync: H2, the asynchronous Havok step** ([havokasync.md](havokasync.md)). `CS_HAVOK_SPLIT=async`
(off by default):

- In a decoupled overlapped native lane step, list 4 from Cell animations on runs in the tail. The lane pass waits only for list
  4's earlier rows. VM render-safe, IO, the damage drain and the player's Ragdoll post physics run at the join. The head jobs run
  at the first main-thread point after list 4. The TexcoordOffset flip is owed at the join.
- The step and Cell animations read the lane step's time through the lane's caves.
- The main thread's player phase and tick never run beside the step proper. The step starts after a player phase, during the
  update-rate cap's sleep, or at a join.
- Main-thread waits are under 0.001 ms a pass, and main-thread world locks beside a step are 0 (probes).
- crowd-anim rates are within noise of off: the lane pass loses 1 ms at n80, but the main-only passes beside a 2.5 times longer
  gated tail lose about as much. The read-window stopgap gates Cell animations and Ragdoll post physics; the gain waits for
  snapsim's `free`.
- Below 8 CPUs, in d3d11 and guest, and with Precision, PLANCK, SmoothCam or TDM loaded (U-H3), async acts as queue.
- Configs pass in four modes and SE. U-H1: only the damage drain moved; no player callback runs on the step's thread.
