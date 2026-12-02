# precision: Precision under the asynchronous Havok step

Lead `precision`, branch `fix/precision-async` (org_integration b56689c68), worktree `org-port-worktrees/precision`. Question
(user, 2026-12-02): is Precision safe in async Havok mode (`CS_HAVOK_SPLIT=async`, [havokasync.md](havokasync.md))? Source read:
github.com/ersh1/Precision 2.0.6, the installed version. Ids are Address Library ids, SE / AE.

## Summary

- **Not safe as is, safe with a CS-side compat change** (`src/Compat/Precision.{h,cpp}`), which this branch adds. Precision leaves
  the Havok async block list; if the compat hooks cannot be placed, async still acts as queue.
- The main loop pre-step patch is not a problem: SE 76018 / AE 77851 is the step itself (`bhkWorld` vtable 0x32), and the patch
  sits in its psi-step loop, after the step listeners and before each `hkpWorld` step. Under async it still runs right before
  each psi-step it targets, on the step's thread, inside CS's step proper (the world's write lock held, no player phase or tick
  beside it).
- Two Precision calls change their neighbours under async (details in section 2):
  - its **main update** (its call in Main::Update) runs beside the step proper on main-only passes: it runs its pending hits
    (the game's hit code, ragdoll constraint walks), adds and removes attack bodies (world write lock: the main thread waits for
    the step), and reads and then clears the hit list its contact listener fills during the step (hits that land between the two
    are dropped);
  - its **hit-job work** (after the Ragdoll post physics job's hit jobs) runs in the tail beside the main thread's player phase:
    it clones skeletons and adds them to the world (with a global add flag set), adds and removes the player's ragdoll, converts
    its constraints and sets motion types outside the graph lock, notifies the player's graph, and reads the frame delta global,
    which main-only passes rewrite.
- The fix: the main update holds the tail's step proper off (and waits for a running one), like the player phase; the hit-job
  call, with the game's hit jobs it wraps, runs at the join after the player's Ragdoll post physics, the order the lane pass had,
  with the lane step's time.

## 1. Hook table

Threads under async (havokasync.md section 2.1): **step** = the tail thread in `bhkWorld` 0x32 (step proper: the world's write
lock held; the player phase, tick and now Precision's update never beside it); **tail** = list 4 after Cell animations and lists
5-7 beside main-only passes; **player phase** = Main::UpdatePlayer through the player's movement and animation (main);
**main** = the rest of Main::Update.

| # | Precision hook (source) | Engine site SE / AE | Thread and point, async | What it touches | Verdict |
|---|---|---|---|---|---|
| 1 | `HookPrePhysicsStep` / `PrePhysicsStep` (Hooks.cpp:710, 1811) | 76018 +0x2A9 / 77851 +0x407, branch patch in the step's psi-step loop | step, before each psi-step | `UpdateClone` of every active actor (bone locals and root world copied to the clone, clone NiUpdate moves its keyframed bodies), other plugins' pre-step callbacks, queued impulse jobs (`ApplyLinearImpulse`, `Activate`) | **safe**: inside CS's step detour, so before the step it targets; the actors' 3D it reads is not written beside the step proper (player phase and tick excluded, NPC 3D written in the lane pass). Third-party pre-step callbacks unknown |
| 2 | `ContactListener::ContactPointCallback` (ContactListener.cpp) | added to `hkpWorld` from #4 | step | hit list (`pendingHits`, write lock), recoil `NotifyAnimationGraph` on the attacker, camera shake fields (no lock) | **safe with the fix** (#3 no longer reads the list beside the step). Camera shake fields are a benign race with the main update and camera hook |
| 3 | `UpdateHooks::Nullsub` -> `PrecisionHandler::Update` (Hooks.cpp:38) | Main::Update 35565 +0x748 / 36564 +0xC26 | main, every pass, after the frame-job wait (outside the player phase and tick) | pending hits (`PendingHit::Run`: the game's hit code, `GetOriginalFromClone`, `ApplyHitImpulse` walks ragdoll constraints), delayed attack collisions and expiries (`AttachChild`/`DetachChild` on bones, `hkpWorld` add/remove under the world write lock), hit list read then clear, trails, camera shake | **unsafe without the fix**: beside the step proper it waits on the world lock for the step, walks constraints the hit-job work (#4) converts, and drops hits the step queues between its read and its clear. **Fix**: `Physics::PluginBegin/End` around the call |
| 4 | `ProcessHavokHitJobs` (Hooks.cpp:312) | Ragdoll post physics job 38112 +0x104 / 39068 +0xFC (call to the game's hit jobs, SE 0x140730210) | tail, after every actor's Ragdoll post physics but the player's (which waits for the join) | world change: filter layers, `addContactListener`, listener order (write lock); per high actor: `CloneSkeleton` + `bhkWorld::AddHavok` with `g_bAddBipedWhenKeyframedIndirect` set, `AddRagdollToWorld`/`RemoveRagdollFromWorld` (graph `updateLock`), `ModifyConstraints` (motion types, constraint swaps, no lock), `DisableSyncOnUpdate`, `kForceAnimGraphUpdate`, event sinks and `NotifyAnimationGraph` on the player, post-hit jobs; `worldChangedTime += *g_deltaTime` | **unsafe without the fix**: the player's 3D, ragdoll and graph change beside the player phase (the reason CS moved the player's own Ragdoll post physics to the join); the add flag is a global another add can see; `g_deltaTime` is a main pass's. **Fix**: the call runs at the join after the player's Ragdoll post physics |
| 5 | `hkbRagdollDriver_DriveToPose` (Hooks.cpp:574) | 62621 +0x25B / 63562 +0x256 | where the graph drives: NPCs in list 3, the player in the player phase, added ragdolls from the world's step listener (step) | `ActiveRagdoll` state, generator output, hit-stop scaling of gains | **safe**: unchanged threads, or the step |
| 6 | `hkbRagdollDriver_PostPhysics` (Hooks.cpp:581) | 62622 +0x18C / 63563 +0x18B | per-actor Ragdoll post physics (SE 40431 / AE 41447): NPCs in the tail, the player at the join | `ActiveRagdoll` blend, `ragdollsToRemove` | **safe**: as CS's own per-actor writers. The player's removal is picked up one lane step later (queued after #4 ran) |
| 7 | Seven `bhkCollisionFilter::CompareFilterInfo` call sites (Hooks.cpp:619-708) | 76181, 76676-76680, 77228 / 78009, 78548-78552, 79115 | the step's collision detection; casts on any thread (under the world read lock) | Precision's group sets (own locks) and plugin callbacks | **safe** |
| 8 | `ApplyMovement` hit-stop (Hooks.cpp:46) | 36359 +0xF0 / 37350 +0xFB | movement jobs (list 3) and the player phase | scales the actor's movement delta | **safe**: not the step's time; unchanged |
| 9 | `ModifyAnimationUpdateData` (Character, PlayerCharacter vtables 0x79) | - | animation update (list 3, player phase) | graph variables, hit-stop scaling | **safe**: unchanged |
| 10 | Attack/hit path: `Func1/2`, `ApplyPerkEntryPoint`, `HitData_Populate1/2`, `PlaceParticleEffect`, `ApplyDeathForce`, `HitActor_GetAttackData`, `CdPointCollectorCast`, `HitData_Get*` (AttackHooks) | 37650, 37673-37675, 36682, 42832 / 38603, 38627-38629, 37690, 44001 | where the game's hit code runs; Precision's own hits from #3 | hit data, the cast skipped while a Precision collision is active | **safe with the fix** (#3 no longer beside the step) |
| 11 | `GetMaxRange`, `GetUnarmedReach` (AIHooks) | 43656, 46018 / 44889, 47279 | combat AI | reach values | **safe** |
| 12 | `TESCamera_Update` camera shake | 49852 +0x1A6 / 50784 +0x1A6 | main (camera) | camera root rotation | **safe** (fields shared with #2 without a lock: benign) |
| 13 | `CullActors` (HighActorCuller vtable 1), `SetWorld` (BShkbAnimationGraph vtable 4), first person state, `MovementHandler` input, character bumper toggles (41805) | - | culling, graph, camera, input, task queue | flags | **safe**: not Havok-step facing |
| 14 | Event sinks `AddPlayerSink` (kPostLoadGame, #4), graph events `ProcessEvent` (attack collisions added on `weaponSwing` etc.) | - | the graph's event dispatch (list 3, player phase); attack bodies added under the world write lock | **safe** as before; adds wait for a step |

Hit-stop and time scaling: Precision never changes the step's time. Hit-stop scales an actor's movement delta (#8), its
graph update and drive gains (#5, #9) and its collision timers (#3). The step's time is untouched; the drive deltas come from
the engine (the lane's caves under async).

## 2. Evidence

- 76018 (SE 0x140DA64E0) decompiled: `+0x2A9` (0x140DA6789) is `mov rcx, r13; test r14b, r14b` right after the step-listener loop
  (`param_1 + 0x18a6`, vtable +8 under the read lock at `+0x18b4`) and before `FUN_140a7c7f0` (the `hkpWorld` step), inside the
  psi-step `do ... while`. The function takes the world's write lock (`+0xC598`) when `bUseWorldLock:HAVOK`. CS's `Physics::Step`
  detours this function, so `AcquireStep` and `StepProperBegins` come before the patch runs.
- 38112 (SE 0x1406403D0): marks its thread in the task-queue mask, submits the per-actor Ragdoll post physics jobs, waits for
  them, then `+0x104` calls `FUN_140730210` (the game's hit jobs) on `qword [0x142F39658]`, then clears the mask. Precision's call
  wraps the game's: its work runs after the game's hit jobs.
- Main::Update (SE 0x1405B2FF0): `+0x748` is after the frame-job wait (`WaitForFrameJobs` AE +0xAAD), so after CS's main tick and
  outside the player phase: on main-only passes it runs beside the tail.
- `TaskQueueInterface::ShouldUseTaskQueue` is true only while another thread is in the mask. At the join no other thread runs,
  so the deferred hit jobs act directly, as the lane pass's job did when nothing ran beside it.

## 3. Changes

| Commit | What |
|---|---|
| 0c517dbe0 | `Simulation/Physics`: `PluginBegin/End`, a plugin hold bit the step proper waits for. `Simulation/Lane`: `DeferAfterRagdolls`, one call run at the join after the player's Ragdoll post physics. `Compat/Precision`: wraps Precision's two calls; Precision leaves `Compat::HavokAsyncBlock()` |

## 4. Runs

Stage `precision` (AE, 16 CPUs), native Vulkan unless noted, `Compat - Precision` on. Runs `C:\Modding\CS-AB\runs\1202-1153*` to
`1202-1215*`, label prefix `prec-`.

| Run | Result | Precision's counters (exit report) |
|---|---|---|
| lane-combat `prec-lc-async` | passed; fight and ragdoll shots normal; hits 20 on the player, 75 on others, 62 by the player | async on, 1,891 tail steps; hit jobs at the join 1,891; main update waited 0 times |
| lane-combat uncapped `prec-lc-async-unc` | passed; hits 19 on the player, 50 on others | the main update waited once (9.7 ms) |
| compat-render without FLICK `prec-cr` | passed; all 8 shots | 1,809 tail steps, hit jobs at the join 1,809, 0 waits |
| quick d3d11 / guest | passed | no tail (async acts as queue outside native): hit jobs in place 99 / 108 |
| quick native Vulkan / native D3D12 | passed | 109 / 112 tail steps, all hit jobs at the join |
| crowd-anim `prec-ca-async` (Precision, async) | passed | 33,781 main updates, 0 waits; 4,494 hit jobs at the join |
| crowd-anim `prec-ca-queue` (Precision blocked: `cs.havok_async_block=Precision.dll`) | passed | async acts as queue |
| crowd-anim `prec-ca-noprec` (no Precision, async) | passed | - |

Main iterations a second (the `[Lane] window` lines in each segment), n0 / n40 / n80:

| Run | n0 | n40 | n80 | step at n80 | main tick waits at n80 |
|---|---|---|---|---|---|
| no Precision, async | 606-636 | 454-476 | 367-392 | 0.72 ms | 68 of 3,823 ticks |
| Precision, queue (before this branch) | 579 | 357-373 | 176-177 | 5.26 ms | - |
| Precision, async (this branch) | 644-663 | 453-456 | 220-250 | 5.51 ms | 587 of 2,363 ticks, 4.5 ms mean |

- With Precision, async beats queue by 25-40% at n40/n80: the lane pass no longer waits for a 5-6 ms step.
- Precision itself makes the step about 7 times longer at n80 (its body clones: one keyframed skeleton per active actor, and
  `UpdateClone` for every actor before each psi step). Under async that cost lands on the main tick, which waits for the step
  proper (Player3D and the equip queue are not allowed beside it). That is CS's existing tick rule, not Precision's update: the
  update waited for a step once in all runs.

Not exercised: no Nemesis/Pandora, so no `Collision_*` annotations, recoil animations or pitch modifier; Precision's default
weapon collisions (vanilla swing events) did run in lane-combat and compat-render. Trails and debug draws are not judged here.

## 5. What is left

- Not exercised without Nemesis/Pandora: Precision's `Collision_*` annotations (custom collision timing, `Collision_Add`
  delays), recoil animations, the pitch modifier. Its default attack collisions come from the vanilla `weaponSwing`/`preHitFrame`
  events and do run.
- Still beside the tail (also in queue, from rw-b5c): Precision's main update attaches and detaches attack nodes on NPC bones
  while the tail's NPC writers (Ragdoll post physics, lists 5-7) update those skeletons. Not a Havok race; not changed here.
- Third-party users of Precision's API (pre-step, contact and filter callbacks) run where Precision's hooks run.
- The main tick waits for Precision's long steps at high actor counts (4.5 ms mean at n80). A smaller tick hold (only Player3D's
  controller read and the equip queue's body adds, not the whole tick) would cut it; that is the tick rule's design, not
  Precision's.
- One 9.7 ms wait of the main update for a step in the uncapped lane-combat run; not seen again.

## 6. Decisions

- Precision leaves the Havok async block list once its two calls are wrapped; if either call site is not a plugin call, async
  acts as queue as before.
- Precision's main update counts as a main-thread world user (a plugin hold bit), like the player phase and the tick.
- Its hit-job call runs at the join after the player's Ragdoll post physics, with the game's hit jobs it wraps.

## Proposed decision-log line

(next). **precision: Precision under async Havok** ([precision.md](precision.md)). Precision 2.0.6 was not safe beside the tail
step as is: its main update ran pending hits, attack body adds/removes and the hit list's read-then-clear beside the step proper,
and its post-ragdoll hit-job work changed the player's 3D, ragdoll and graph beside the player phase. Its pre-step patch is inside
the step (76018 / 77851) and stays correct. `Compat/Precision` holds the step proper off while its main update runs and moves its
hit-job call to the join after the player's Ragdoll post physics; Precision leaves the block list. lane-combat, compat-render
(native Vulkan) and quick in four modes pass; crowd-anim with Precision: async 220-250 vs queue 176 main iterations a second at
n80. Collision annotations (Nemesis) not exercised.
