# havokq: Havok observe probes and the per-step input set (phase 4, H1)

Leads `havokq` (cut off by the PC reset at 12:48, 2026-12-01) and `havokq2` (its continuation), branch `fix/havok-queue`
(org_integration 47f8e40c1), worktree `org-port-worktrees/havokq`. Spec: [havok-design.md](havok-design.md) section 6, H1
(stages S0 and S1). Ids are Address Library ids, SE / AE; addresses are AE image addresses (named in the Ghidra AE program).
Runs are in `C:\Modding\CS-AB\runs`, named `1201-*havokq*`.

## Summary

- **S0 (`CS_HAVOK_SPLIT=observe`)** and **S1 (`queue`)** are in `src/Simulation/Physics.{h,cpp}`. `off` (the default) hooks
  nothing; only the `physics.bodies` test command is registered.
- **S0's answers** (2.5): the running world is single-threaded continuous (simType 2); only `FOCollisionListener` runs game code
  on the step's thread (water callbacks run on the movement jobs); the collision damage array is drained on the Cell animations
  job's thread right after the step; the step's 1.5x slowdown is CPU sharing, not the tail's setters (no step ever had a tail
  beside it); the main thread reads the player's controller phantom and body without the world lock every pass.
- **Two findings that change H2's plan:** (1) the main thread's first world lock after a lane release comes 3 us later, in the
  main tick (the player proxy's `Unk_09`), so an asynchronous step would wait almost the whole step on every lane release: 0.13 /
  0.32 / 0.51 ms a main-only pass at n0 / n40 / n80, against the gate's 0.1 ms; (2) in decoupled native with SSE Display Tweaks,
  `off` loses 20-25% of physics time to the psi-step cap; `queue` takes the lane step's whole time.
- **S1:** `queue` passes every listed config in native Vulkan, quick in four modes and SE quick (judged by eye); rates are
  within noise; lockstep parity is within the run-to-run spread, but exact parity cannot be shown because `off` against `off`
  is not exact either (3.2).

## 1. Changes

| Commit | What |
|---|---|
| 7501fecd5 | `Simulation/Physics.{h,cpp}`: the switch, S0's probes (the step and its parts, psi steps, the world lock's users by thread class and caller, keyframed drives, body setters, contact and water callbacks, the damage drain, the predicted split-step waits, the data-breakpoint watch), S1's input set for SE 76268 / AE 78100 applied on the stepping thread at the next step's start, and the lane step's time inputs put back there; `Lane.cpp` skips the 78100 step-time cave with `queue` on and hands the step time over (its time section only) |
| b24b31ecd | `physics-parity` config; `cs.havok_split`, `cs.havok_probes`, `cs.havok_watch` in the switch registry |
| f5a66f967 | thread names for the "other" class; CS host and task workers count as lane jobs; the first main-thread lock after any lane release |
| 2fdcd8de9 | `queue`: a decoupled lane step takes its whole time in the same number of psi steps (the cap is raised, up to 1/30 s a psi step) |
| 9a718ea12 | the input set's counters count only inside a segment |
| (this round) | `physics.bodies` is registered with the switch off too, so `physics-parity` can run `off`; these notes; physics-movement.md 4.6 and 9.1 |

The input set holds only keyframed drives and the step time. Hard sets (`SetPositionAndRotation`, the velocity setters) are
counted, not queued: S0 found none beside a step outside loads (2.3), so queuing them buys nothing in S1.

## 2. S0's tables

Config `native-vulkan+crowd-anim`, `observe`, run `1201-122502-...-obs-crowd3` (build 9a718ea12). Ten seconds after each mark.
Other processes saturated the CPUs during this run (cl.exe); its times are about 1.7x the quiet runs' (2.1), the counts are not
affected.

### 2.1 The step and its parts

| | n0 | n40 | n80 |
|---|---|---|---|
| main passes / main-only passes | 3854 / 3254 | 2442 / 1842 | 1892 / 1292 |
| lane steps (a second) | 600 (60) | 600 (60) | 600 (60) |
| step proper (vtbl 0x32), mean / max ms | 0.698 / 1.60 | 0.971 / 1.30 | 1.108 / 1.64 |
| Cell animations job ms (step, sky cell, managed nodes) | 1.773 | 2.084 | 2.241 |
| Ragdoll post physics ms | 0.780 | 1.126 | 1.344 |
| psi steps a step (`hkpWorld::stepDeltaTime` SE 60562 / AE 61410) | 3.00 | 2.99 | 2.89 |
| steps with a tail beside | 0 | 0 | 0 |
| lane time / time the steps advanced (s) | 10.0 / 7.51 | 10.0 / 7.75 | 10.0 / 8.02 |

Quiet CPUs (`ab-off2`, `ab-off3`, stall probe columns): Cell animations 0.94-0.96 / 1.12-1.13 / 1.18-1.28 ms, Ragdoll post
physics 0.56-0.57 / 0.74-0.75 / 0.85-0.93 ms; the step proper in the quiet `queue` runs 0.50 / 0.64-0.71 / 0.73-0.75 ms. The step
proper is about 55-60% of Cell animations; the rest (managed nodes, the sky cell's references) grows little with NPCs. Ragdoll
post physics grows faster than the step. For H3: at n80 the step and Ragdoll post physics are about equal; the Ragdoll animation
job (the serial drive loop) is 0.02 ms here because crowd-anim's NPCs stand (ragdolls and lane-combat are where it matters).

### 2.2 The world lock by thread class (n80)

| Class | read uses / wait ms | write uses / wait ms |
|---|---|---|
| step (nested, inside the step) | 631,914 / 16.6 | 7,200 / 0.3 |
| main front | 26,510 / 2.2 | 12,579 / 1.8 |
| main tick | 1,892 / 0.15 | 0 |
| lane job (lists 1-4) | 703,236 / 175 | 160,940 / **1,205** |
| tail (lists 5-7) | 6 / 0 | 42,791 / 66 |

No locked use ran beside a step in the steady segments (only in loads: 39 reads in the start segment). The large wait is
**lane jobs against each other**: NPC rigid-body controllers take the write lock per actor
(`bhkCharRigidBodyController::RotateImpl` 0x140ed52df: 74,400 uses, 866 ms; `Unk_0B` 0x140ed48cc: 70,805 uses, 292 ms;
`GetPositionImpl` 0x140ed4386 reads, 49 ms). That is about 2 ms of summed wait a lane step at n80 across list 3's threads: the
movement jobs serialise on the world lock. H3 input: it also bounds what fanning out the ragdoll loop can win.

The main front's users every pass: the player's proxy controller (`bhkCharProxyController::Unk_09` read 0x140ed1e7b, the
write sides 0x140ed1f75 and 0x140ed221c), foot IK (`CachedRaycastData::Func3` 0x1405432cd, 0x140543643, 0x1405436b5),
`PlayerCamera::Update`'s 78100 call 0x1408e2c4a and its casts, and the player's velocity setters (`bhkRigidBody::SetLinearVelocity`
0x140e9325f, `SetAngularVelocity` 0x140e9332f).

### 2.3 Keyframed drives, setters and the predicted split waits

| | n0 | n40 | n80 |
|---|---|---|---|
| 78100 calls: tail / main tick / main front | 675,600 / 73,226 / 5,857 | 1,138,200 / 46,398 / 4,945 | 1,600,693 / 35,948 / 3,406 |
| of those on bodies in a world (queue's set entries a step, quiet runs) | about 180 | about 165-180 | about 165-185 |
| body setters outside a drive, beside a step | 0 | 0 | 0 |
| first main-thread lock after a lane release: where, gap | main tick, 0.003 ms | main tick, 0.003 ms | main tick, 0.003 ms |
| predicted split-step wait a main-only pass | 0.128 ms | 0.316 ms | 0.513 ms |
| waits <1 ms / 1-2 ms | 597 / 3 | 399 / 201 | 51 / 549 |

The 78100 calls come almost all from `bhkCollisionObject::Unk_2C` 0x140e97630 (slot 0x2C, the world pass); about 99% are on
bodies with no world (NPC bone bodies outside the simulation), which the input set passes straight through.

The first lock after a lane release is `bhkCharProxyController::Unk_09` (read, 0x140ed1e7b) from the **main tick**, once a
pass. Under S2 that read would wait nearly the whole step on every lane release, so the gate (0.1 ms a main-only pass) cannot
pass until it leaves the tick (published controller state) or is made unnecessary there. Naming its caller in the tick
(Player3D or CS's Grass Collision via `ActorUtils.cpp`) is H2's first item.

Body setters beside a step happen only in loads, from unnamed loader threads ("other" class): `bhkCollisionObject::Unk_2C`'s
`SetPositionAndRotation` 0x140e97738 (up to 81 beside a step in a load), `bhkBlendCollisionObject::Func43`'s velocity setters
0x140ec71ec / 0x140ec71fb. Whether those bodies are already in the world is not counted (H2: count with the body's world).

### 2.4 Callbacks and the unlocked accesses

| Callback | Thread | Count (crowd-anim n80 / lane-combat whole run) |
|---|---|---|
| `FOCollisionListener::ContactPointCallback` (AE 25816) | **step** only | 573 / 19,686 |
| `Actor::ProcessInWater` (Character, slot 0x9C) | **lane job** (movement, list 3), never the step | 14,354 / 51,847 |
| `PlayerCharacter::ProcessInWater` | not called on land | 0 / 0 |
| `bhkTelekinesisListener::ContactPointCallback` | not exercised | 0 / 0 |
| collision damage drain (SE 25298 / AE 25818) | **the Cell animations job's thread after the step**, once a lane step; once on main at load | 600 / 1,876 (0 entries) |

The water callbacks run in the movement jobs, not in the step's phantoms, so they stay lane-class under S2; design 2.2's
journal does not need them unless a swim shows the player's on the step. The damage drain moves into the tail with the step
under S2: its consumers would then run beside main passes, so H2 journals the drain to the join or keeps it there.

Watch: `lane-combat`, `observe`, `CS_HAVOK_WATCH=1`, run `1201-183708-...-lc-obsw`. Read or write; "unlocked" means the thread
held no world lock through `LockForRead` / `LockForWrite` and was not the step.

| Address | Watched | Thread | Unlocked hits |
|---|---|---|---|
| 0x140ed1ea7, 0x140ed1ee3 (`bhkCharProxyController::Unk_09`, before its lock) | player controller phantom | main front, main tick | 5,079 + 1,693, 1,692 |
| 0x140a8a11a (a transform helper) | player controller phantom | main front | 1,695 (43,523 locked) |
| 0x140e92d42 (a `bhkRigidBody` accessor just after AE 0x140e92b20) | player body | main tick | 1,692 (once a pass) |
| 0x140be660a (`FUN_140be65d0`, a motion helper) | player body | main tick | 1,343 |
| 0x140e92fe0 (`bhkRigidBody::Func58`) | player body | main front | 31 |
| 0x140e92d42, 0x140be660a | NPC body | tail | 1,378, 438 |
| 0x140a8de6d | NPC body | lane job | 632 |
| CommunityShaders.dll+0x115db55 | player controller phantom | main front | 2 |
| the step time global | lane jobs (`RotateImpl` 0x140ed503c, 0x140e9f8fb), main (`SetFrameDelta`, CS's lane caves) | - | known time inputs (rw-b5c race 5), not world state |

The main tick reads the player's body unlocked once a pass, and the tail reads NPC bodies unlocked (the world pass reads a body's
place before 78100 locks). Under `queue` the drives run on the stepping thread, but those reads stay where they are. Both are
safe today only because no step runs beside them; H2 must route them (published bodies) before `async`.

### 2.5 The design's open questions

1. **Player paths on the step's thread:** only `FOCollisionListener` contacts run game code on the step; water runs on lane jobs;
   telekinesis, traps and the player's swim were not exercised (they need a grab, a trap and a swim config: H2).
2. **simType:** `iSimType:HAVOK` 1, so simType 2 (continuous); 3 single-threaded `stepDeltaTime` psi steps a step. Not
   multithreaded (physics-movement 9.1 closed).
3. **Unlocked main-thread accesses:** 2.4's watch table.
4. **The 1.5x slowdown:** no step ran with a tail beside it, and no setter ran beside a step outside loads. The slow runs are
   those with other processes saturating the CPUs (Cell animations 1.70-2.24 ms against 0.94-1.28 quiet). CPU sharing.
5. **The damage array's drain:** the Cell animations job's thread, after the step (2.4).

## 3. S1 (`queue`) evidence

### 3.1 The input set at work (quiet `ab-q1`, `ab-q2`)

About 100-110 thousand drives queued per 10 s (165-185 entries at most a step), applied in 0.04-0.05 ms a step on the stepping
thread; 19 dropped (bodies left the world); about 75% of entries are applied with another step time than the call would have
read (the point of S1: the drive uses the step time of the step that integrates it). The lane step's time is kept 600 times
a segment and the cap raised in every lane step: the steps advance 10.0 s of 10.0 s (`off`: 7.5-8.0 s).

### 3.2 Lockstep parity (`physics-parity`, native Vulkan)

Runs `par-off` 1201-183317, `par-off2` 1201-183540, `par-q` 1201-182923, `par-q2` 1201-183421. All four hashes differ, already at
`before` (60 frames into a fixed-step lockstep run, before `killall`). Per-body position differences (units):

| Pair | before median / max | s600 median / max |
|---|---|---|
| off vs off2 | 0.0008 / 2.08 | 0.169 / 6.16 |
| q vs q2 | 0.0010 / 0.47 | 0.240 / 7.46 |
| off vs q | 0.0007 / 0.93 | 0.099 / 7.46 |
| off2 vs q2 | 0.0007 / 2.48 | 0.364 / 6.16 |

`off` against `queue` is inside the `off`-against-`off` spread. Exact parity cannot be shown because the scene itself is not
deterministic from a save load (actor bones and clutter differ before the first scripted step). Making it deterministic is
not H1's (load timing, animation clocks, AI); the criterion should be "within the off/off spread".

### 3.3 Correctness configs (native Vulkan unless noted, all `queue`, all passed)

| Config | Runs | Judged by |
|---|---|---|
| crowd-anim | q-crowd-np, ab-q1, ab-q2, ab-q4, ab-q5 | rates (3.4) |
| ragdolls | rag-q | the shot: guards ragdolled on the road, nothing stretched or floating |
| lane-combat | lc-q, lc-q2, lc-q3; lc-off1, lc-off2 for the base | hits on the player 34 / 31 / 24 (off 17 / 26); by the player 0 / 0 / 33 (off 24 / 81). The 0s also happen on other branches with the switch off (lane-hang f3-capped2, snapact sa-rd, sa-ob4): the three Firebolts sometimes miss. Shots fine |
| river-footing-frames | rff-off, rff-q | the same sequence: settled at -183, dropped to -150, falling (controller state 2) for 2-3 frames, landed at -152 to -153 supported, -170 / -172 at p2 |
| river-footing | rf-q | the same footing as above; the slow sink is the known native dock defect (vis2 item 1) |
| stall-walk | sw-q | passed; steps advance their lane time; warm starts 484 on the coc loads |
| pose-watch | pw-q | 0 mismatches; player and NPC poses change every update |
| quick, four modes | qk-d3d11-q (twice), qk-guest-q, qk-vk-q, qk-d12-q | references pass in guest, native Vulkan and native D3D12; d3d11 has no reference, shot looked at |
| SE quick (1.5.97) | 1201-191121-havokq-se-native-vulkan-quick-se-q | the harness failed it on 48 tiles (brighter top, darker bottom), but the shot matches val9-se's passing `se-nvk5` shot by eye: start-up eye adaptation. `[Physics]` lines show the input set running on SE |

### 3.4 Rates (crowd-anim, main iterations a second)

| Run | CPUs | n0 | n40 | n80 |
|---|---|---|---|---|
| ab-off2 / ab-off3 | quiet | 624 / 631 | 470 / 477 | 417 / 381 |
| ab-q1 / ab-q2 | quiet | 631 / 617 | 451 / 450 | 372 / 378 |
| ab-q5 | partly busy | 445 | 448 | 450 |
| ab-off4 / ab-q4 | both busy | 387 / 392 | 253 / 263 | 191 / 196 |
| ab-off1 (and obs-crowd3, observe) | busy | 388 (386) | 244 (244) | 192 (189) |

`ab-q3` was cut off by the PC reset. The quiet pairs show `queue` 4% lower at n40 and between the two `off` runs at n80; the
busy same-conditions pair shows `queue` 1-4% higher at every count. Within noise. The lab was not quiet for the second block
despite the hold (another session's builds).

## 4. What is left

- **For H2 (async step):**
  - Take the main tick's world lock (the player proxy's `Unk_09` read, 0x140ed1e7b) off the tick: until then the predicted front
    waits are 0.13-0.51 ms a main-only pass, 1.3-5x the gate.
  - The unlocked reads of 2.4: the main tick's player body reads and the tail's NPC body reads before 78100.
  - The collision damage drain moves into the tail with the step: journal it, or keep it at the join.
  - Probe the paths S0 did not exercise: the player's swim (`PlayerCharacter::ProcessInWater`), telekinesis, traps.
  - Hard sets during loads from loader threads (2.3): count which bodies are in the world.
  - The cap-raise fix (2fdcd8de9) is `queue` behaviour today. It is a lane bug (physics runs 20-25% slow in decoupled native with
    Display Tweaks) and could apply with the switch off; that changes the default behaviour, so it is main's or the user's call.
- **For H3 (cost):** at n80 the step and Ragdoll post physics are about equal (0.75 / 0.9 ms quiet), and list 3's movement jobs
  wait about 2 ms a lane step (summed) on each other's world write locks (2.2). Fanning out the ragdoll loop will meet the same lock.
- **Parity tooling:** exact lockstep parity needs a deterministic scene; until then compare against the off/off spread (3.2).

## Runs

Earlier lead (`havokq`, build 7501fecd5 to 9a718ea12): obs-rag 1201-114446, obs-crowd 1201-115544, obs-crowd2 1201-120604,
off-crowd 1201-121415, q-crowd-np 1201-121620, obs-crowd3 1201-122502, ab-off1 1201-123030, ab-q1 1201-123247, ab-off2 1201-123822,
ab-q2 1201-124017, ab-off3 1201-124503, ab-q3 1201-124701 (cut off).

This round (build 9a718ea12 plus the `physics.bodies` change, stages `havokq` and `havokq-se`, both deleted): physics-parity
par-off 1201-183317, par-off2 1201-183540, par-q 1201-182923 (old build), par-q2 1201-183421; lane-combat lc-obsw 1201-183708, lc-q 1201-183830,
lc-q2 1201-184146, lc-off1 1201-190739, lc-q3 1201-190848, lc-off2 1201-190956; ragdolls rag-q 1201-183952; river-footing-frames
rff-off 1201-184315, rff-q 1201-184422; river-footing rf-q 1201-184653; pose-watch pw-q 1201-184808; quick qk-d3d11-q 1201-184919 (plain) and 1201-185217, qk-guest-q 1201-185302, qk-vk-q 1201-185438,
qk-d12-q 1201-185530; crowd-anim ab-off4 1201-185628,
ab-q4 1201-185831, ab-off5 1201-190037, ab-q5 1201-190348; stall-walk sw-q 1201-190551; SE quick 1201-191121.

## Decisions

- Hard sets are counted, not queued (S0 found none beside a step outside loads).
- `physics.bodies` is registered with the switch off: a test command reads the world under its lock and hooks nothing.
- Lockstep parity judged against the off/off spread, since off/off is not exact.

## Proposed decision-log line

(next). **havokq: H1, Havok observe and input set** ([havokq.md](havokq.md)). `CS_HAVOK_SPLIT=observe` measures the step, the
world lock's users, drives, setters and callbacks; `queue` sends keyframed drives (AE 78100) to a per-step input set applied on
the stepping thread and gives a decoupled lane step its whole time. Off by default. S0: simType 2 single-threaded; only
`FOCollisionListener` runs on the step; the damage drain follows the step; the slowdown is CPU sharing; the main tick takes the
world lock 3 us after every lane release and reads the player's body unlocked, so H2 must move those before `async` can meet its
gate. `queue` passes its configs and SE quick, rates within noise; lockstep parity within the off/off spread (off/off is not exact).
