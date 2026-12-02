# Engine threading map: physics, movement and actor processing

Status: working map, 2026-11-29, by mapper `map-physics` for lead `re-readwindow`. Written as it is found.
Runtimes: Skyrim SE 1.5.97 and AE 1.6.1170. "AE n" / "SE n" are Address Library ids. `0x14...` addresses are image
addresses (base 0x140000000) in the Ghidra programs `/skyrim/ae/...` and `/skyrim/se/...`. Marks: **[V]** verified in
Ghidra (decompile or disassembly), **[M]** measured, **[I]** inferred (reasoning or community knowledge, not checked here).

## Summary

- The Havok world is stepped in the **"Cell animations" frame job** (list 4, "Main render scene"), on a JobThread, through
  the TES cell update AE 13291 / SE 13151 -> `UpdateExteriorWorldJob` AE 18870 / SE 18440 -> `bhkWorld` vtbl 0x32 (AE 77851 /
  SE 76018). Not on the main thread, and not in the job named "Havok reset" (that only clears flags).
- List 4 waits for the engine render's shadow-caster culls (main thread's event set 1, event 5, inside DrawFrame). That is
  the engine's render-safe gate: the step and the node and bone writes after it (managed nodes, ragdoll post physics) start
  only once the renderer stopped reading. The main thread joins them at `WaitForFrameJobs`, every update.
- The engine already steps Havok in fixed psi steps (`fMaxTime` 1/60, at most `uMaxNumPhysicsStepsPerUpdate` 3 per update,
  extra time carried) against a frame-time marker set from the **previous** update's delta (`UpdateTimeManager`, +0xAA8).
- Everything around the step is once per update: character controller integration (player included, in
  `UpdatePlayerMovementJob` on a JobThread after `PlayerCharacter::Update`), the ragdoll drive (one serial job over all high
  actors), the step-listener re-registration by behaviour graphs (cleared after every step), ragdoll post physics, managed
  node updates. The serving thread runs the seven lists strictly in order, so this is one chain that grows with NPC count.
- HDT-SMP solves between updates on TBB and writes bones at a fixed point before DrawFrame; CBPC most likely runs in the
  task-queue frame job (list 6). Both are tied to Main::Update's rate.
- Best direction (section 8.1): a fixed-rate physics tick for NPCs with display interpolation in CS's snapshot, keeping the
  player's controller per update. Section 8.2 (step off the critical path, publish at a fixed point) is the full split.

## 1. The frame-job table (both runtimes) [V]

The serving thread (JobListManager, AE 35423 / SE 34567) runs seven static lists every unpaused update. Each row is a
`(function, name)` pair. AE table 0x142011920..0x142011dc0, SE table 0x141dee210..0x141dee6a0. Order and names are identical
on SE and AE (dumped with `read_memory`, appendix A). Rows named `... signal/sync`, `... sync`, `... signal` are the list
markers (AE 0x1405fadb0 signal+sync, 0x1405fad90 signal, 0x1405fada0 sync; SE 0x140575190 / 0x140575170 / 0x140575180).

| List (name in sched-plan.md) | Rows, in order (physics/movement rows in bold) |
|---|---|
| 1 "Main update cells" | TES animation, Water audio, Texture update, Combat manager, Partial Terrain Manager Update, JobListEnd |
| 2 "Main update player" | **Actor update**, **Wait Player Update 1**, JobListEnd |
| 3 "Main prepare render" | Actor update end, **Actor movement**, signal/sync, **Player animation**, signal, Animation files, **Movement avoid box**, Detection, Pick reference, Auto aim, sync, **Actor animation**, signal/sync, **Ragdoll animation**, VM update, signal/sync, ClonePools Update, Combat and magic, Destructible, JobListEnd |
| 4 "Main render scene" | Quest for events, sync, UI, **Process lists**, Update low list helper 1-3, Script clear, **Wait For Shadow Culling**, sync, **Cell animations** (the Havok step), **Ragdoll post physics**, "World update sync", Reset Low list helper, Low messages, VM render-safe, IO, JobListEnd |
| 5 "Main render 1st person" | Garbage, signal/sync, **Ref movement**, **Path update**, Bounds manager, **Avoidance manager**, Sleep manager, "AI signal/sync", **Havok reset**, "Havok signal/sync", Post swap, Particles, **Pathing and nav-mesh**, JobListEnd |
| 6 "Main render end" | **Non render-safe AI**, "Anim SG signal/sync", Animated cell object update, signal/sync, Post process (task queues), Poll controls, JobListEnd |
| 7 "Main post render" | Face morphing, Sky, Shared particles, Update grass, signal/sync, Post reset |

Job functions with ids (AE / SE): Actor update AE 39050 0x1406d2540 / SE 38094 0x14063fe70; Actor movement AE 39053
0x1406d2600 / SE 38097 0x14063ff30; Actor animation AE 39054 0x1406d2670 / SE 38098 0x14063ffa0; Player animation AE 39055
0x1406d2780 / SE 38099 0x1406400b0; Ragdoll animation AE 39064 0x1406d28f0 / SE 38108 0x140640220; Cell animations AE 39067
0x1406d29d0 / SE 38111 0x140640300; Ragdoll post physics AE 39068 0x1406d2aa0 / SE 38112 0x1406403d0. Havok reset AE
0x1406d3130 / SE 0x140640a40 (no function object in Ghidra; a thunk).

## 2. Where the Havok world is stepped [V]

**The step is not on the main thread and not in a job named "Havok".** It runs inside the "Cell animations" frame job.

Call chain (AE, SE in brackets):

1. `Job_Cell_animations` AE 39067 (SE 38111) -> `TES cell/world update` **AE 13291 0x14019c0f0** (SE 13151 0x140152c90) with
   `Main::QFrameAnimTime` (the update's frame delta), then `SetJobTaskEvent(0xE)`.
2. AE 13291, exterior branch (`TES+0xC0` interior cell == null): builds the TES "CellAnimations" job list
   (`_gJobList_TES_CellAnimations`): **job 0 = `UpdateExteriorWorldJob` AE 18870 0x1402b1d30 (SE 18440 0x14025f110)**, then sync
   point 1, then the sky cell's `PrepareUpdateAnimatedRefsJob` (AE 0x1402b1f50), sync point 2, then `UpdateManagedNodesJob`
   (AE 18871 0x1402b1d70 / SE 18441 0x14025f150) for the sky cell, then the grid's cells (AE 0x140221e60). It runs the list with
   `JobList::Begin` + `Finish` (the calling JobThread helps), then the "UpdateAnimatedRefs" list.
3. Interior branch: `AE 18889 0x1402b3ae0` (SE 18458 0x1402609d0) runs **inline on the Cell animations job's thread**: the
   cell's `ExtraHavok` world (`ExtraDataList::GetHavokWorld`, cell+0x48) is stepped, then event 0xD, then the cell's animated
   references.
4. `UpdateExteriorWorldJob`: `(*bhkWorld_global)->vtbl[0x32](world, 0)` (the global is **AE 400440 0x1420f8928 / SE 514280
   0x141ec0a48**, a pointer to the exterior `bhkWorld*`), then `SetJobTaskEvent(0xD)` only when the calling thread's event set (TLS +0x880) is 0, i.e. on a JobThread
   (the interior path AE 18889 does the same).
5. `bhkWorld` vtable slot 0x32 (CommonLib `Unk_32`): **the step, AE 77851 0x140e85310 / SE 76018 0x140da64e0**. Same slot in
   `bhkWorld` (AE vtbl 0x1419e1990, SE 0x141798a28) and `bhkWorldM` (AE 0x1419e7d58, SE 0x14179eef8).

Pseudocode of the step (AE 77851, verified by decompile + disassembly at 0x140e85644..):

```c
void bhkWorld::Step(bhkWorld* w, uint flags /* 1 = warm-start/forced pass */) {
  tls->memContext = 0x30;                              // memory context tag
  if (w->pendingAdds /*+0xC5EC*/) { flushAdds(); flushRemoves(); flushConstraints(); }   // AE 77917/77920/77919
  if (w->toggleCollision /*+0xC5F9*/ && havokFrameDelta > 0 && stepSize > 0) {
    if (bUseWorldLock:HAVOK) worldLockOf(w)->LockForWrite();           // bhkWorld+0xC598, the whole step
    if (hkWorld->simType /*+0x178*/ == 3) ensureHavokThreadPool();    // AE 79368 0x140edbea0
    for child world in w->+0xC548: child->vtbl[0x32](child)            // nested worlds
    solver tuning from QGlobalTimeMultiplier (hkWorld +0x3D4/+0x3E0/+0x2C4/+0x310/+0x314)
    t0 = sim->currentTime;                       // hkpSimulation +0x24
    sim->frameMarker = t0 + havokFrameDelta;     // +0x30 = +0x24 + delta  (setFrameTimeMarker)
    advanceTime();
    while (!(sim->frameMarker == sim->currentTime)) {          // isSimulationAtMarker
      alpha = clamp((sim->psiTime + stepSize - t0) / havokFrameDelta, 0, 1);
      w->+0xC5A0.LockForRead();  for l in stepListeners(+0xC530): l->preStep(alpha, stepSize);  Unlock
      if (simType == 3) hkpWorld::stepMultithreaded(jobQueue, threadPool, stepSize);  // AE 0x140b3e560
      else { hkpWorld::stepDeltaTime(stepSize) /*AE 61410*/; process <=128 queued island events }
      flush deferred body removals (+0xC578)
    }
    reactivate keyframed bodies whose velocity is non-zero
    for l in stepListeners: l->postStep();       // vtbl +0x10, under +0xC5A0 read lock
    if (!(flags & 1)) for p in w->+0xC560 (phantoms/actions): if |havokFrameDelta| > eps p->vtbl[6]()
    if (bUseWorldLock) worldLock->UnlockForWrite();
  }
  w->+0xC5A0.LockForWrite(); stepListeners.count = 0; Unlock;          // listeners are per step
  if (w->+0xC5E8) flushDeferred();                                      // AE 0x140e88ac0
}
```

So the engine already uses **Havok's asynchronous (fixed step + frame marker) stepping**: the simulation advances in fixed
psi steps of `stepSize` and `currentTime` is moved to the frame marker between psi steps. [V for the loop shape; I for
Havok's internal `advanceTime` semantics, from Havok 2010 SDK behaviour.]

### 2.1 The step's time inputs [V]

Written once per update by **`UpdateTimeManager` AE 36577 0x140647330 / SE 35574 0x1405b3e40**, called at Main::Update +0xAA8
(after `Main::DrawFrame`, before `WaitForFrameJobs`), and by the paused path of Main::Update. It calls the setter **AE 77850
0x140e85250 / SE 76017 0x140da6440** with `(frameDelta, gSceneComplexCounter != 0, VATS mode == 4)`:

```c
void bhkWorld::SetFrameDelta(float frameDelta, bool complex) {
  g_lastFrameDelta /*AE 0x14202c68c*/ = frameDelta;
  stepSize /*AE 0x14202c690 id 389091*/ = (complex ? fMaxTimeComplex : fMaxTime) * BSTimer::QGlobalTimeMultiplier;
  cap = (complex ? uMaxNumPhysicsStepsPerUpdateComplex : uMaxNumPhysicsStepsPerUpdate) * stepSize;
  want = carry /*AE 0x14328cd88 id 411517*/ + frameDelta;
  d = min(want, cap);
  if (d < tiny /*AE 0x141ad280c*/) { havokFrameDelta = 0; carry += d; return; }
  havokFrameDelta /*AE 0x14202c688 id 389089*/ = d;
  carry = carry + frameDelta - d;            // time over the cap is carried, not dropped
}
```

Settings (AE value address / SE value address, binary defaults):

| Setting | AE | SE | Default |
|---|---|---|---|
| `fMaxTime:HAVOK` | 0x14202c6c0 | 0x141e083d0 (SE id 512270) | 0.016667 (1/60) |
| `fMaxTimeComplex:HAVOK` | 0x14202c858 | (not looked up) | 0.033333 |
| `uMaxNumPhysicsStepsPerUpdate:HAVOK` | 0x14202c828 | 0x141e08538 (SE id 512291) | 3 |
| `uMaxNumPhysicsStepsPerUpdateComplex:HAVOK` | 0x14202c840 | | 1 |
| `fWarmStartMaxTime:HAVOK` | 0x14202c6d8 | | 4 (seconds) |
| `bAllowDeactivationWhileWarmStarting:HAVOK` | 0x14202c6f0 | | 0 |
| `bUseWorldLock:HAVOK` | 0x14202c810 | 0x141e08520 (SE id 512289) | 1 |
| `iSimType:HAVOK` | 0x141ffaef8 | 0x141dd7c90 | 1 |

`iSimType` is mapped at init (AE 0x1403f6690 -> AE 77829 0x140e831b0): 0 -> 1 (discrete), 4 -> 3 (multithreaded), anything
else -> 2 (continuous); stored at AE 0x14202c6ac, which the world cinfo (AE 0x140e83130) copies. [V for the mapping; which
`simType` the running world actually has is open, section 9.]

Consequences:

- **The physics delta is the delta measured at the end of the previous update.** `UpdateTimeManager` runs after DrawFrame, and
  the next update's Cell animations job reads it. [V order; the race-free reading follows from the job joins.]
- **Physics time is a fixed-step simulation already.** At 60 updates/s one psi step of 1/60 s per update. At 144/s a psi step
  happens about every 2.4 updates and the in-between updates only move `currentTime`. Below 20/s (3 x 1/60 = 50 ms per update)
  the cap holds and the rest is carried into later updates: physics runs slow and catches up. [V arithmetic from the setter]
- **The time multiplier scales the step size**, so slow time (`QGlobalTimeMultiplier`, VATS, Slow Time shout) shortens the
  step and the solver tuning follows it. [V]

### 2.2 The "Havok reset" job is not a step [V]

`Havok reset` (AE 0x1406d3130) clears two flags (AE 0x14328cd99 id 411522, AE 0x14328dfc0 id 411566) and sets event 0x12.
Main::Update's paused path writes the same two flags. 0x14328cd99 is read by AE 77917 (the add flush); 0x14328dfc0 by AE
0x140eaa5f0 (a ragdoll/character routine). Neither steps physics.

### 2.3 Other steps [V]

- After a teleport, `PlayerCharacter` move-to-queued-position (**AE 40438 0x1407304f0**, the first call of Main::Update) calls
  AE 13291 directly with `fMaxTime` as the delta, on the **main thread**, once (when the player's +0xBE4 bit 7 is set).
- Warm start on cell attach: **AE 77921 0x140e89930** (from `TESObjectCELL::sub` AE 0x1401b06e5) sets both deltas to
  `fMaxTime` and calls the step `(world, 1)` repeatedly until `fWarmStartMaxTime` (4 s of simulated time) is reached or the
  world has no active islands (+0x48 == 0), under the world write lock. This runs on the thread that attaches the cell
  (main thread during a grid shift; loader paths open). It is the "settling" cost on cell load.

## 3. When the step runs relative to Main::Update [V]

`SetJobTaskEvent(e)` (AE 69514 / SE 68165) signals event `e` in the **calling thread's own event set**
(`BSThreadStagesManager+8`, indexed by TLS +0x880). `WaitForJobTask(set, e)` (AE 69516 / SE 68167) waits on set `set`'s event
`e` with `WaitForSingleObject(INFINITE)`. JobThreads (and the serving thread's jobs) use **set 0**; the **main thread uses
set 1 for the whole update**, including inside `Main::DrawFrame` / `Main::Draw`. [V, decompile of both functions; the set
numbering corrected per re-readwindow's `cs-engine-reads.md` 5.1-5.2 and re-checked: list 1's `JobListEnd` AE 0x1406d24a0 does
`SetJobTaskEvent(1)` then `WaitForJobTask(1, 1)`; list 2's end AE 0x1406d25e0 waits (1, 3); list 3's end AE 0x1406d29b0
waits (1, 4); `Job_UI` AE 0x1406d23a0 sets 2.]

| Set, event | Set by | Waited by |
|---|---|---|
| 0, 0x18 | TES animation job (list 1) | Main::Update +0x2E7 |
| 0, 1 | list 1's JobListEnd (job thread) | Main::Update +0x8B3 (`WaitForJobTask #2`, the Partial Terrain wait) |
| 0, 2 | `Job_UI` (list 4) | `Main::DrawFrame` (AE 36555 +0x343); CS's GameFrame |
| 0, 3 | Combat manager job (list 1) | Wait Player Update 1 (list 2) |
| 0, 4 | Actor update job (list 2) | |
| 0, 7 / 9 / 0xA / 0xB | Actor animation / Ragdoll animation / Combat and magic | |
| 0, 0xD | the step's callers (AE 18870 / 18897 / 18889), job thread only | **Ragdoll post physics** |
| 0, 0xE / 0xF / 0x10 / 0x12 | Cell animations / Ragdoll post physics / Garbage / Havok reset | |
| 0, 0x13 / 0x14 / 0x17 | Non render-safe AI | 0x14: Post process (task queues); 0x17: `BSTaskPool_HandleTask` (AE 0x140657afe) |
| 1, 1 | Main::Update +0x82F | list 1's JobListEnd |
| 1, 2 | Main::Update +0x839; the camera helper after `PlayerCharacter::Update` (AE 40449 0x140733d10 +0x89) | Wait Player Update 1 (list 2) |
| 1, 3 | Main::Update +0x843 (after the TES grid update) | list 2's JobListEnd |
| 1, 4 | Main::Update +0x859 (after BGSDecalManager) | list 3's JobListEnd |
| 1, 5 | `NiCamera::CalculateAndDrawShadowCasterLights` (+0x144, inside DrawFrame) | **Wait For Shadow Culling** (list 4): this gates the Havok step |
| 1, 6 | Main::DrawFrame (AE 0x140643ee0) / Main::Draw | list 4's JobListEnd (AE 0x1406d2e80) |
| 1, 7 | Main::DrawFrame (0x140643eea) / Main::Draw | list 5's JobListEnd (0x1406d3640); the player part of Non render-safe AI (AE 40522 0x1407394b0 +0xA1) |
| 1, 8 then 9 | Main::DrawFrame (0x1406441e4) | list 6's JobListEnd (0x1406d3660) |

In native mode CS holds back set-1 events 5-9 raised inside the render half and raises them after it
(`Snapshot/SideEffects.cpp`, `SetStageEvent`, "S1"), on the game thread right after the snapshot capture and publish.

So in one unpaused update (AE offsets into Main::Update AE 36564 0x140645ea0 / SE 35565 0x1405b2ff0):

1. +0x29A `StartFrameJobs`. List 1 runs on JobThreads. +0x2A7 `Main::UpdatePlayer` -> `PlayerCharacter::Update` (main thread).
2. List 2 "Actor update" queues one `UpdateActor` job per high actor (ProcessLists AE 41367); "Wait Player Update 1" holds the
   list until the Combat manager job (0,3) and the player's camera helper (1,2).
3. The serving thread runs lists **strictly in order** (Begin, block on the list's done event, next). List 3 needs main's (1,4),
   set at +0x859 after the grid update. List 3 runs movement, animation and ragdoll animation while main does the cull walk.
4. +0xA97 `Main::DrawFrame`. Shadow-caster culls set (1,5); list 4 then runs **Cell animations = the Havok step**, the cell's
   animated references and managed nodes, then Ragdoll post physics (0,0xD). List 4's end waits (1,6), list 5's (1,7), list 6's
   (1,8) and (1,9): every later list is held behind the engine render's progress.
5. +0xAA8 `UpdateTimeManager` sets the **next** step's delta. +0xAAD `WaitForFrameJobs` joins all seven lists.

**This is the engine's render-safe contract for physics:** the step and the node writes it causes are held back until the
renderer has finished this frame's shadow-caster culls, and the later lists are held behind later render events. The main
thread does not run the step but waits for it at `WaitForFrameJobs`, every update.

## 4. Movement, character controllers, ragdolls, process lists

### 4.1 Actor movement (list 3) [V]

- `Job_Actor_movement` AE 39053 (SE 38097) -> ProcessLists AE 41306 0x140769c60 (SE 40296 0x1406d5080, from the SE job's
  call) fills an array at AE 0x14319c290 and queues **`UpdatePlayerMovementJob` AE 41445 (SE 40429)** for the player (delta x
  VATS time multiplier) and **`UpdateActorMovementJob` AE 41444 (SE 40428)** for each of up to 128 high-process actors
  (`ProcessLists+0x30`, count +0x40; an assert fires above 0x7F). Gated by `ProcessLists::runMovement` (+0x1E5).
- Both jobs call AE 39447 (process, -1) then **`Actor::UpdateMovement`-like AE 37350 0x140669010** (actor, delta): the
  `MovementControllerNPC` update (actor+0x150, AE 0x140784900, takes its mutex), then AE 0x140669760 and AE 0x1406698d0, which
  reach `ActorProcess::GetCharacterController` (AE 39856) and the controller's state machine. Mount riders run
  `bhkCharacterController` `TryMoveTo`-style casts (AE 0x140e9e2d0) here.
- post-fades.md caught a movement job in `bhkCharacterStateOnGround::Unk_08` -> AE 0x140e84230 sleeping in
  `BSReadWriteLock::LockForRead` on the **world lock bhkWorld+0xC598**: controller casts take the world read lock. [M, a dump]
- **The player's controller is integrated here, on a JobThread, after `PlayerCharacter::Update` ran on the main thread.**
  `PlayerCharacter::Update` itself sets the controller's position and zero velocity (vfuncs +0x18 / +0x38, position x
  `bhkWorld::GetWorldScale`) only on a special path (AE 0x1420f6a44 or 0x142014097 set: debug/freeze), and otherwise calls
  `PlayerCharacter::sub(this, 0)`, `Actor::Update` and the camera helper AE 40449. [V]

### 4.2 Animation and ragdolls [V unless marked]

- `Job_Actor_animation` AE 39054 (SE 38098) -> ProcessLists AE 41370 queues `RunOneActorAnimationUpdateJob` (AE 0x140776a90)
  and `RunOneActorUpdateSkyCellSkinJob` (AE 0x140776b60) per actor, then sets (0,7).
- Behaviour graphs with ragdolls register a **world step listener**: AE 63587 0x140bb2370 (inside `BShkbAnimationGraph`, from
  AE 0x140bb4c50 and 0x140ba3c50) calls **`bhkWorld::AddStepListener` AE 77924 0x140e8a130** with the static listener at AE
  0x142022570 (id 385965). The step calls each listener's `preStep(alpha, stepSize)` (vtbl +8) before every psi substep and
  `postStep` (vtbl +0x10) after the loop, then **empties the list** (`+0xC540 = 0`). So ragdoll driving must be re-registered by
  an animation update before every step: animation and physics run in lockstep, one animation update per step call.
  [V for the add and the clear; I that the listener drives powered/keyframed ragdoll bodies to the animation pose]
- `Job_Ragdoll_animation` AE 39064 (SE 38108) -> ProcessLists AE 41373 0x140770dc0 (SE 40360 0x1406dc210): **one job, a serial
  loop over every high actor**: for actors with a ragdoll helper (AE 37259) it runs AE 78210 (with the actor's collision filter)
  and AE 78211 (`bhkRagdollPenetrationUtil` region, 0x140e98cc0..). Then sets (0,9).
- `Job_Ragdoll_post_physics` AE 39068 (SE 38112): waits (0,0xD) (the step), then ProcessLists AE 41374 0x140770f40 (SE 40361
  0x1406dc390) queues **`UpdateRagdollPostPhysics` AE 41447 (SE 40431)** per actor into job list 8: for ragdolled or
  knocked-down actors it calls AE 0x1407c8560 and AE 0x140674ac0, then the Actor vfunc +0x570 (post-physics update). This is
  where ragdoll body transforms go back into the skeleton's bones, on JobThreads, during the engine render. Then sets (0,0xF).
  Measured: `RagdollsPostphysics` ran 49,036 jobs in 937 rounds in the guard-fight ragdoll run (sched-p3.md). [M]

### 4.3 Physics-driven clutter and animated references [V]

After the step in the same TES CellAnimations list: `UpdateManagedNodesJob` AE 18871 (SE 18441) per cell runs the interior
step helper AE 18889 (for interiors) and, for each managed reference in the cell's loaded data (+0x130 -> +0x40, count +0x50),
AE 18894 0x1402b41a0: if the reference's 3D is visible (fade flags +0x109 or `Main::IsRoomVisible`) it calls the 3D's
`NiAVObject` update vfunc +0x168 with flags 2 and queues follow-ups on `TaskQueueInterface` (AE 0x140655060, 0x140654d00).
This is the world-transform propagation of Havok-moved clutter. [V for the calls; I that the local transforms were written by
the collision objects during the step's post-step pass]

### 4.4 Process lists on the main thread and in jobs [V]

- Main::Update +0x741 calls ProcessLists AE 41391 0x140772290: it updates `interfaceEffects` (+0x128) under
  `interfaceEffectsLock` (+0x140). +0x8E6 calls AE 41390 0x140772150: the global and magic temp effects. (decoupled-input-
  streaming.md calls +0x741 "ProcessLists update (actors)"; it is the effects update.) +0x7xx also runs AE 0x140767ee0,
  0x1407685b0, 0x14076aac0, 0x14076b220, 0x14076b360 (dead-actor cleanup, package locations, low-process bookkeeping).
- Actor AI runs in jobs: "Actor update" (list 2, AE 41367 queues `UpdateActor` per high actor), "Process lists" (list 4, Main
  AE 36580: the middle/low process updates), "Update low list helper 1-3" (ProcessLists AE 41303, skipped while paused or in
  menus), "Non render-safe AI" (list 6: per-actor AE 41380 jobs into list index by AE 35404, the player part AE 40522 that
  moves the player's third-person 3D after render event (1,7), then `Main::PostAIJobUpdate` AE 36592).

### 4.5 Havok worker threads and the world lock [V / M]

- Havok's own pool (`hkCpuJobThreadPool`, `iNumThreads:HAVOK`, default 1) is created lazily by AE 79368 0x140edbea0 from the
  step when the world's simulation type (hkpWorld +0x178) is 3. Only the multithreaded path (`stepMultithreaded`, AE
  0x140b3e560, job queue and pool at AE 0x1431c67d8 id 409554 +0x28/+0x30) uses it; otherwise the step is single-threaded on
  the JobThread running Cell animations. The census sees the Havok worker at 0.04 cores (sched-p6.md). [M]
- Every thread that runs Havok code needs a Havok memory router: BSThreads get one from `HavokThreadMemorySink` (AE 79103 /
  SE 77215); JobThreads are pre-registered with a 0x32000 stack (AE 79091 / SE 77203). CS's TBB host threads replicate this
  (sched-p3.md, sched-p3b.md). Any new physics thread must too.
- World lock: `bhkWorld+0xC598` (`BSReadWriteLock`, `{writer thread id, count}`, high bit = write-held), used only when
  `bUseWorldLock:HAVOK`. The step holds it **for write for the whole step**. Readers: character controller casts, picks,
  camera casts, raycasts (`bhkWorld::HavokWorld_EnterReadLock` AE 77926 0x140e8a370 / SE 76092 0x140dab010; write AE 77928 /
  SE 76094). Measured: write-held 2-3% of the time, about 1,000 short holds a second in normal play (post-collapse.md,
  `lockwatch.py`). [M]
- `bhkWorld+0xC5A0` is a second lock guarding the step-listener array. `+0xC5D8` / `+0xC5DC` are batch counters (AE 77905 /
  77906 and 77908 / 77909): while non-zero, entity and constraint adds are queued (up to 200, `bhkWorldM` AE 0x140e850f0) and
  flushed at the count's end or at the next step. Main::Update wraps the save/load update and the paused-path task queues in
  them. [V]

### 4.6 Measured with `CS_HAVOK_SPLIT=observe` (havokq, 2026-12-01) [M]

Native Vulkan, decoupled lane, crowd-anim (n0 / n40 / n80), lane-combat and ragdolls. Tables and run ids:
[havokq.md](../plans/havokq.md) section 2.

- **simType 2**, single-threaded: 3 psi steps (`hkpWorld::stepDeltaTime` SE 60562 / AE 61410) a lane step.
- **Physics time is lost in decoupled native.** SSE Display Tweaks sets `fMaxTime` from the main passes' frame time (1/240 s
  at 240 updates a second), so a 16.7 ms lane step hits the 3-psi-step cap (12.5 ms), and the main-only passes' own
  `SetFrameDelta` calls spend the carry. The steps advanced 7.5-8.0 s of every 10 s of lane time. `CS_HAVOK_SPLIT=queue` raises
  the lane step's psi step instead (10.0 of 10.0 s).
- **The step's parts** (quiet CPUs): the step proper 0.50 / 0.64-0.71 / 0.73-0.75 ms; Cell animations 0.95 / 1.12 / 1.18-1.28 ms;
  Ragdoll post physics 0.57 / 0.75 / 0.85-0.93 ms. With other processes saturating the CPUs all three are about 1.7x longer;
  no step ran with a tail beside it, so the slowdown seen in rw-b5c is CPU sharing.
- **Callbacks:** `FOCollisionListener::ContactPointCallback` runs on the step's thread; `Actor::ProcessInWater` runs on the
  movement jobs (lane jobs), not the step; the collision damage drain (SE 25298 / AE 25818) runs on the Cell animations job's
  thread right after the step, once a lane step.
- **The world lock:** list 3's NPC rigid-body controllers wait on each other's write locks
  (`bhkCharRigidBodyController::RotateImpl`, `Unk_0B`): about 2 ms of summed wait a lane step at n80. The main thread's first
  world lock after a lane release is the player's `bhkCharProxyController::Unk_09` read in the main tick, 3 us after the release.
- **Unlocked accesses** (data breakpoints): the main tick reads the player's body and the proxy phantom once a pass without the
  world lock; the tail reads NPC bodies before 78100 locks. They are safe today because no step runs beside them.
- **78100 calls:** about 2,700 a lane step at n80, almost all from the world pass (`bhkCollisionObject` slot 0x2C) and about
  180 of them on bodies in the world.

## 5. Third-party physics

### 5.1 Faster HDT-SMP (source in `external_refs/hdtSMP64`, installed in C:\Modding\MO2) [V from source]

- `MainHooks::Update` hooks the main loop's call of Main::Update (SE 35551 +0x11F / AE 36544 +0x160) and sends `FrameEvent`
  **after Main::Update returns**: on the main thread, `SkyrimPhysicsWorld::ProcessEvent(FrameEvent)` reads the skeletons'
  bone transforms (`readTransform`) and starts `doUpdate2ndStep` on a **TBB task** (`m_tasks.run`): Bullet `stepSimulation`
  with substeps (`min-fps` 60, `maxSubSteps` 4, tick = min(average interval, 1/min-fps)), using `BSTimer::realTimeDelta`
  (`useRealTime` true).
- `MainHooks::Unk_sub` hooks Main::Update's call of `BSBethesdaPlatform::Update` (SE +0x56D -> SE 90944 0x14113e950; AE
  +0x9DC), right **after the engine's scene cull and before Main::DrawFrame**, and sends `FrameSyncEvent`: it waits for the
  task (`m_tasks.wait()`) and writes the bone transforms (`writeTransform`) on the main thread.
- So SMP solves in the gap between two Main::Updates and the next update's front half, and writes bones one update late, at a
  fixed point before the capture. Its rate is tied to Main::Update: one solve per update, substepped by the measured delta.
  This is the "compute async, publish at a fixed point" pattern the engine could follow.

### 5.2 CBPC (cbp.dll, no source here) [I]

- Its PDB names the SKSE-common hook `BSTaskPool::ProcessTaskQueue_HookTarget_Address` / `BSTaskPool_ProcessTaskQueue`, and it
  uses ConcRT (`Concurrency::` PPL symbols). In unpaused play the task queues run in the **"Post process" frame job**:
  `Job_Post_process` AE 0x1406d34b0 waits (0,0x14) from Non render-safe AI, then Main AE 36588 0x1406479e0 runs the task queue
  interface and `BSTaskPool` processing. So CBPC's per-actor bone simulation most likely runs on a JobThread in list 6, after
  the actors' 3D updates and during the engine render, fanning out onto ConcRT's own pool (the census counts 18 CBPC threads,
  0.15 cores at the cap, 0.9-1.2 cores uncapped: its work scales with the update rate, cpu-scheduling.md).
- Open: confirm the hook site and thread with a stack sample (section 9).

### 5.2b CBPC, disassembled (rw-b4) [V]

rw-b4's plugin research (disassembly of `cbp.dll` with its PDB, capstone and `llvm-pdbutil`) corrects 5.2: CBPC detours the
**entry of Main::Update itself** (DetourXS, `s_baseAddr + 0x645ea0`: an AE-only build) and runs `updateActors` there on the main
thread, fanning out on ConcRT and joining before the original runs. The `ProcessTaskQueue` symbols are unused SKSE declarations.
It writes absolute local rotate and translate of `NPC L/R Breast`, `NPC L/R Butt` and `HDT Belly` (female actors; pelvis and
spine1 for collisions), then `UpdateWorldData` on that bone only, reading the parent's world. None of those bones is a pose-write
target in the test skeleton (rw-b4 probe). Also: Ragdoll post physics (4.2) writes no bone from bodies; ragdolled bones follow
their bodies inside the world pass (`bhkBlendCollisionObject` at blend 0), see animation.md F6b.

## 6. State table

"Rate coupling" says what breaks if the game thread iterated at a different rate from this state's producer.

| State | Writer (function, id, thread, phase) | Readers | Sync | Rate coupling |
|---|---|---|---|---|
| Physics frame delta `havokFrameDelta` AE 0x14202c688, step size AE 0x14202c690, carry AE 0x14328cd88 | `bhkWorld::SetFrameDelta` AE 77850 / SE 76017 from `UpdateTimeManager` AE 36577 / SE 35574, main thread, Main::Update +0xAA8 (after DrawFrame) | the step (next update), `bhkCharRigidBodyController::CharacterCallback` / `RotateImpl`, AE 0x140e93d90, 0x140e9f170 | none; ordered by the frame-job join | one value per update; physics time advances only when an update runs |
| Havok simulation time (hkpSimulation +0x24 current, +0x28 psi, +0x30 marker) | the step AE 77851, JobThread, list 4 during the render | Havok internally; interpolation of motion states | world write lock | fixed psi steps already; the marker moves once per update |
| Rigid body transforms and velocities (hkpWorld) | the step; script impulses; cell attach adds and warm start AE 77921 (main thread) | AI raycasts, picks, camera casts, char controllers, `UpdateManagedNodes` | world lock +0xC598 (when `bUseWorldLock`) | consistent inside Havok; the engine reads them any time it holds the read lock |
| Clutter / physics-driven node transforms | collision objects during the step; `UpdateManagedNodesJob` AE 18871 / SE 18441 -> AE 18894 (JobThread, list 4) | the scene cull and the engine draw (next update), CS's capture (next update), scripts | the render-safe gate (1,5); TaskQueueInterface lock | written once per step call; between steps they stand still |
| Ragdoll bone transforms | `UpdateRagdollPostPhysics` AE 41447 / SE 40431 (JobThreads, list 4 after (0,0xD)) | the next update's animation and skinning, the capture | job order; (0,0xD) | one write per update; needs the step of the same update |
| Ragdoll drive targets / step listeners (bhkWorld +0xC530, count +0xC540) | `BShkbAnimationGraph` AE 63587 -> AE 77924 (animation jobs, list 3) | the step's pre/post step calls | lock +0xC5A0; cleared after every step | **must be re-registered each update before the step**; a step without an animation update drives nothing |
| Character controller state (position, velocity, support, state machine) | `UpdatePlayerMovementJob` AE 41445 / `UpdateActorMovementJob` AE 41444 -> AE 37350 (JobThreads, list 3); `PlayerCharacter::Update` special path (main) | `PlayerCharacter::Update` (next update), the camera, AI, Non render-safe AI's 3D placement | world read lock for casts; `MovementControllerNPC` mutex | integrated once per update with the update's delta: movement speed per update is delta-driven, collision response per update |
| Actor `data.location` / angle | movement jobs (list 3) | `PlayerCharacter::Update` and the camera (next update, so camera lags), AI, scripts, CS capture | job order | one update of lag between movement and camera (rel-enginelat.md) |
| Player third-person 3D root | Non render-safe AI's player part AE 40522 (JobThread, list 6, after (1,7)) | the next update's camera (built from the root), the capture | render event (1,7) | moves after the render of the same update |
| `ProcessLists` high/middle/low arrays (+0x30.. +0x90), `runMovement` +0x1E5 etc. | ProcessLists updates (main thread and list 4 jobs) | every per-actor job list | `ProcessLists` spin locks per effect array; job order | per update; actors are split into lists by distance, the low list is round-robin per update |
| HDT-SMP bone transforms | `SkyrimPhysicsWorld::writeTransform` (main thread, +0x9DC hook) | the cull? (no: after it), the engine draw, the capture | its own mutex; TBB task wait | one solve per Main::Update |
| CBPC bone transforms | CBPC update in the task-queue hook (JobThread, list 6) [I] | next update's draw and capture | ConcRT join | one solve per update |

## 7. What the main thread waits on, and what is serial

- The main thread does **no physics step itself** in unpaused play (exceptions: the teleport step AE 40438 and cell-attach warm
  start AE 77921). It waits for physics at three points: `WaitForJobTask(0,0x18)` (+0x2E7, TES animation), `WaitForJobTask(0,1)`
  (+0x8B3, list 1, the terrain LOD), and **`WaitForFrameJobs`** (+0xAAD), which covers lists 2-7: movement, animation, the step,
  ragdoll post physics, Non render-safe AI, task queues (CBPC).
- Serial by construction:
  1. **The serving thread runs the seven lists one after another**, each waiting for the previous list's done event and its
     main-thread / render events. Everything physics-related sits on one chain: list 3 (movement, animation, ragdoll drive)
     -> list 4 (step, managed nodes, ragdoll post physics) -> list 5 -> list 6 -> list 7.
  2. **The Havok step is one job** (single-threaded unless `simType` 3; with 3 it uses one Havok worker by default).
  3. **Ragdoll animation is one job looping over all high actors** (AE 41373).
  4. **List 4 cannot start before the engine render's shadow culls (1,5)**, so the step always starts inside DrawFrame (in
     native: after CS's render half).
- Parallel: per-actor `UpdateActor`, movement, animation, ragdoll post physics and non-render-safe AI jobs fan out to the six
  frame-list workers (every list asks for 6 threads, cpu-scheduling.md), but all of them take the world read lock for casts and
  wait while the step holds it for write.
- **Why many NPCs slow the update:** each high actor adds one movement job (controller casts under the world read lock), one
  animation job, one ragdoll-drive iteration in a serial loop, post-physics and non-render-safe jobs, and more Havok bodies to
  step. The chain is per update, so its length adds to every update the main thread waits for. [I from structure; the
  per-job counts are measured in sched-p3.md]

## 8. Decoupling options

The goal: the main thread's update rate (and input) independent of the engine's physics and actor updates.

### 8.1 Physics tick at a fixed rate, interpolated for display (recommended direction)

- **What.** Run the physics tick (list 3's movement and ragdoll drive for NPCs, list 4's step, managed nodes and ragdoll post
  physics) only on updates where Havok will take a psi step, or at a fixed rate (60 Hz), and keep the main thread's updates
  free in between. CS's snapshot interpolates physics-driven node and bone transforms between the last two physics ticks
  (CS already samples per-frame values and handles movers by event: `MoveEvents`, FrameValues).
- **Why it is cheap in the engine already.** Havok steps in fixed psi steps (section 2.1); an update without a psi step only
  advances the marker. What costs per update is the work around the step: per-actor controller integration, the ragdoll drive
  loop, post-physics bone writes, managed-node updates, and the listener re-registration that ties animation to every step call.
- **Cost / risk.** Medium-high. The player's controller must stay per update (input latency): split the player from the NPC
  movement list. NPC movement at 60 Hz changes AI timing a little (the engine already runs low-process actors at lower rates).
  The listener array is cleared per step: animation must still run before each physics tick, so NPC animation follows the
  physics tick rate too, or the drive targets must be cached. Scripts reading positions see 60 Hz values.
- **Blockers.** Unknown readers of physics-driven node transforms between ticks (scripts, `TESObjectREFR::GetPosition`, AI
  pick); `fMaxTime` changed by users or Display Tweaks (`fMaxTime = 1/fps` makes every update a psi step and removes the
  saving); the Non render-safe AI player 3D move and the camera rely on per-update movement.

### 8.2 Publish body transforms at a fixed point, step off the critical path (the HDT-SMP pattern)

- **What.** Inputs captured at a fixed point (after list 3), the step and its post-physics writes run on workers into a staging
  buffer, and results are applied at a fixed point of the **next** update (before its movement jobs read them).
- **Cost / risk.** High. Adds one update of physics latency. Every Havok reader during the step must lock (`bUseWorldLock` is
  on by default, which helps) and every node write (`UpdateManagedNodes`, `UpdateRagdollPostPhysics`, the collision objects'
  local transforms) must go to staging. Destructors and adds/removes (`bhkWorldM` batching, cell attach/detach, warm start)
  must be deferred to the apply point.
- **Blockers.** The node writes are inside engine code (not one function); SKSE plugins write bones and call Havok directly
  (HDT-SMP, CBPC, PLANCK-style plugins, Precision); `TESObjectCELL` warm start steps on the attaching thread.

### 8.3 Move the frame-job join later (small, low risk)

- **What.** Do not join lists 4-7 at `WaitForFrameJobs`; join them at the top of the next Main::Update (before the save/load
  update and the teleport step AE 40438, the first engine code that can touch physics).
- **Gain.** Only the gap between two updates (the main loop, plugins' `FrameEvent` handlers such as HDT-SMP's readTransform,
  which would then race). Small in native, where the game thread does not present.
- **Risk.** HDT-SMP reads bones in that gap; anything in the main loop reading actor 3D. Low gain; not worth it alone.

### 8.4 Start the step earlier in native (small, low risk)

- **What.** In native, raise set-1 events 5-9 right after the capture (CS controls them already, `SetStageEvent`), so list 4
  starts as early as the snapshot allows. The capture is the only reader the gate protects in native.
- **Gain.** Overlap of the step with whatever the game thread still does after the capture. Check with the stall probe what
  lies between the capture and `AfterRenderHalf` today.

### 8.5 Parallelise the serial pieces (independent of the rate split)

- Ragdoll animation's serial loop (AE 41373) into per-actor jobs; `iSimType 4` (multithreaded Havok) with `iNumThreads` > 1, or
  Havok's jobs on the shared TBB budget (cpu-scheduling.md phase 6). Low-medium risk, shortens the chain the main thread waits
  for, but keeps the coupling.

### SE / AE differences

- The job table, list order, the step, the time setter and the TES cell update are the same code on SE and AE (ids paired
  above). JobThread count: physical cores on AE, logical CPUs on SE (cpu-scheduling.md).
- `bhkWorld` layout: CommonLib moves the tail (from +0xC5D8: cinfo, tau, damping) only from AE 1.7.99; on 1.6.1170 the fields
  used here (+0xC530.., +0xC598, +0xC5A0, +0xC5D8.., +0xC5F9) are at the same offsets as SE. [V the code uses the same offsets on
  AE 1.6.1170; SE offsets I, not decompiled]
- HDT-SMP hook offsets differ (SE +0x56D, AE +0x9DC).

## 9. Open questions

1. Answered (havokq, 4.6): `iSimType` 1, so simType 2 (continuous); the step runs 3 single-threaded `stepDeltaTime` psi
   steps. The multithreaded path is not used.
2. Does any engine reader use Havok's interpolated transform at `currentTime`, or only the psi transform? This decides whether
   physics objects already look smooth above 60 updates/s and how much 8.1's interpolation must add.
3. Who writes clutter local transforms from the bodies during the step (post-step pass, `bhkRigidBody` sync)? Needed for 8.2.
4. CBPC's hook site and thread (stack sample during play).
5. Known high-frame-rate issues [I, community knowledge, not reproduced here]: at `fMaxTime` 1/60 and high update rates
   physics objects visibly move once per psi step; guides and SSE Display Tweaks set `fMaxTime` to the frame time, which makes
   physics cost scale with the update rate. Below 20 updates/s the 3-step cap makes physics run slow and catch up later. Measure
   both in native uncapped (the `ragdolls` config) before choosing 8.1.
6. SE ids for AE 13291's helpers, AE 37350, AE 41306/41370/41373/41374 (partly found through the SE job table: SE 40296,
   40354, 40357, 40360, 40361, 40366, 40370).

## Appendix A. Raw notes

- AE serving table rows (address, function, name): see the dump script output `ae_jobtable.txt` / `se_jobtable.txt` (scratch);
  key rows: Cell animations AE 0x142011b90 -> 0x1406d29d0, SE 0x140640300; Ragdoll post physics AE 0x142011ba0 -> 0x1406d2aa0,
  SE 0x1406403d0; Havok reset AE 0x142011c90 -> 0x1406d3130, SE 0x140640a40; Wait For Shadow Culling AE 0x1406d2800 =
  `WaitForJobTask(1, 5)`.
- Step callers of vtbl slot 0x32: `UpdateExteriorWorldJob` AE 0x1402b1d48, AE 18897 0x1402b4c00 (a twin), AE 18889 +0x7A,
  the warm start AE 77921 (+0x17B, +0x256), nested worlds in the step itself (+0x1D7).
- Settings via name pointer at value+8: `fMaxTime` AE 0x14202c6c0 / SE 0x141e083d0; `uMaxNumPhysicsStepsPerUpdate` AE
  0x14202c828 / SE 0x141e08538; `bUseWorldLock` AE 0x14202c810 / SE 0x141e08520; `iSimType` AE 0x141ffaef8 / SE 0x141dd7c90.
- Step listener add AE 77924 0x140e8a130; only caller AE 63587 +0x3F9 (0x140bb2769).
- HavokWorld lock helpers: EnterRead AE 0x140e8a370, ExitRead 0x140e8a390, EnterWrite 0x140e8a3b0, ExitWrite 0x140e8a3d0.
- Main::Update (AE) call map used: +0x29A StartFrameJobs, +0x2A7 UpdatePlayer, +0x2E7 Wait(0,0x18), +0x741 ProcessLists AE 41391
  (effects), +0x825 TES grid, +0x82F..+0x859 SetJobTaskEvent 1..4, +0x8B3 Wait(0,1), +0x8E6 ProcessLists AE 41390, +0x9DC
  `BSBethesdaPlatform::Update` (HDT FrameSync), +0xA97 DrawFrame, +0xAA8 UpdateTimeManager, +0xAAD WaitForFrameJobs.
- Method: GhidraMCP HTTP (127.0.0.1:8089, read-only: `decompile_function`, `disassemble_function`, `get_xrefs_to`,
  `read_memory`, `list_strings`), capstone over `read_memory` for functions Ghidra has not defined, a byte scan of the unpacked
  AE exe's .text for `call [reg+0x190]` to find every step caller, and the address-library bins for ids.
- No game runs were made for this map; [M] marks cite earlier rounds' measurements.
