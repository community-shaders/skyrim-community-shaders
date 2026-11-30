# rw-b5b: the simulation lane, continued (B5)

Lead `rw-b5b`, branch `rw/b5b` (org_integration ee0687e02), worktree `org-port-worktrees/rw-b5b`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080, native
Vulkan. Follows [rw-b5.md](rw-b5.md) (the multiplexed lane) and [rw-b4.md](rw-b4.md). Ids are Address Library ids, SE / AE.
Marks: **[V]** verified (decompile, disassembly or a run, cited), **[I]** inferred.

## Summary

- **Done: CS reads NPCs once a lane step** (scope item 1). `Simulation::Lane::NpcGeneration()` steps at each sync point when
  decoupled (at every call in lockstep). Grass Collision, Advanced Skin's wetness and DCLF's skin material slots keep their NPC
  rows between lane steps; the player is read on every pass. These were the three captures whose cost grew with the crowd on
  main-only passes (sampled, section 2). The capture's median on a main-only pass at 80 bandits fell from 0.54 ms to 0.17 ms.
  DCLF's frame values no longer re-sample NPC items to settle them between lane steps (section 1.1): the NPC re-samples were 2 of
  every 5 sampling jobs' work, which the main thread waits for at the update's end.
- **Not done: the overlapped lane** (scope item 2). Each of the five races was examined with evidence (section 3). Four of them
  cannot be removed in this round without B3 (writers publish) and changes inside engine code, and the fifth was measured by a new
  probe (`CS_SIM_LANE_WATCH`): seven engine sites read the frame-delta globals inside the lane's tail, among them the NPC world
  pass (AE 41381) and the particle job. Every piece stays in a main pass. Section 3.6 gives the most an overlap of what is left
  could buy (about 1.3-1.7 ms of the 4 ms tail at 80 bandits) and what it needs.
- **Decided: no NPC display interpolation at 60 Hz** (scope item 3, section 4): CS's own default update cap is 60, so a decoupled
  lane at 60 Hz shows NPCs at the cadence default users see today, and the rate setting goes to 240.
- **Tour gaps covered** (scope item 4, section 5): new test steps `talk` and `fasttravel`, config `lane-tour2` (fast travel through
  Game.FastTravel, a dialogue, the sky with time sped up, a look turn with the HUD), uncapped at 360-400 passes a second.
- **Numbers**: section 6. **The main rate still falls with the NPC count**: what is left of the fall is the lane pass itself (its
  frame-job tail grows with the crowd) and plugin work on every pass (HDT-SMP, CBPC). The user's goal needs the overlap.


## 1. Design: NPC rows once a lane step

NPCs change only in the lane step: the lane's jobs (AI, movement, animation, Havok, the world pass) and Main::Update's NPC calls
run only on lane passes (rw-b5.md 1.4). A main-only pass reads NPC state that did not change since the last sync point.

- **`Simulation::Lane::NpcGeneration()`** (`src/Simulation/Lane.{h,cpp}`): decoupled, it steps at each sync point (the frame-job
  wait of a lane pass, where `CSL1` is sent); in lockstep, without the lane, or on other runtimes it steps at every call, so a
  capture keeps nothing. Main thread.
- **Where a capture refreshes**: at the first capture after a sync point, so the rows are those of a complete lane step (lists 4-7
  done: worlds, bodies). The lane pass's own capture runs before its lists 4-7 and reuses the rows of the step before. Paused
  passes run no lane step and keep the rows.
- **The player** is read on every pass in all three: the player is the main iteration.
- **What changes on a main-only pass anyway, and how it shows**: the console, Papyrus and the player's actions can change an NPC
  between lane steps (a `placeatme` on a main-only pass, an equip by the player). The change reaches these three captures at the
  next lane step, at most one period (16.7 ms at 60 Hz) late. Nothing they keep is dereferenced between reads: Grass Collision keeps
  world positions and radii, the wetness block keeps the actor pointer only as a key (as before).

| Capture | Before | Now |
|---|---|---|
| Grass Collision (`src/Features/GrassCollision.cpp`) | every pass: each high actor's handle, position, collision bodies (`BodiesOf`, `StillOf`'s parent walk with reference counts), each body's centre of mass | NPCs within the range plus 512 units: position and body centres and radii read once a generation; every pass only adds the camera offset, the distance cut and the sort. The player every pass. The body cache's prune runs only on NPC reads. |
| Advanced Skin wetness (`src/Features/Skin/Runtime/Wetness.cpp`) | every pass: `ForAllActors`, each actor's stamina, water and fade | NPC entries read once a generation, with the fade of the game time since their last read; reused in between. The player every pass. |
| DCLF skin material slots (`Integrations/AdvancedSkin/SkinMaterials.cpp`) | every pass: `KeyOf` on every actor-owned slot (shader property, material, textures) | walked when the generation steps, a slot joins or waits for a view, Skin's revision or the device changes, a texture moved, or every 60 captures at least (so Skin keeps observing its geometry while paused). The per-slot refresh is by captures since its last resolve. |

### 1.1 DCLF's settling re-samples

DCLF's frame values sample a mover when a writer pushed its key, and again on the next jobs so previous transforms and palettes
settle: the last job's keys come due once more, and every mover whose sample changed something is owed one more sample. With the
lane, the NPCs' keys are pushed once a lane step, so their settling re-samples land on the main-only passes after it. In crowd-anim
at 80 bandits (16 CPUs, item-1 build), the sampling jobs listed, by position after a lane pass: the lane ticket 2,643 items (p50),
then 2,676, 2,676, 1,614, 272, 272. Only the first job after the sync point can see new NPC state; the next two read the bytes the
first read.

`FrameValues` (`Core/Gpu/FrameValues.cpp`, `MarkDue`): a sampling job records whether its ticket is a decoupled main-only pass and the
NPC generation then. When it and the job before are main-only passes of one generation, the settling re-marks (the last job's keys
and the owed keys) are kept only for movers and roots under the player (a parent walk to the owner); the rest are counted as skipped
(`dclf.stats`: "NPC settling re-samples skipped"). New keys, new plans, every-frame movers, the third-person hide and RaceMenu's
partition watch are unchanged. pose-watch (`dP2`): the guard's palette sampled 119 times a second instead of 240, changed 60 times
in both (no change lost); the player's sampled and changed in all 461 passes; about 1,100 re-samples skipped a frame.

### 1.2 The main tick's order: the copy group is joined first (fix)

Flagged by the director after cleanup-core. `MainTick` runs its AddFirst callbacks before the Add ones, and the update's copy group
(DCLF's sampling job and the other members) was joined in an Add callback (`UpdateEndAtTick`). In an update with frame jobs that
is harmless: the group's end releases stages 5-9, the lists wait for it, and `WaitForFrameJobs` returns only after them, so the group
is done at the tick. In an update without frame jobs, the lane's main-only pass, the group starts at once and can still be reading
when the tick starts. The AddFirst callbacks then wrote what it reads: the lane's sync point runs the player's 3D update
(`Player3D`: the player's worlds, palettes and keyframed bodies; the player's movers are sampled in every job) and SideEffects runs
the deferred shared particle job (DCLF samples camera-facing particles in every job). That race came with rw-b5's lane.

Fixed: `MainTick::AddFront` (one callback, before every AddFirst one) and `Snapshot` registers the copy group's join there
(`CopyGroup::JoinAtUpdateEnd`, idempotent; `UpdateEndAtTick` finds it joined). Nothing at the sync point or in the AddFirst
callbacks now runs beside a group of the same update. The main thread's wait for the group moves from after the AddFirst callbacks
to before them; the group's work is the same.

## 2. Where the main-only pass's NPC cost was

Stack samples of the main thread (scratchpad `sampler.py`, 2 ms interval, 6 s at each mark), crowd-anim, base ee0687e02, inclusive
time a pass at n0 and n80 (`incdiff.py`), main thread only:

| Function | n0 | n80 | growth |
|---|---|---|---|
| `MainUpdate_DrawFrame` (capture, game frame, publish) | 689 us | 1,263 | +574 |
| `Snapshot::Build` (the capture) | 200 | 480 | +280 |
| `GrassCollision::Capture` | 30 | 255 | +225 (bodies 170, `StillOf`'s reference counts 114) |
| `RenderThread::GameFrame` | 417 | 650 | +232 (the UI job wait on lane passes +111) |
| DCLF `CaptureShadingFields` (Advanced Skin's slot keys) | 45 | 96 | +51 |
| `Skin::CaptureWetness` | 62 | 81 | +19 |
| hdtsmp64.dll (any frame in the module) | 268 | 396 | +128 |
| cbp.dll | 86 | 106 | +20 |

The rest of the DrawFrame growth is the frame-job wait inside the game frame on lane passes and DCLF's sampling kick. HDT-SMP and
CBPC hook Main::Update itself (rw-b4.md section 5) and read every actor on every pass; that is their code (section 8, open item 3).

## 3. The overlapped lane: the races, one by one

The target (rw-b5.md section 8): the lane step's frame jobs run on the host threads beside the main-only passes that follow a lane
pass, and the next lane pass joins them. The part of a lane pass that could overlap is its frame-job tail: lists 4-7 after CS raises
stages 5-9, which the main thread waits for at `WaitForFrameJobs` (W6). At 80 bandits, 16 CPUs, W6 is 4.0-4.1 ms of a 6.8-7.0 ms
lane pass. Lists 2-3 already run beside the lane pass's own capture and are joined at the game frame's UI job wait (W3).

Tail jobs at 80 bandits, lane passes, mean per pass (stall probe, rw-b5's `t-dec-16`): Cell animations 1,344 us (the Havok step and
the animated references) beside Ragdoll post physics 976; list 5: Particles 395, the AI managers 130, Garbage, Ref movement and Sleep
a few each; Non render-safe AI 1,014 (the NPC world pass, fanned out per actor); Animated cell object update 154; Post process 15
(task pool, SKSE tasks, Papyrus); VM render-safe 3, IO 8; list 7: Face morphing 63. Sky, shared particles and grass already run on
the main thread at the frame-job wait in native (`SideEffects::AtFrameJobsJoined`).

### 3.1 Race 1: CS's capture beside the lane's writers

- What a main-only pass reads that the tail writes [V]: NPC bone worlds and keyframed bodies (the world pass in Non render-safe AI,
  rw-b4.md 2.1 and 4; this round's lockstep identity run again found 0 mismatches in 37.3M world compares at the sync point, so
  the worlds change there), animated cell objects and Havok-driven clutter (Animated cell object update, the `havok-node` writer),
  particle systems (Particles; DCLF samples camera-facing particles every ticket), NPC-attached lights (moved by the world pass;
  Light Limit Fix and the shadow light selection read their worlds), face geometry (Face morphing; DCLF's face snapshots read it).
- The engine's own cull (Main::Update +0x951..+0x9BF) walks the scene graph's bounds on every pass.
- Removed in this round: the three captures that read NPCs on every pass (section 1). DCLF's frame values sampling reads only movers
  named by move keys, which come from the writers' hooks.
- Not removable here: an overlapped tail would still race the cull, DCLF's due movers (the tail's own keys, the settle keys of the
  lane ticket, the every-frame particle movers), the light walks and the face snapshots. Removing it needs B3's writers publishing into
  CS-owned records (rw-b3.md; its collect mode was removed by cleanup-core, observe mode remains) and the tail's move keys held until the sync
  point. **Kept in a main pass.**

### 3.2 Race 2: the player's update beside Papyrus, the task pool and SKSE tasks

- Post process (SE 38136 / AE 39092, decompiled [V]): waits 0:14, claims the render-unsafe bit, runs AE 36588 (the task pool pump
  with SKSE's `AddTask` delegates and the queued reference enables), then `SkyrimVM::ProcessPostRenderCalls` and the VM's job list 1.
  VM render-safe (SE 38117 / AE 39073) pumps Papyrus' queue; IO (SE 38128 / AE 39084) attaches loaded 3D under the bit; Garbage
  (AE 39077) runs the garbage collector and `NiObject::ProcessDeferredReleases`.
- Beside them a main-only pass runs, before its mask claim at +0xC4: `PlayerCharacter::ProcessQueuedMove` (AE 40438 at +0x6E: the
  player's queued teleport, a cell change), BGSDynamicPersistenceManager (AE 15332), BGSSaveLoadManager (AE 35772 at +0x9A, inside
  Havok's batch counters AE 77905 / 77906) [V, disassembly of AE 36564]; then `PlayerCharacter::Update`, the console queue and the UI
  pump.
- These jobs are short (about 30 us together) and could run at the sync point on the main thread, as the engine's paused path already
  runs Papyrus, the IO step and the task queues inline (main-loop.md 1.5, 1.6). That removes the race and puts their time back on the
  main thread. Removable; not done, because races 1, 3 and 5 keep the tail in a main pass anyway.

### 3.3 Race 3: the Havok world (the player's controller beside the NPC step)

- The step (Cell animations, SE 38111 / AE 39067) holds the world's write lock (`bhkWorld+0xC598`) for the whole step
  (physics-movement.md 4.5 [V]). Body setters take the same lock: `bhkRigidBody::SetPositionAndRotation` (vfunc 0x1B8, AE
  0x140e92eb0) brackets `hkpRigidBody::setPositionAndRotation` with `HavokWorldEnterWrite` / `ExitWrite` [V decompile], and the
  keyframe path (`bhkCollisionObject` slot 0x2C, AE 0x140e97540, then AE 78100) sets bodies through it. The player's controller casts
  take the read side.
- So the player's movement beside the step would wait for it: overlapping the step with the player's update buys nothing, and the
  controller's own writes were not proven to lock. Ragdoll post physics (SE 38112 / AE 39068) waits 0:D and writes the actors' 3D root
  locals, the player's included in decoupled mode (only the player's animation, movement and 3D update are suppressed in the jobs).
  **Kept in a main pass.**

### 3.4 Race 4: the stage reset

- Main::Update resets every stage event at its start: AE 69510 at AE 36564 +0x3E, SE 68163 at SE 35565 +0x1E [V, disassembly]. The
  tail waits on set-1 events (1:5-1:9 from CS's game frame) and on set-0 events between jobs (0:D, 0:14). A main-only pass's reset
  would strand them. Removable by skipping the reset while a tail runs and running it at the join, before the next lane pass's
  StartFrameJobs. Not done, with the rest.

### 3.5 Race 5: the frame-delta global (measured)

- The lane writes its step's time into `BSTimer.delta`, `realTimeDelta` and `Main::QFrameAnimTime` for its span (rw-b5.md 1.2).
  Overlapped, a main-only pass would write its own (UpdateTimeManager) while the tail reads them.
- **Probe** (`CS_SIM_LANE_WATCH=1`, new): hardware data breakpoints (DR0-DR2, read or write, 4 bytes) on the three globals on all
  165 threads but the main one, counted by the instruction after the access while the main thread waits at a lane pass's frame-job
  wait. crowd-anim (`watch1`, 4,639 windows), the readers inside the tail [V]:

| Instruction (AE) | Function | Global | Hits |
|---|---|---|---|
| 0x1402c747c | `UpdateParticleSystemManagerJob` (AE 19206; the Particles job's per-system job) | QFrameAnimTime | 25,479,074 |
| 0x1407716b7 | AE 41381 (SE 40367), Actor anim SG: Non render-safe AI's per-actor job (the NPC world pass) | delta | 482,947 |
| 0x140433166, 0x14043322a | AE 26998 | delta | 286,710 + 201,879 |
| 0x1402b4ca9 | AE 18898 (beside the Dynamic node pass, AE 18889) | delta | 115,844 |
| 0x1407c878a | AE 43690 | delta | 91,696 |
| 0x1406eb6fd | AE 39457 | delta | 5,614 |

- Cell animations reads QFrameAnimTime once, at its start (an argument of AE 0x14019c0f0) [V decompile], so it is not in the list.
- So the NPC world pass, the particle job and four more read the delta live inside the tail. Overlapped, they would step by the
  main pass's delta (2-3 ms) instead of the lane's (16.7 ms). Removing it means patching these seven reads to a lane-owned copy (a
  code cave per site, since CS's copy is out of RIP range) or giving the jobs the time at their start. **Kept in a main pass.**

### 3.6 What an overlap could still buy

With race 3 kept (the main-only pass joins the Havok step and Ragdoll post physics before its player update) and race 2 handled by
running Post process, VM render-safe, IO, Garbage, Ref movement, Sleep, Face morphing and Poll controls at the join on the main
thread, the part left to overlap is list 5's AI managers, Particles (if race 1 is handled for particles), Non render-safe AI and
Animated cell object update: about 1.3-1.7 ms of the 4.0 ms tail at 80 bandits, less the jobs moved to the main thread (0.1 ms,
0.5 ms with Particles). That needs races 1 and 5 removed for those jobs first. Open item 1.

## 4. NPC display interpolation (scope item 3): not needed at 60 Hz

- What a render shows today: NPC poses change once a lane step. pose-watch decoupled, uncapped (`dP`, this round): the player's
  local and world changed in all 288-311 passes a second, the watched NPC's in 59-60 a second, its longest unchanged time about 20 ms;
  DCLF sampled the player's palette in every pass.
- CS's own default "Update Rate Cap" is 60 (render-thread-handoff.md section 3, step 7). With the default cap every pass is a lane pass
  and every system, NPCs included, steps at 60 Hz. A decoupled lane at its default 60 Hz therefore shows NPCs at the cadence that
  CS's default users see today, while the player and the camera step at the main rate (and late look moves the camera at the render
  rate). It is not a regression against the default.
- Users who uncap updates for a high refresh display set "NPC Simulation Rate" up to 240 Hz.
- Interpolating would need two tagged lane steps per NPC on the render side (B3's records, decision 298), blended palettes and rows per
  render in the frame values' upload job, and previous-frame inputs for motion vectors that follow the blend (rule 9). That is B3
  work. **Decision: not built this round; open item 4 for users who uncap updates and keep the lane at 60.**

## 5. Tour (scope item 4)

New test steps (`src/Testing/Commands.cpp`): **`talk [n]`** moves the player beside the n-th nearest living, non-hostile person
(race keyword ActorTypeNPC) in the player's cell and activates it, which opens its dialogue; **`fasttravel [name]`** calls
`Game.FastTravel` (through the script VM, the map's own path: fade, travel time, loading screen) to the persistent map marker of the
player's worldspace whose name contains `name`. Config **`lane-tour2`** (uncapped): fast travel from Whiterun to Riverwood, a dialogue
there, `set timescale to 2000` with a shot of the sky, a look turn with the HUD's compass.

| System | Steps at | Looked at | Verdict |
|---|---|---|---|
| Fast travel (map path) | lane step (Papyrus queues it; the move runs at the next pass's `ProcessQueuedMove`) | `dT2` `fasttravel`: Riverwood's gate after the loading screen, the HUD's compass, the player in place | right |
| Dialogue | the Dialogue Menu pauses the game: paused passes, no lane step | `talk`: the activation reached a unique person (Hilde, Riverwood, `F2-dT2`) with the player moved beside her, but no Dialogue Menu opened; she walked on | not covered: the harness does not yet open a dialogue (open item 7) |
| HUD menu advance (compass, bars) | lane step (UI job) | `hud-turn` during a 30-count look turn at about 380 passes a second: compass and markers drawn, consistent with the view | right; the HUD advances at 60 Hz as at CS's default cap |
| Sky (`Sky::Update`) | lane step (SideEffects runs the deferred Sky job at the frame-job wait of a lane pass) | `sky-fast` at timescale 2000: clouds and light consistent | right |
| Grass and its collision | grass fades at the lane step; Grass Collision reads NPC bodies once a lane step, the player every pass | Riverwood's grass in every shot; the player's grass bends at the main rate | right |
| Shared particles, interface effects, screen splatter, ImageSpace modifiers | lane step | lane-combat `fight` (blood decals, the destruction level-up text), lane-tour | right |
| The player's face morph | lane step (Face morphing, list 7) | not visible in third person in these shots | at 60 Hz, as at the default cap |

Nothing was moved back to the main iteration: each of these runs at 60 Hz exactly as with CS's default update cap, and the main
iteration's player, camera, input and capture are unaffected.

## 6. Numbers

/O2, native Vulkan, `crowd-anim` (stall probe on, uncapped, 40 and 80 melee bandits placed), every run with no compiler running
and `cpu_load` clean (no saturation, other processes 3-5 CPUs). Rates are Main::Update passes a second (main iterations) over each
segment without 30 passes at each end (`summ.py`); "main-only p50" is the median main-only pass, "lane" the mean lane pass. Stage
`rw-b5b` is the final branch (org_integration 5a6626060 merged, the copy group fix, the settle skip); `rw-b5b-base` is ee0687e02
built in this worktree before any change. Back to back, in the order listed.

| 16 CPUs | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| branch, decoupled (`tF` 1) | 509/s (main-only p50 1.49 ms, lane 4.89) | 395/s (1.73, 6.14) | 368/s (1.82, 6.38) | -28% |
| base ee0687e02, decoupled (`tF` 2) | 498/s (1.52, 4.75) | 364/s (1.98, 6.12) | 309/s (2.35, 6.66) | -38% |
| base ee0687e02, decoupled (`tF` 3) | 496/s (1.54, 4.76) | 360/s (2.04, 6.04) | 315/s (2.32, 6.56) | -37% |
| branch, decoupled (`tF` 4) | 512/s (1.45, 4.91) | 369/s (1.81, 6.43) | 314/s (2.00, 7.14) | -39% |
| branch, lockstep (`tF`) | 265/s (lane 3.77) | 196/s (5.10) | 160/s (6.26) | -40% |
| base, lockstep (`tA`) | 268/s (3.72) | 204/s (4.89) | 169/s (5.92) | -37% |

| 4 CPUs (`run.affinity=4`) | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| branch, decoupled (`tF`) | 308/s (1.87, 7.95) | 175/s (2.86, 10.56) | 128/s (3.82, 11.39) | -58% |
| base, decoupled (`tF`) | 264/s (2.21, 8.43) | 172/s (3.09, 10.48) | 127/s (3.83, 11.48) | -52% |
| base, decoupled (`tA`) | 286/s (2.10, 7.98) | 167/s (3.14, 10.57) | 114/s (4.00, 12.06) | -60% |
| branch, lockstep (`tF`) | 158/s (6.34) | 105/s (9.51) | 85/s (11.73) | -46% |
| base, lockstep (`tA`) | 154/s (6.49) | 104/s (9.62) | 80/s (12.44) | -48% |

Reading:

- **The main-only pass**: its median at 80 bandits is 1.82-2.00 ms against the base's 2.32-2.35 (16 CPUs), and its growth from 0 to
  80 bandits is 0.33-0.55 ms against 0.78-0.83. At 80 bandits the capture is 0.25 ms against 0.49 (mean, main-only passes). What is
  left of the growth is HDT-SMP and CBPC on every pass (section 2), the first main-only pass after each sync point (it reads the NPCs:
  the capture's mean there is about 0.3 ms above its median), and DCLF's texture transform kick (open item 4).
- **The main rate at 80 bandits** is 314-368 against 309-315 (16 CPUs). The spread between the branch's two runs is the lane pass:
  Cell animations 1,640 against 1,164 us and Ragdoll post physics 1,304 against 849 between them (`cmp.py`), the Havok step of the
  placed crowd, which varies from run to run; base runs vary less here (6.56-6.66 ms). The main-only pass is cheaper in both.
- **The main rate still falls with the crowd**: -28% to -39% at 16 CPUs against the base's -37% to -38%. Of the fall, the lane pass
  is 60 a second x 1.5-2.2 ms of growth (9-13% of the main thread's time) and the main-only pass's remaining growth is the rest.
  Flat needs the lane step off the main thread's time (section 3).
- **At 4 CPUs** the main-only pass's growth (1.9 ms) is mostly the copy group's join at the update's end (`cs.main_tick` 0.48 ->
  1.24 ms on main-only passes in `tA`): the sampling job and the render thread share the 4 CPUs with the main thread. The settle skip
  cut the job's NPC work (section 1.1); the main rate is within run noise of the base at 80 bandits and above it at 0 (308 against
  264-286).
- **Lockstep** matches the base within run noise at 16 and 4 CPUs.
- The intermediate builds (item 1 alone, `tA`; with the settle skip, `tC`) gave 305-307 a second at 80 bandits against the base's
  309-313 in their pairs, with the lane pass 0.4-0.6 ms longer from the same Havok-step variance.

## 7. Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`, AE unless marked, native Vulkan unless marked. Stages `rw-b5b` (the branch, restaged
per build), `rw-b5b-base` (ee0687e02), `rw-b5b-se` (SE), deleted at the end. "Uncapped" is `game.uncapped` with "Update Rate Cap" 0.
Lightness failures are against the old reference shots (being regenerated); the shots were looked at and compared with d3d11.

| Config | Build | Label | Result |
|---|---|---|---|
| crowd-anim, main thread sampled at n0 and n80 | base | `smp-base` | passed; section 2 |
| crowd-anim, `CS_SIM_LANE_WATCH=1` | probe | `watch1` | passed; section 3.5 |
| crowd-anim timing, 16 and 4 CPUs, decoupled and lockstep | item 1, then final | `tA-*`, `tC-*` (partial), `tF-*` | section 6 |
| lane-tour2 | probe build, talk fixes | `t2a`, `dT2`, `dT2b`, `F-dT2` | passed: fast travel to Riverwood with its loading screen, sky, HUD turn; the talk step found a chicken (`t2a`), a generic labourer with no dialogue (`dT2`, `dT2b`: the player moved beside him and he turned to the player), then no unique person in the player's cell (`F-dT2`); with any high actor (`F2-dT2`) it activated Hilde, but no Dialogue Menu opened |
| pose-watch, `CS_POSE_BACK=capture`, uncapped | item 1; settle skip; final | `dP`, `dP2`, `F-dP` | passed; player sampled and changed every pass (288-461 a second), the guard's pose 59-60 a second; 0 world and 0 local mismatches (35.7-36.4M worlds); `F-dP`: NPC palette samples 120 a second for 60 changes, 1,062 settle re-samples skipped a frame |
| lane-combat, uncapped | item 1; final | `dC`, `F-dC` | passed; hits on the player, on others, by projectiles; shots show the fight and the ragdolls |
| lane-tour, uncapped | item 1; final | `dT`, `F-dT` | passed; every shot right (walks, journal, save and load, Dragonsreach, Whiterun) |
| ragdolls, stall-walk, first-person-switch, `CS_POSE_BACK=capture`, uncapped | item 1; final | `dR`, `dS`, `dF`, `F-dR`, `F-dS`, `F-dF` | passed, except first-person-switch on lightness only (the base fails the same, rw-b5.md 5); ragdolls 12 world mismatches (equipment after the pass, as rw-b4); stall-walk and first-person-switch 0 |
| pose-watch, ragdolls, first-person-switch, stall-walk, lockstep, `CS_POSE_BACK=capture` | item 1 | `L-*` | passed (first-person-switch: lightness only); 0 world mismatches outside ragdolls' 16 equipment attaches, 0 local; every pass a lane pass |
| pose-watch, ragdolls, lockstep, capture | final | `F-L-pose-watch`, `F-L-ragdolls`, `F2-L-ragdolls` | passed: 0 / 37.1M world and 0 / 1.89M local mismatches (pose-watch); ragdolls 12 of 19.5M worlds (equipment after the pass), 0 local. `F-L-ragdolls` never loaded within 120 s while the merged shaders compiled under other sessions' builds; the rerun passed |
| quick, four modes (capped) | final | `F-Q-*`, `F2-Q-guest` | d3d11, native Vulkan, native D3D12 passed; guest timed out at shaders-ready (300 s, the merge's shaders compiling), passed with 700 s. An uncapped quick (`Q2-native-vulkan`, item 1 build) shot 60 passes after world-ready, inside the load's fade-in (dark, HUD dimmed too): uncapped passes outrun frame counts |
| SE 1.5.97 quick (d3d11, native Vulkan), uncapped | probe build; final | `se-*` | d3d11 passed; native failed only its AE shot reference (SE's own scene behind CS's first-start dialog, as in rw-b5); the lane ran decoupled (1,806 main-only passes of 1,946). Final build: d3d11 passed; native did not save its shot within 60 s under the CS first-start menu (open item 6) |
| `-DSC_UNITY_BUILD=OFF` | final | `build/NoUnity` | every changed file compiled alone (GrassCollision, Wetness, SkinMaterials, FrameValues, DrawsFrameValues, Lane, Commands, SwitchRegistry, MainTick, Publication): no warning; objects only, no link |

## Decisions made by the agent (to confirm)

1. **NPC rows are refreshed at the first capture after a sync point**, not at the lane pass's own capture: the lane pass captures
   before its lists 4-7, so its NPC state is half a step; after the sync point it is a complete step. Paused passes keep the rows.
2. **The player is read on every pass** in every capture that keeps NPC rows, and DCLF keeps settling the player's movers between
   lane steps: the player is the main iteration.
3. **Grass Collision keeps NPCs within its range plus 512 units** at the refresh, so an NPC that enters the range between two lane
   steps (the camera moved) shows at the next step.
4. **Advanced Skin's material slots are walked at least every 60 captures** even without a lane step, so Skin's geometry entries
   (pruned after 600 frames unseen) stay observed while paused.
5. **DCLF's settling re-samples are skipped only between two main-only passes of one NPC generation**, and only for movers and roots
   not under the player. Lockstep, guest-style capped play and the first job after a lane step are unchanged.
6. **The overlapped lane is not built** (section 3): races 1, 3 and 5 keep the tail in a main pass; race 5 was measured, not assumed.
   What an overlap could still buy without B3 is about 1.3-1.7 ms of a 4 ms tail at 80 bandits (section 3.6).
7. **No NPC display interpolation at the default 60 Hz** (section 4).
8. **Nothing that steps at the lane rate moved back to the main iteration** (section 5): each runs at 60 Hz as at CS's default cap.
9. **The copy group is joined before every other main-tick callback** (`MainTick::AddFront`, section 1.2), the order the director
   asked to check.
10. **`CS_SIM_LANE_WATCH` stays** as a diagnostic (it only counts), for the overlap's race 5 work.
11. **The base is ee0687e02's build from this worktree** (stage `rw-b5b-base`, built before any change), with the same shaders
    and DLLs as the branch's stage.

## Open items

1. **The overlapped lane.** Needs, in order: B3's writers publishing NPC rows into CS-owned records so the capture reads none of the
   tail's writes (race 1); the tail's delta readers given the lane's time (race 5: the seven sites of section 3.5, by code caves or a
   per-job time); Post process, VM render-safe, IO, Garbage and Face morphing run at the join on the main thread (race 2); the stage
   reset skipped while a tail runs (race 4). The Havok step stays joined before the player's update (race 3). Gain: section 3.6.
2. **The lane pass grew 0.4-0.5 ms in back-to-back runs at 16 CPUs** (7.1-7.3 against 6.6-6.7 ms at 80 bandits), from slower lane
   jobs (Detection, Actor animation, Cell animations, Non render-safe AI 10-20% longer). The lane pass's capture is 0.34 ms shorter,
   so its DCLF game half starts earlier, beside lists 2-3. Inferred cause: CS's game-half work and the lists then share the CPUs
   (cpu-scheduling.md's question); not confirmed. At 4 CPUs the lane pass was shorter (11.5 against 12.1 ms).
3. **HDT-SMP and CBPC on every pass**: hdtsmp64.dll grows 268 -> 396 us a pass from 0 to 80 bandits (no test NPC wears SMP physics),
   cbp.dll 86 -> 106. They hook Main::Update itself. `CSL1` is there for them to step NPCs at the lane rate.
4. **DCLF's texture transform kick** (`FrameStartRegistered`, the TextureTransforms pool's frame start) reads every texture
   transform entry on every pass: 240 us at n0, 296 at n80, on the main thread. Its controllers step in the lane's Cell animations;
   between lane steps the values do not change unless Main::Update's buffer flip matters. Not touched.
5. **NPC display interpolation** for users who uncap updates and keep the lane at 60 Hz (section 4).
6. **SE shots**: SE's runs still open on CS's first-start dialog over its own scene (as in rw-b5). The final build's uncapped SE
   native quick (`se-native-vulkan`, second round) did not save its shot within 60 s while the CS menu held the game paused (rw-b5's
   open item 8 again, 1 of 2 SE native runs this round); d3d11 passed.
7. **Dialogue is not driven yet**: `talk` activates a unique person beside the player, but no Dialogue Menu opened in the run (the
   person walked on). Activation from behind, or a person busy with a package, may need the player to face them, or a quest-free
   speaker such as a vendor.

## Proposed decision-log line

302 (or next). **rw-b5b: CS reads NPCs once a lane step; the overlapped lane's races measured** ([rw-b5b.md](rw-b5b.md)).
`Simulation::Lane::NpcGeneration` steps at each sync point; Grass Collision, Advanced Skin's wetness and DCLF's skin material slots
keep their NPC rows between lane steps, and DCLF's frame values skip NPC settling re-samples between two main-only passes of one
step (the player is read every pass). The update's copy group is joined before every other main-tick callback (`MainTick::AddFront`),
since a main-only pass's group could still read the player's rows when the lane's sync point updated the player's 3D. The overlapped
lane is not built: the capture beside the tail's writers, the Havok step beside the player's controller and the tail's live reads of
the frame delta (seven sites, measured with `CS_SIM_LANE_WATCH`) keep the tail in a main pass until B3's published records exist.
No NPC display interpolation at the default 60 Hz. New test steps `talk` and `fasttravel` and the config `lane-tour2`.
