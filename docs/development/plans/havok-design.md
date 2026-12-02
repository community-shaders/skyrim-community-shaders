# havok: the Havok world split (phase 4 design)

Lead `havok`, branch `fix/havok-design` (org_integration ee8ec4bf6), worktree `org-port-worktrees/havok`. Design only; no
build and no game run this round. Spec: [continuation-2026-12-01.md](continuation-2026-12-01.md) phase 4. Ids are Address
Library ids, SE / AE; addresses are AE image addresses unless marked. Marks: **[V]** verified in Ghidra this round (decompile,
disassembly or xrefs) or in a cited note, **[M]** measured in a cited run, **[I]** inferred.

Inputs: [physics-movement.md](../engine-threading/physics-movement.md) (the step, its time inputs, the world lock),
[animation.md](../engine-threading/animation.md), [rw-b4.md](rw-b4.md) (keyframed bodies, hit detection, plugins),
[rw-b5.md](rw-b5.md) (the lane, the main iteration), [rw-b5b.md](rw-b5b.md) 3.3, [rw-b5c.md](rw-b5c.md) (the overlapped tail,
race 3, the step-time reader), [snapsim-design.md](snapsim-design.md) and decision 330 (phase 3), [cpu-scheduling.md](cpu-scheduling.md),
[known-mod-issues.md](../known-mod-issues.md), [vis2.md](vis2.md), and the engine RE maps in `D:\Dev\engine-re\docs\development\engine\re\`
(cell-lifecycle, time-pacing, water-system, third-party-patches, lifetimes-memory, script-console-writers, process-levels).

## Summary

- **The problem.** A decoupled lane pass waits for list 4, and list 4 holds the Havok step (Cell animations) and Ragdoll post
  physics: 1.9 ms a lane step at 80 NPCs, about 11% of the main thread's time (rw-b5c section 5). The step holds the world's
  write lock for its whole length, so anything beside it that touches the world waits (race 3).
- **What Havok allows.** The world cannot be queried or edited while it steps (Havok 2010: queries run between steps; the engine's
  own lock makes every locked caller wait). So "asynchronous" here means: **the step runs beside game work that does not touch
  the world**, and the game work that does is reorganised so that it rarely needs the world while a step runs.
- **The design** (section 2), in one sentence: the step and what consumes its result in the same lane step (managed nodes,
  Ragdoll post physics) leave the lane pass's wait and become the head of the overlapped tail; game-side writes the next step
  consumes go into a **published input set** applied on the stepping thread at the step's start; game-side reads go through the
  **published result** (phase 3's publication for what CS draws, the joined world for lane-class game code), or a
  **synchronous** query (the world lock, which waits for the step) or a **deferred** one (answered at the join).
- **No step of physics latency is added.** The step still consumes the inputs of its own lane step and its results still reach
  the same lane step's ragdoll, managed-node and world-pass writers. What moves is wall time: the tail ends about 1.2-1.9 ms
  later relative to the main passes beside it. Contact events that the main iteration reads arrive at the join, at most one
  lane period (16.7 ms at 60 Hz) later (U-H1).
- **The main thread's own world users on main-only passes** are the player (PlayerCharacter::Update, the camera, the player's
  controller, animation and 3D update), the equip queue, Improved Camera's hooks and two CS readers. They sit at the pass's front
  (the player phase) and its main tick (Player3D). The player phase stays synchronous: it waits only if the step is still running
  when the next pass starts. Player3D's body writes go to the input set.
- **Switch:** `CS_HAVOK_SPLIT` = `off` (default; only the user changes it) | `observe` | `queue` | `async`. Stages S0-S3 (section 3),
  each shippable alone.
- **Expected gain** (section 5): at 80 NPCs, 16 CPUs, about +10-15% main rate from the step alone (380 to about 420-440 a second),
  more with phase 3's `free` (the windows and joins). It does not by itself remove the fall from 0 to 80 NPCs.
- **Three leads** (section 6): H1 observe and the input set (S0, S1; parallel with phase 3's B and C), H2 the asynchronous step (S2;
  after phase 3 B's `read` for the Cell animations and Ragdoll post physics writers, or with the read window as a stopgap), H3 the
  step's own cost and the plugin leases (S3).
- **User calls** (section 7): contact events one lane period later (U-H1), Improved Camera's collision hooks (U-H2), plugins that
  call Havok directly and are not in the lab (U-H3), multithreaded Havok as a default (U-H4), a physics tick decoupled from the
  lane (U-H5), and the switch's default.

## 1. The map

Threads: **main** is the game thread (Main::Update); **lane job** is a frame-job thread inside a lane step (lists 1-4 in the lane
pass, lists 5-7 in the overlapped tail, rw-b5c); **step** is the thread running Cell animations (today a frame-job thread, list 4);
**VM** is a Papyrus VM job; **IO** is a loader thread. "Lock" is the world lock `bhkWorld+0xC598` (`BSReadWriteLock`, used only
when `bUseWorldLock:HAVOK`, default 1). In decoupled native mode every Havok user except the main iteration's runs only inside a
lane step (rw-b5 section 1.4).

### 1.1 The step and its time inputs

| Item | SE | AE | Thread | Lock | Notes |
|---|---|---|---|---|---|
| Cell animations job | 38111 | 39067 | lane job, list 4, after `Wait For Shadow Culling` (1,5) | - | calls the TES cell update with `QFrameAnimTime` [V physics-movement 2] |
| TES cell/world update | 13151 | 13291 | as above; also **main** from `ProcessQueuedMove` after a teleport (SE 39366 / AE 40438) | - | exterior: job list with `UpdateExteriorWorldJob`; interior: inline [V] |
| `UpdateExteriorWorldJob` | 18440 | 18870 | lane job | - | `(*bhkWorld global SE 514280 / AE 400440)->vtbl[0x32](w, 0)`, then event (0,0xD) [V] |
| Interior step + Dynamic node pass | 18458 | 18889 | lane job, inline | - | the cell's `ExtraHavok` world [V] |
| **The step** `bhkWorld` vtbl 0x32 | 76018 | 77851 | the caller's | **write, whole step** | flushes adds/removes, nested worlds, psi-step loop, step listeners' pre/post step under `+0xC5A0`, phantoms/actions, clears the listener array [V physics-movement 2] |
| `bhkWorld::SetFrameDelta` | 76017 | 77850 | main (UpdateTimeManager SE 35574 / AE 36577, every pass; the lane at its step) | none | writes `havokFrameDelta` (AE 0x14202c688), step time (AE 0x14202c690 / the store below it), carry; Display Tweaks rewrites `fMaxTime` per frame through a thunk in UpdateTimeManager (third-party-patches) |
| Warm start on cell attach | 76087 | 77921 | main (grid shift, lane-class +0x825) | write | steps `(w, 1)` up to `fWarmStartMaxTime` 4 s; also calls the penetration util AE 78211 [V; SE paired this round by its two vtbl-0x32 calls] |
| Havok worker pool | - | 79368 (lazy, from the step) | Havok's own `hkCpuJobThreadPool` | inside the step | only when the world's simType is 3 (`iSimType` 4); `iNumThreads:HAVOK` default 1 [V physics-movement 4.5] |

### 1.2 Character controllers

| Reader / writer | SE | AE | Thread | Lock | Notes |
|---|---|---|---|---|---|
| NPC movement jobs | 40428 | 41444 | lane job, list 3 | read for casts, write for proxy moves | -> `Actor::UpdateMovement`-like SE 36359 / AE 37350 -> the controller state machine (`bhkCharacterStateOnGround::Unk_08` etc.) [V physics-movement 4.1, M post-fades dump] |
| **The player's movement** | 36359 | 37350 | **main, every unpaused pass** (rw-b5 1.3) | as above | the proxy controller's `Unk_0A`/`0C`/`12`/`GetVDBAlpha` take the write side (AE 0x140ed1d5a, 0x140ed1f70, 0x140ed2217, 0x140ed25b3), `Unk_09` the read side [V xrefs to AE 77926/77928] |
| Controller cast ("TryMoveTo") | 76421 | 78260 | the movement's, `Actor::Dismount`, AE 37350 twice, AE 0x1406737a0, 0x140689350 | read + write | calls `hkpWorld::LinearCast` (SE 60554 / AE 61402) three times [V xrefs] |
| Rigid-body controller callbacks | | `bhkCharRigidBodyController::CharacterCallback`, `RotateImpl`, `CheckSupportImpl`, `GetPositionImpl` (AE 0x140ed3e30.., 0x140ed52da) | movement's | write / read | read the Havok frame delta [V physics-movement 6] |
| Controller contact added | 76746 (`bhkEntityListener::ContactPointAddedCallback`, I) | 79131 (`bhkCharProxyController::ContactPointAddedCallback`) | the integrating thread | inside the controller's | proxy contacts: pushes, hurtful bodies (`ProcessHurtfulBody` AE 0x140ea10b0) [V names] |

### 1.3 The keyboard drive, ragdolls and keyframed bodies

| Item | SE | AE | Thread | Lock | Notes |
|---|---|---|---|---|---|
| `PlayerCharacter::Update` | (vfunc) | 40447 (body containing +0x7AB) | **main, every pass** | write inside 78211 | input-driven player update; calls the ragdoll penetration util for the player when it has a ragdoll helper (`GetRagdoll`-like AE 37259, then 78211 at AE 0x140732e0b) [V disassembly] |
| `PlayerCamera::Update` | 49852 | 50784 | **main, every pass** | write (via 78100) | drives a keyframed body with AE 78100 at +0x2A5 [V xref]; camera collision casts |
| Mouse springs (grab), `PlayerCharacter::DestroyMouseSprings` | 39480 | 40557 | main | write | [V xref] |
| Ragdoll animation job (the ragdoll drive) | 38108 -> 40360 | 39064 -> 41373 | lane job, list 3, **one serial loop** | read / write | per actor: `GetRagdoll` (AE 37259), then the drive **SE 76377 / AE 78210** and the penetration util **SE 76378 / AE 78211** [V both runtimes, paired this round] |
| Ragdoll drive callers off the job | 38858 (`KnockExplosion`) | AE 78210 xrefs: `AIProcess::KnockExplosion` (AE 39895), `Actor::FinishLoadGame`, `Actor::MoveToHigh`, `Actor::KillImpl`, `Actor::PotentiallyFixRagdollState`, AE 0x1403fab30, 0x1401ae7d0, 0x14065d590 | whoever: AI jobs (lane), save load (main), Papyrus functors (join) | read | [V xrefs] |
| Step listeners (behaviour graphs' ragdoll driver) | 76090 (add) | 77924 (add, from AE 63587 only) | lane job (animation) and **main** (the player's animation, SE 40358 / AE 41371, every pass) | `+0xC5A0` write | registered per animation update, deduplicated, **cleared after every step** [V] |
| `hkbRagdollDriver::driveToPose` | 57723 | 58291 | step (listener pre-step) | inside the step | keyframes ragdoll bodies to the graph pose at each substep's alpha (rw-b4) |
| **Keyframed body to its node** | **76268** | **78100** | world pass (lane tail, list 6), **Player3D (main tick)**, `PlayerCamera::Update` (main) | **write** (`SetLinearVelocity`, `SetAngularVelocity`, or `SetPositionAndRotation` vfunc 0x1B8 when the jump is large or the step time is 0) | velocity = (target - current) / the **step time global** (AE 0x14202c688); callers: `bhkCollisionObject` slot 0x2C (AE 78178) and `PlayerCamera::Update` [V decompile + xrefs] |
| `bhkBlendCollisionObject` world-pass drive | 77036 | 78910 | world pass | write | reads the Havok frame delta (rw-b5c patched read) |
| Ragdoll post physics | 38112 -> 40361 -> 40431 per actor | 39068 -> 41374 -> 41447 | lane job, list 4, after (0,0xD) | read | writes ragdolled and knocked-down actors' 3D root locals, the player's included (rw-b5c 2.3) |
| Animated cell object update | 38143 | 39100 (node write `FUN_140ea55a0`, SE 76538 / AE 78382) | lane tail, list 6 | read | Havok-driven clutter's node transforms |

### 1.4 Raycasts and queries

Every engine query goes through `hkpWorld::CastRay` (SE 60551 / AE 61399), `hkpWorld::LinearCast` (SE 60554 / AE 61402), a
phantom's `setPositionAndLinearCast` or `bhkWorld::PickObject` (`bhkWorld` vtbl slot 0x33, AE 0x140e86560, the only caller of
`CastRay`). `PickObject` takes the world's read lock itself [V decompile]. Callers [V xrefs, ids from the Address Library]:

| Caller | SE | AE | Thread | Lock |
|---|---|---|---|---|
| Crosshair pick (`CrossHairPickData::Pick`) | 25591 | 26127 | lane job ("Pick reference", list 3); Improved Camera hooks it | read, `LinearCast` |
| `TES::Pick` | 13221 | 13371 | callers' (CS Lightning, CS editor's LightPicker) | read via `PickObject` |
| Line of sight (`Actor::CalculateLOS`, `HasLineOfSight`, `GetLineOfSightImplementation`) | 36752, 53029 | 37768, 53829, 37761 | lane jobs (detection, AI); Papyrus `HasLOS` on VM jobs (lane) | read |
| Projectiles (`MissileProjectile::UpdateImpl`, `BeamProjectile::ProcessImpacts`, arrow and flame target picks; casts SE 43008 / AE 44199 -> SE 76896 / AE 78772) | | 44027, 44123, `ArrowProjectile::RunTargetPick`, `FlameProjectile::RunTargetPick` | **main, lane-class** (Main::Update +0x2F3, +0x8F2: lane passes only, rw-b5 1.4) | read / write (`setPositionAndLinearCast`) |
| Melee swing target (`Actor::CalculateCurrentHitTargetForWeaponSwing`) | | 38628 | lane (animation events) | write |
| Foot IK and limb IK (`CachedRaycastData`, `BSLimbIKModifierUtility`) | 31990 | 32744, 32873 | animation (lane; the player's on **main**) | read |
| Camera collision | 49852 | 50784 | **main** | read / write |
| Explosions (`AddExplosionImpulse`) | 25468 | 26005 | lane-class (main, lane pass) | write |
| Water and triggers (`bhkPlaceableWater`, `TriggerEntry`, `CachedRaycastData`) | | 32093, 26036 | step (phantom callbacks) and lane | read |
| Pathing (`BSPathing::CheckLineOfSightFilter`, avoid boxes) | | 0x1405d78a0, `hkAvoidBox` | lane (path, avoidance jobs in the tail) | read |
| Papyrus natives with Havok effects (`ApplyHavokImpulse` SE / AE 56147, `SetMotionType`, `PushActorAway`, `Game.Add/RemoveHavok*Constraint`) | functors 1409a1ee0.. | 56147, `ApplyHavokImpulseFunctor`, `SetMotionTypeFunctor` | queued as delay functors, run by the post-render pump (Post process: **main at the join**, rw-b5c) | write |
| CS: Grass Collision's player bodies | - | `GrassCollision.cpp:249`, `ActorUtils.cpp:16` | **main, every pass** | **none** (reads `hkpRigidBody` motion directly) |
| CS: Lightning's ground pick, LightPicker | - | `Lightning.cpp:292`, `LightPicker.cpp:96` | main | read (via `TES::Pick`) |
| CS: PoseBack's probe | - | `PoseBack.cpp:430-462` | main at the sync point | none (diagnostic) |

The lock's users: 69 call sites of the read helper (SE 76092 / AE 77926) and 97 of the write helper (SE 76094 / AE 77928) [V
xrefs], plus inline `BSReadWriteLock` calls on `+0xC598` such as `PickObject`'s. **Correction:** physics-movement.md 4.5 gives the
AE helper ids as 77925 / 77927; they are 77926 (enter read), 77927 (exit read), 77928 (enter write), 77929 (exit write),
SE 76092-76095 (engine-re's index-check already has them right). Fixed in that doc on this branch.

### 1.5 Collision callbacks into game code (on the step's thread)

All of these run inside the step, on the step's thread, under the write lock [V names and the listener vtables; thread I from the
step's structure, to be counted in S0]:

| Listener | SE | AE | What it does in game code |
|---|---|---|---|
| `FOCollisionListener::ContactPointCallback` (the world contact listener) | 25296 (I, by name) | 25816 | queues an impact into `BGSImpactManager` (sound, decal, effect); appends collision damage to a listener array (AE 25821: `GetDamageForImpact`, then an array push); calls the projectile contact handler AE 43917 for projectiles [V decompile] |
| `FOIslandActivationListener` | | 25847 | island activation -> references (I) |
| `TESTrapListener`, `bhkTrapListener` (incl. `phantomRemovedCallback`) | | 26085, 26062 | trap hits (TESTrapHitEvent, damage) |
| `bhkTelekinesisListener::ContactPointCallback` | 33439 | 34217 | the player's telekinesis object |
| `bhkWindListener`, `TESWindListener` | | 78188 | wind on bodies (takes the write lock itself) |
| `bhkObstacleDeactivationListener`, `bhkObstacleRemovalListener` | | 30561 | navmesh obstacles -> pathing |
| `RagdollFurnitureListener` | | 25977 | ragdolls and furniture |
| `BGSAcousticSpaceListener`, `BGSZoneTargetListener` | | 25688, 25724 | acoustic spaces (sound), zone targets |
| Water phantoms (`BGSWaterCollisionManager::bhkPlaceableWater`) -> `Actor::ProcessInWater`, `PlayerCharacter::ProcessInWater` -> `TESWaterSystem::SetUnderwaterVariables` | | 32093; 0x1406840f0, 0x14072fc50 (vfuncs) | the player's water state and the camera's underwater flag (water-system: "I: the Havok step's thread"; FOLLOWUPS L359 notes the race with the update's reads) |
| `TriggerEntry` (activator triggers) | | 26036 | trigger events (OnTriggerEnter/Leave, queued to Papyrus) |
| Step listeners (behaviour graphs) | 76090 | 77924 | ragdoll driving (1.3) |
| `hkpEntityListener` / constraint listeners | | | body removal, constraint breaking (I: rare) |

### 1.6 Adds and removes

| Writer | SE | AE | Thread | Lock / batching |
|---|---|---|---|---|
| Grid shift: remove batch begin / end, add batch begin / end | 76074 / 76075, 76071 / 76072 | 77908 / 77909, 77905 / 77906 | main, lane-class (+0x825) | counters `+0xC5DC` / `+0xC5D8`; the remove end flushes up to 3,000 removes under the write lock (cell-lifecycle) |
| `TESObjectCELL::BeginAttach`, `FinishAttach` (land MOPP `AddLandCollision`, actors) | 18518, 18594, 18537 | 18976, 19063, 18996 | main | inside the batches; no Havok add under a loading screen |
| `TESObjectCELL::Detach`, `TESObjectLAND::Release3D` | 18655, 18335 | 19130, 18751 | main | removes, world `+0xC5F9 = 0` for interiors |
| Loader-prepared land heightfields | | `AttachQuadMeshes` | IO (into unattached 3D) | none until attach |
| Equip queue (weapons, shields: collision bodies) | 38789 | 39814 | **main** (decoupled: after the frame-job wait, rw-b5 1.3) | write |
| `BShkbAnimationGraph::AddRagdollToWorld`, `RemoveRagdollFromWorld`, `SetMotionType`, `ToggleConstraints` | | 0x140bb6d0b.. | animation (lane; the player's on main) | write |
| Destructors (`bhkNiCollisionObject` and friends) | | | whoever drops the last reference (Garbage job: main at list 4's end, rw-b5c) | touch bodies unlocked (lifetimes-memory) |
| Save/load (`LoadHavokData`), the save/load manager inside the add/remove batches | | 35772 | main | batches (rw-b5b 3.2) |

### 1.7 Plugins that touch Havok (lab load order, `C:\Modding\MO2\profiles\Default`)

Enabled SKSE DLLs: CommunityShaders, ConsoleUtilSSE, CrashLogger, EngineFixes, ImprovedCameraSE, InteriorDALCFix, LumaUtil,
NGIO-NG, PapyrusUtil, SKSE_ISL, SSEDisplayTweaks, XEMIUtil, cbp (CBPC), devbench, hdtsmp64 (Faster HDT-SMP), MMSF, po3
BaseObjectSwapper, LightPlacer, StartOnSave, skee64 (RaceMenu), SkyrimEngineTelemetry. No Precision, PLANCK, SmoothCam or TDM.

| Plugin | Havok use | Evidence |
|---|---|---|
| Faster HDT-SMP | none on the physics world: its own Bullet world; reads the animation skeleton's reference pose (`hkaSkeleton`, animation data) and NPC bone worlds | source `external_refs/hdtSMP64` (`hdtSkyrimSystem.cpp:239-253`, `HavokUtils.h`) [V] |
| CBPC (`cbp.dll`) | none: its collisions are its own spheres and capsules on bones; it writes bone locals at Main::Update's entry | no Havok strings or imports in the DLL [V]; rw-b4 section 5 |
| ImprovedCameraSE | **writes the player controller's shape** (Collision Bumpers: `BodyBumper::Update` builds a modified convex shape, from its `HUDMenu::PostDisplay` and `UpdateThirdPerson` hooks); hooks `CrossHairPickData::Pick`; photo mode turns a target's collision off and on; camera collision smoothing | vis2.md item 1, known-mod-issues; DLL strings (`Collision Bumpers`, `VanityCollision`, `collisionOff`, `CrossHairPickData_Pick`) [V] |
| SSE Display Tweaks | rewrites `fMaxTime:HAVOK` per frame (60-240 Hz) in UpdateTimeManager | third-party-patches [V] |
| Engine Fixes | patches at load (saved Havok data's `NiAVObject::Update` in `LoadHavokData`) | third-party-patches |

## 2. The split design

### 2.1 Where the step runs

Today (decoupled native, 8+ CPUs, rw-b5c): lane pass = lists 1-4 with the main thread waiting at the list-4 wait; the tail (lists
5-7) runs beside the following main-only passes and is joined at the next lane pass or at a pass start that finds it done.

Split (`async`):

| List 4 job | Today | Split |
|---|---|---|
| Quest for events, UI, Process lists, low list helpers, Script clear | lane pass | lane pass (unchanged) |
| Wait For Shadow Culling | lane pass | lane pass: the wait now ends the lane pass's list-4 wait |
| **Cell animations** (the step, the sky cell's animated references, `UpdateManagedNodesJob` per cell) | lane pass | **tail head**, on a host thread |
| **Ragdoll post physics** | lane pass | tail, after the step (0,0xD) as today; the player's part suppressed (Player3D writes the player's root) |
| World update sync, Reset low list helper, Low messages | lane pass | tail, in order |
| VM render-safe, IO | lane pass | **main thread at the join**, "as a job thread" with the lane's time (rw-b5c's mechanism for Post process) |
| Lists 5-7 | tail | tail, after the above |

The lane pass's wait then covers lists 1-3 and the pre-step part of list 4 only. The step needs no new thread: it runs as it
does today, as a frame job, on CS's EngineJobs host threads (which already carry Havok's thread memory, cpu-scheduling). The
user's "its own thread" is met: it is off the game thread and no game-thread wait covers it.

A dedicated stepping thread is kept for S4 (a physics tick decoupled from the lane), where the step must run at a rate the lane
does not drive.

### 2.2 World ownership while a step runs

The world has two states: **stepping** (from the step's lock-for-write to its unlock) and **free**. CS tracks the state in
`Simulation::Physics` (new) from hooks at the step's call sites (`UpdateExteriorWorldJob` SE 18440 / AE 18870, the interior
step in SE 18458 / AE 18889). The engine's lock already makes every locked access wait while stepping; that is the synchronous
path, and it is correct. The design's job is to keep the main thread off that path and to find the accesses that skip the lock.

| Access class | Path while stepping | Who |
|---|---|---|
| **Writes the next step consumes** (keyframed targets, body set position/rotation/velocity, impulses, adds and removes outside the grid shift, the step time) | **input set**: recorded on the caller's thread, applied by the stepping thread at the next step's start, before the engine's own add/remove flush | Player3D (78100 via slot 0x2C), `PlayerCamera::Update`'s 78100 call, the tail's world pass (78100, 78910), the equip queue's adds, `SetFrameDelta` |
| **Reads of step results for drawing** | phase 3's publication (`FrameSnapshot::sim`): object records sealed at Cell animations' end, actor records at the world pass's end (snapsim 2.2, 2.3) | CS's capture and DCLF |
| **Reads of body state by CS's game-side features** | published records, never the live body | Grass Collision (A's body records for NPCs; the player's from Player3D's main-thread table) |
| **Synchronous queries** (casts that steer the player now) | the world lock: wait for the step's end | the player phase (movement 37350, `PlayerCharacter::Update`'s 78211, camera casts, the player's foot IK), console commands, plugin queries on the main thread |
| **Deferred queries** (no answer needed this pass) | `Physics::QueryAtJoin(ray, callback)`: answered on the main thread at the join | CS's Lightning ground pick and the editor's LightPicker |
| **Lane-class game code** (AI, LOS, projectiles, picks, explosions, Papyrus) | unchanged: it runs only in a lane step, which starts after the join, so it always sees a free world | everything in 1.4 marked lane |
| **Contact callbacks that write main-iteration state** | **event journal**: recorded on the stepping thread, replayed in order on the main thread at the join | the player's water state and the camera's underwater flag, telekinesis, collision damage and trap hits on the player (S0 counts which are real) |
| **Contact callbacks that write lane-class state** | unchanged: their consumers run in the lane step after the join | impacts (`BGSImpactManager` is drained lane-class), projectile contacts (projectiles update on lane passes), triggers (Papyrus), obstacles (pathing in the tail after the step) |

### 2.3 The published input set

`Simulation::Physics::InputSet` (new): one per lane step, filled from the lane step's own writers and the main passes before the
next step, sealed and swapped at the step's start on the stepping thread. Entries, all keyed by the `bhkRigidBody*` (the bodies
are alive: the world holds them, and a removal in the set orders after the body's own entries):

| Entry | Recorded at | Applied as |
|---|---|---|
| Keyframed target (position, rotation) | the entry of SE 76268 / AE 78100 when called beside a step (detour) | the original 78100 on the stepping thread, with the step's own step time: removes rw-b5c's step-time cave for this site by construction |
| Hard set (`SetPositionAndRotation` vfunc 0x1B8, `SetLinearVelocity`, `SetAngularVelocity`, impulses) beside a step | the `bhkRigidBody` vfuncs (SE / AE ids by vtable slot) | the same call on the stepping thread, in record order |
| Add / remove of an entity or phantom beside a step | `bhkWorld` add/remove (the paths the batch counters already queue, AE 77905-77909 and `bhkWorldM` AE 0x140e850f0) | the engine's own flush at the step's start (it already flushes pending adds at the top of the step) |
| Step-time inputs (frame delta, step size, carry, the solver tuning's time multiplier) | the lane's own `SetFrameDelta` call at its step (rw-b5 1.2) | read by the step from the set instead of the globals: the two reads in the step (AE 77851) and the listeners' alpha go through the set; main-only passes' `SetFrameDelta` calls stop reaching the step (race 5 for the step itself) |

Not in the set: the player's controller (synchronous by design), the grid shift's batches (lane-class: the step is never in flight
then), save/load (a special pass joins first, rw-b5c 1.4), and the teleport step (`ProcessQueuedMove` joins first).

### 2.4 The player phase

On a main-only pass the main thread uses the world in two places:

1. **The front** (Main::UpdatePlayer, then the player's movement and animation, rw-b5 1.3): `PlayerCharacter::Update` (78211 for the
   player's ragdoll helper, mouse springs), `PlayerCamera::Update` (78100 and camera casts), the controller's casts and proxy
   moves, the player's foot IK casts, the step listener registration (`+0xC5A0`, not the world lock). Synchronous.
2. **The main tick** (Player3D, after the frame-job wait): the player's world pass with its keyframed bodies, and the equip queue.
   Input set: no wait.

So a main-only pass waits only when a step is still running at its front. The step starts after the lane pass's own player phase
(the lane already runs Main::UpdatePlayer before the frame jobs on lane passes) and after lists 1-3, and overlaps the lane pass's
back half (cull, capture, game frame, publish). It waits at the next pass's front only if the step outlasts that back half. The
78100 call inside `PlayerCamera::Update` goes to the input set too, so the front's only waits are real casts.

`PlayerCharacter::Update`'s call of 78211 for the player (write lock) and the player's step-listener registration remain on the
front. A listener registered while a step runs is cleared by that step's end (the step empties the array), so the player's drive
would be lost for the next step: S2 moves the player's registration that lands beside a step into the input set (re-registered
at the next step's start), or skips the clear for listeners added during the step.

### 2.5 Latency by reader

| Reader | Today (decoupled lane) | Split | Change |
|---|---|---|---|
| NPC bodies, ragdolls, clutter (the next step's inputs) | set in lane step N's tail, stepped in lane step N+1 | the same: the input set is consumed by step N+1 | none |
| Ragdoll bones, managed nodes, Havok-driven clutter on screen | written in lane pass N before its wait returns | written in tail N; reach the screen through phase 3's publication sealed at the tail's end | 1.2-1.9 ms later in wall time at 80 NPCs; same lane step |
| The player's controller and camera casts | the last step's world, every pass | the same, waiting only if the step still runs at the pass's front | none in content; a possible wait |
| The player's keyframed bodies (hit detection against the player) | set by Player3D each pass; stepped at the next lane step | recorded each pass, the last one applied at the next step's start | none for the step; between steps a cast sees the body where the last step left it, as today (78100 sets velocity, not position, except on a large jump) |
| A hard set beside a step (teleporting body) | immediate | at the next step's start | at most one lane period; S0 counts them |
| Projectiles, AI, LOS, picks, Papyrus, SKSE tasks | lane step after the join | unchanged | none |
| Impacts, collision damage to NPCs, traps, triggers | consumed lane-class | unchanged | none |
| The player's water state, the underwater camera, damage and trap hits on the player, telekinesis | written on the step's thread during the lane pass | journal replayed at the join | up to one lane period (16.7 ms at 60 Hz) later: **U-H1** |
| CS's Grass Collision (player bodies) | live Havok read every pass (unlocked) | Player3D's published bodies | none visible (same pass's bodies) |
| CS's Lightning ground pick | immediate (locked) | at the join | one lane period; invisible |

## 3. Stages

One switch, `CS_HAVOK_SPLIT` (`cs.havok_split` in the switch registry, kind Test while the leads work), off by default. The user
decided (2026-12-01) that only they change the default. Each stage is shippable alone and measured against `off` in the same
build.

| Stage | Value | What changes | Modes | Shippable because |
|---|---|---|---|---|
| **S0 observe** | `observe` | nothing in behaviour. Counters and probes (below) | all | counters only |
| **S1 input set** | `queue` | 78100 and the body setters beside a step, and the step-time inputs, go through the input set; the step reads its time from the set. The step stays where it is today (in the lane pass) | all, lockstep included | nothing runs beside the step that did not before; the tail's keyframed setters stop contending with the player's casts (rw-b5c 2.3); rw-b5c's 78100 step-time cave becomes unneeded |
| **S2 async step** | `async` | 2.1's move of Cell animations and Ragdoll post physics into the tail; VM render-safe and IO at the join; the world-state tracker; the event journal; the player listener fix; Grass Collision and Lightning off live Havok | native, decoupled, 8+ CPUs (the overlap's own conditions, rw-b5c decisions 4 and 5); else behaves as `queue` | gated by S0's evidence and the gate in section 5 |
| **S3 the step's cost** | `async` + `CS_HAVOK_THREADS=n` | the step's own length: multithreaded Havok (`iSimType` 4 semantics, simType 3) with its job queue on CS's EngineJobs budget instead of Havok's one-thread pool; Ragdoll animation's serial loop (AE 41373) fanned out per actor; plugin leases (U-H2) | as S2 | each part has its own sub-switch and is measured alone |
| S4 (proposal only) | - | a physics tick decoupled from the lane's rate on a dedicated stepping thread, with display interpolation in the publication | - | **U-H5**; not planned in this phase |

**S0's probes** (lead H1):
- Step length split into the step proper, managed nodes and Ragdoll post physics; psi steps per lane step; the world's simType
  and `iNumThreads` logged once (physics-movement open question 1).
- **World lock uses** by thread class (main front, main tick, lane job, tail, step, VM, other) and caller (return address,
  named offline), with the wait time, from a detour of `BSReadWriteLock::LockForRead` / `LockForWrite` that compares `this`
  with the world's `+0xC598` first (one compare on the hot path).
- **"Would have waited"**: for each main-only pass, the time from the lane step's list-4 release to the pass's first world-lock use,
  against the step's length. This predicts S2's front waits before S2 exists.
- **Unlocked accessors**: rw-b5b's `CS_SIM_LANE_WATCH` data breakpoints repointed while the step runs at the player's proxy phantom
  transform, one player keyframed body's motion, one NPC body's motion and the step's time globals, on every thread but the step's.
- **Callbacks**: counts per listener in 1.5 and per thread; for the water, telekinesis, damage and trap paths, whether the
  target is the player.
- **Input-set candidates**: 78100 calls by caller and thread, body setter calls beside the list-4 window, adds and removes outside
  the grid shift.
- One cheap experiment without code: `iSimType=4`, `iNumThreads=2` and 4 in the test profile's ini, crowd-anim, step length.

## 4. Plugin impact

| Plugin | Under S1 | Under S2 | Action |
|---|---|---|---|
| Faster HDT-SMP | none | NPC ragdoll bones land in the tail instead of the lane pass, as the world pass's bones already do under rw-b5c; SMP reads them at its next `FrameEvent`. Its rate coupling is phase 3's U1, unchanged | none beyond U1 |
| CBPC | none | as SMP: it reads parents' worlds at Main::Update's entry, inside phase 3's plugin window (U1 (a)) | none beyond U1 |
| ImprovedCameraSE | none | its bumper writes the player proxy's shape from `UpdateThirdPerson` (inside Player3D, now beside a step) and `HUDMenu::PostDisplay`; photo mode's collision toggles. An unlocked shape swap beside the step's broadphase is a race. (The bumper does not run in native today, known-mod-issues, so the visible effect today is nil) | **U-H2**: (a) a plugin lease: when the DLL is loaded, Player3D and the PostDisplay hook wait for the step's end (recommended); (b) S2 off while it is loaded; (c) accept |
| SSE Display Tweaks | its per-frame `fMaxTime` reaches the step only through the lane's `SetFrameDelta` capture | same | none: physics already runs at the lane rate in decoupled mode |
| Engine Fixes | none | none | - |
| Not in the lab: Precision, PLANCK (bodies, contact listeners, ragdoll drives from their own jobs), SmoothCam and TDM (camera and target casts on the main thread) | locked calls wait correctly; unlocked body writes from the main thread race | as S1, more often, since the step now overlaps main passes | **U-H3**: S2 turns itself off (falls back to `queue`) while a listed DLL is loaded, until each is checked; the list is a setting |

## 5. The measure

**Rates** (crowd-anim, n0 / n40 / n80, native Vulkan, 16 CPUs decoupled, back to back against `off` of the same build, quiet CPUs,
one sample each unless too close; and 4 CPUs where S2 is off by rule): main iterations a second, lane steps a second, the
main-only pass p50, the lane pass mean, the lane's list-4 wait, the tail's length, front waits on the world lock (count, mean, p99),
and the step's length. Baseline numbers (rw-b5c `tA-br`, `tA-br2`): 546-580 / 422-445 / 380-383 main iterations a second,
lane pass 5.0-5.3 ms at n80 with a 1.9 ms list-4 wait, of which Cell animations 1.2-1.8 ms and Ragdoll post physics about 1 ms.

**Expected:**
- S1: within noise of `off` (the tail's setters stop contending; small).
- S2: the lane pass at n80 loses most of its 1.9 ms (to about 3.3 ms). At 60 lane steps a second that frees about 100 ms of
  every second of main thread: n80 from about 380 to about 420-440 main iterations a second (+10-15%). The fall from n0 to n80
  narrows from about 30-34% to about 23-27%. With phase 3's `free` (its windows and joins, 0.25-0.5 ms a main-only pass at n80,
  snapsim 5.1) the n80 rate would reach about 470-500. The rest is CS's per-NPC capture and the physics plugins (rw-b5c 5).
- S3: the step's length, measured (multithreaded Havok on 2-4 threads; the ragdoll loop fanned out).

**Physics correctness** (each with `observe` counters on, shots looked at):
- `ragdolls` (kills, knock-downs, get-ups), `lane-combat` (hits on the player and others, projectiles, arrows in bodies),
  `river-footing` and `river-footing-frames` (the player's footing on the dock, logged each frame: the supported state, the
  contact normal and the final height match `off`), `stall-walk` and `judder-walk` (movement, cell loads with warm starts),
  `crowd-anim`, `pose-watch` (0 new mismatches), `lane-tour2` (fast travel, the teleport step), and `quick` in the four modes.
- New for S0/S2: a **physics parity** config (clutter knocked by a Firebolt explosion, a ragdoll pushed by `PushActorAway`, a
  grabbed object dropped, a swim and dive for the underwater switch), logging body positions after N lane steps. `off` against
  `queue` must match exactly in lockstep (same inputs, same order within a step), and within a tolerance in decoupled mode.

**On/off parity:** the switch off must leave every hook uninstalled (no detour of `BSReadWriteLock`, 78100 or the listeners), and
`off` crowd-anim must match the base build within noise.

**Gate for S2 to be offered to the user as a default** (the user decides): front waits under 0.1 ms a main-only pass on average
at n80; 0 unlocked accesses in S0's watch outside the listed and journaled ones; the correctness configs above clean with
`async` in native Vulkan and native D3D12; d3d11 and guest unaffected (S2 is off there); SE quick.

## 6. Implementation leads (at most 3)

### H1: observe and the input set (`havok-queue`, S0 + S1)

- **Files:** new `src/Simulation/Physics.{h,cpp}` (the switch, counters, the world-state tracker, the input set, the lock probe,
  the data-breakpoint watch reusing `Lane.cpp`'s DR code through a small shared helper); `Simulation/Lane.cpp` (hand the lane's
  step-time inputs to `Physics`; with `queue` on, skip the 78100 cave site; nothing else); `Testing/SwitchRegistry.cpp`;
  `tools/cs-test/configs/physics-parity.toml` (new); `docs/development/engine-threading/physics-movement.md` (S0's answers).
- **Order:** starts now, in parallel with phase 3's leads B and C. It touches `Lane.cpp` only in the time section that no phase 3
  lead edits; main coordinates if snapact or snap-objects touch it.
- **Risks:** the lock detour on a hot lock (a pointer compare first; off unless `observe`); the input set reorders a set and a
  read inside one tail (a world pass that sets a body and then reads its position before the step: S0's caller census finds them);
  hard sets delayed to the step's start; Havok's thread memory on any thread that applies entries (the stepping thread has it).
- **Done:** S0's tables at n0/40/80 committed to the notes and folded into physics-movement.md; `queue` passes crowd-anim,
  ragdolls, lane-combat, river-footing(-frames), stall-walk, pose-watch, quick in four modes; lockstep `off` vs `queue` parity
  exact in physics-parity; rates within noise; SE quick.

### H2: the asynchronous step (`havok-async`, S2)

- **Files:** `Simulation/Lane.cpp` (the tail gains Cell animations, Ragdoll post physics and list 4's later rows; VM render-safe
  and IO move to the join; the TexcoordOffset flip, `Lane::TextureStep`, moves to the join because the controllers now write in
  the tail; the player's Ragdoll post physics part suppressed); `Simulation/Physics.cpp` (front waits counted, the event journal
  with hooks on the water, telekinesis, damage and trap paths S0 shows reaching the player, the player's step-listener fix, the
  deferred query); `Features/GrassCollision.cpp` and `Features/PhysicalSky/Lightning.cpp` (published bodies, deferred pick);
  `Scheduling/EngineJobs.cpp` only if the tail's start needs a new release point.
- **Order:** after phase 3 lead B's `read` covers the Cell animations' end and the managed-node, graph-animation and ragdoll
  writers (snapsim 2.3; Ragdoll post physics' bones reach the actor records at the world pass, lead A). Before that, H2 may run
  with Cell animations and Ragdoll post physics as `WriterScope` gated writers under the read window (`CS_SIM_SNAPSHOT=off`), as
  rw-b5c did for the other tail jobs; that is the stopgap, measured but not the target. H2 must land before phase 3 lead C's
  removal of the window, or C's removal must cover the new tail writers.
- **Risks:** an unlocked engine accessor S0 missed (torn bodies, a crash inside the broadphase); a contact callback writing
  main-iteration state not journaled; Improved Camera (U-H2); VM render-safe at the join changes Papyrus' timing by up to one
  tail; the step's slowdown when overlapped (rw-b5c open item 3: Cell animations 1.8 against 1.2 ms a step), which S0 explains
  first; the 4-CPU rule; the teleport step and special passes (they already join, rw-b5c 1.4).
- **Done:** section 5's gate, with the before/after table at n0/40/80 and 4 CPUs; on/off parity; SE quick native.

### H3: the step's cost and plugin leases (`havok-cost`, S3)

- **Files:** `Simulation/Physics.cpp` (the Havok job queue fed to EngineJobs: `stepMultithreaded`'s queue and pool globals,
  AE 0x1431c67d8 id 409554, thread memory routers on the host threads); the Ragdoll animation job (SE 38108 / AE 39064 -> SE 40360 /
  AE 41373, fanned out per actor as list 3's other per-actor jobs); the plugin lease (U-H2's option) in `Physics.cpp`.
- **Order:** after H1's S0 numbers (they say whether the step or the ragdoll loop is the larger part); in parallel with H2.
- **Risks:** multithreaded Havok's different solver ordering (visible behaviour: U-H4); Havok jobs on host threads without the
  memory router (a crash, cpu-scheduling 147); contention with the tail's own jobs on 8-12 CPUs; the ragdoll loop's shared state
  (the penetration util takes the write lock per actor, so fanning out may only serialise on it).
- **Done:** step length at n80 measured for 1/2/4 threads; the fan-out measured; the lease built and checked with Improved Camera
  loaded (river-footing in d3d11, where its bumper runs).

## 7. Risks and calls

**The user's:**
- **U-H1. Contact events one lane period later.** Under S2 the player's water state, the underwater camera switch, collision damage
  and trap hits on the player and telekinesis contacts reach the main iteration at the join: up to 16.7 ms later at 60 Hz than in
  the lane pass. Recommended: accept (one frame at 60 Hz, and NPC-facing events are unchanged). **Accepted** (user, 2026-12-02).
- **U-H2. Improved Camera's collision hooks.** Options (a) a plugin lease (Player3D and its PostDisplay hook wait for the step while
  the DLL is loaded), (b) S2 off while it is loaded, (c) accept the race. Recommended (a). Its bumper is a known native issue already.
- **U-H3. Plugins not in the lab that call Havok directly** (Precision, PLANCK, SmoothCam, TDM): recommended S2 off while a listed
  DLL is loaded, until each is checked. **Kept automatic** (user, 2026-12-02). SmoothCam and TDM were checked and left the list
  (decision 350); why Precision stays is in [external-mod-requirements.md](../external-mod-requirements.md#precision).
- **U-H4. Multithreaded Havok as a default** (S3): it changes the solver's ordering, so stacks and ragdolls can settle
  differently. Only the user turns it on by default. **Left off** (user, 2026-12-02).
- **U-H5. A physics tick decoupled from the lane** (S4): physics at a fixed rate with interpolated display. Not planned.
- **The switch's default** is `async` (user, 2026-12-02: the best implementation on by default; was `off` from 2026-12-01).

**Main's:**
- The stage split, the lead split and order, the input-set entries, the event journal's list (from S0), the stopgap of gating
  the new tail writers with the read window before phase 3 B lands.
- Memory: the input set and journal are a few thousand entries a step (well under 1 MB); not the user's.

**Risks across stages:**
1. Unlocked engine reads or writes of bodies on the main thread beside a step: S0's watch covers sampled bodies only. A missed one
   tears silently. Mitigation: the watch over several configs; `pose-watch` and physics-parity in `async`.
2. One frame of physics latency is avoided by construction (2.5). If H2 finds a consumer that needs step N's result before tail N
   ends on a main-only pass, it is either a published read (phase 3) or a synchronous wait, never a stale read.
3. Cell attach warm starts and the grid's batches stay on lane passes after the join; a load order that attaches cells off the
   lane (a plugin calling attach from a task) would step the world on the main thread beside an async step: the lock serialises it.
4. The step's slowdown under overlap (rw-b5c open item 3) may eat part of the gain; S0 measures the step with and without the
   tail beside it.

## 8. Against phase 3 (snapsim, decision 330)

| Phase 3 item | This plan |
|---|---|
| Publication per lane step, sealed whole (2.1) | the split adds no new sealing point: Cell animations' end and the world pass's end stay the object and actor publish points; they now run in the tail |
| Lead A (actors at the world pass, CS palettes) | ragdoll bones written by Ragdoll post physics reach the actor records at the world pass after it, as today |
| Lead B (Cell animations' end, Animated cell object update, Particles) | H2 depends on B for the Cell animations writers moving into the tail |
| Lead C (scene, then removal of the window and joins) | H2 lands before C's removal, or C's removal covers Cell animations and Ragdoll post physics as tail writers |
| U1 (physics plugins' window) | unchanged; HDT-SMP and CBPC do not touch the Havok world |
| L1 (the copy group's stage hold of list 4) | under `async` list 4's step is no longer behind the lane pass's wait; the stage-5 release still gates Cell animations' start |

## Open questions

1. Which listener paths reach the player and main-iteration state on the step's thread (water, telekinesis, damage, traps)? S0.
2. Is the running world's simType 2 (continuous) or 3 (multithreaded)? S0 logs it.
3. Which main-thread accesses skip the lock? S0's watch, then H2's runs.
4. Does the step's 1.5x slowdown beside the tail (rw-b5c open item 3) come from the tail's keyframed setters (fixed by S1) or from
   CPU sharing? S0 against S1.
5. Which thread consumes `FOCollisionListener`'s damage array (AE 25821's push)? If any main-only consumer exists it joins the
   journal.

## Runs

None this round: the design uses rw-b5c's and snapsim's measured baselines. Ghidra (AE and SE programs over HTTP) for the map:
decompiles of AE 77860 (`PickObject`), 78100, 78082 (`SetPositionAndRotation`), 78211, 25816, 25821, 43917, 34217, 79131; xrefs
of the lock helpers, `CastRay`, `LinearCast`, 78100, 78178, 78210, 78211, 78260, 77924 and the water functions; SE pairing of
78210 (SE 76377), 78211 (SE 76378) and 77921 (SE 76087) by call order.

## Proposed decision-log line

(next). **havok: the Havok world split** ([havok-design.md](havok-design.md)). The step and its same-step consumers (Cell
animations' managed nodes, Ragdoll post physics) leave the lane pass's wait and head the overlapped tail; VM render-safe and IO
move to the join. Game-side writes the next step consumes (keyframed targets through SE 76268 / AE 78100, body setters, adds and
removes beside a step, the step's time inputs) go into a per-step input set applied on the stepping thread; CS reads results
through phase 3's publication; the player's front stays synchronous on the world lock; contact events that reach the main
iteration are journaled to the join. `CS_HAVOK_SPLIT=off|observe|queue|async`, off by default and changed only by the user.
Leads H1 (observe, input set; parallel with phase 3 B and C), H2 (async step; after B's `read` or with the read window as a
stopgap, before C's removal), H3 (multithreaded Havok, the ragdoll loop, plugin leases). User calls: contact events one lane
period later (U-H1), Improved Camera's lease (U-H2), unchecked Havok plugins (U-H3), multithreaded Havok (U-H4).
