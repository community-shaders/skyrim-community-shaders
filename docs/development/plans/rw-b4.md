# rw-b4: versioned NPC state (B4)

Lead `rw-b4`, branch `rw/b4` (org_integration 824b2913f), worktree `org-port-worktrees/rw-b4`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080. Spec:
[read-window-elimination.md](read-window-elimination.md) 3.3, B4 and Q8-Q10. Follows [rw-b3.md](rw-b3.md) (decision 298). Ids are
Address Library ids, SE / AE. Marks: **[V]** verified (decompile, disassembly or a run, cited), **[I]** inferred.

This round: the design, a first measuring slice in lockstep (`Simulation::PoseBack`, off by default), the Q10 probe, and the B5
blockers.

## Summary

- **Design (section 2).** The back copy holds what the lane computes that game logic never reads: bone **locals**, 48 bytes per
  mapped bone (about 1.5-1.8 KB an actor), written by the pose write, redirected at its leaf (SE 62933 / AE 63856, which covers
  the generate and the ragdoll post step). The **world pass is moved, not redirected**: it runs every object's
  `UpdateWorldData`, which also drives keyframed Havok bodies, flattened trees and face animation, so it stays the engine's and
  runs at the sync point on the front, after the back locals are copied in. Structural edits keep the mask: the lane's jobs hold
  their bits, so gated edits queue to the task pool, which drains at the sync point; the direct ones are listed (2.5).
- **Slice (section 3).** `Simulation::PoseBack`, `CS_POSE_BACK=capture|redirect`, off by default (no hook). In lockstep, over
  pose-watch, ragdolls, first-person-switch, stall-walk and crowd-anim: **0 world mismatches in 0.57 billion compares** (0.60 billion in redirect
  mode) outside equipment attached after the pass (15 in ragdolls), and **0 local mismatches** outside new actors' equipment nodes at 3D load
  (175 of 17.9M in crowd-anim). Redirect mode (the pose write writes only the back) passed all five; its only foreign writes are
  those equipment nodes, which it keeps as today. Cost per actor at 40 and 80 placed actors: pose-write capture 3.6-3.7 us a
  write, the locals' copy about 1-2 us; the engine's world pass, which B5 adds to the sync point, 24-26 us.
- **Q10 (section 4): the front.** Keyframed bodies are set at the world pass from the live bone worlds (probe: 91-99% of moving
  keyframed bodies at this update's bone world, mean 0.01-0.07 units, velocity = the bone's motion). Hit detection (projectile
  casts, the crosshair pick) reads the bodies, so it reads the pose of the last world pass. Melee hits read no bodies.
- **Readers (section 6).** Every measured call of `CalculateLOSLocation` and `GetLookingAtLocation` on an NPC (265,000 in
  crowd-anim) read the actor's **last** update's pose: today's game logic already reads what B4 calls the front.
- **Plugins (section 5).** CBPC detours Main::Update's entry (not the Post process job), HDT-SMP reads after Main::Update and
  writes at +0x9DC; both work on the front at the main rate. The copy must write only what the lane produced.
- **B5 blockers (section 8), largest first:** Main::Update's own NPC work (projectiles), the shared Havok world and its lock,
  the main-loop plugins (lockstep by default with them), the world pass's cost at the sync point, animation events that create
  projectiles, direct structural edits, rare pass callers, the clocks, the mask's bits.
- **Numbers.** Switch off: the branch matches 824b2913f back to back (crowd-anim, 4-CPU census). Switch on, the slice's
  diagnostic sync (a full walk and compare, 0.9-3.7 ms an update on the main thread) costs 25-44% of the crowd's update rate;
  B5 keeps only the locals' copy of it.

## 1. The engine's pose writers, corrected

The plan named two choke points: the generate's write of bone locals and a world pass in Cell animations. B3 moved the world
pass to Non render-safe AI. This round adds three corrections [V, Ghidra AE and SE, and the slice's runs]:

1. **The pose write has more than one caller.** `FUN_140bc2fe0` (SE 62933 / AE 63856) writes, per mapped bone, a rotation built
   from the pose's quaternion and the translation: 12 floats (48 bytes) at the node's local (+0x48, rotate then translate at
   +0x6C) or, for a `BSFlattenedBoneTree` bone without a node, at its entry's start. It never writes the scale (+0x78). Callers:
   the generate (SE 62644 / AE 63589, in the animation job, list 3) **only for a graph whose ragdoll is not in a Havok world**;
   otherwise the behaviour graph step listener's post step (SE 62622 / AE 63563) writes the locals, on the thread running the
   Havok step (Cell animations, list 4). Rare other callers: AE 63566, 63568, 63572 (SE 62625, 62631 found).
2. **The world pass is gated.** SE 36951 / AE 37976 runs the 3D root's `UpdateDownwardPass` (vfunc 0x160) with
   `{clock, 0x2001}` only while Non render-safe AI's counter (SE 517635 / AE 404167; raised by SE 40365 / AE 41379 around its
   actor list and the player's 3D update) is non-zero, or while a save loads (`BGSSaveLoadGame` +0x340 bit 1). Otherwise it only
   sets actor +0xE8 bit 0 (SE +0xE0). Its caller in the animation job is `Actor::UpdateTrackingAfterAnimation` (SE 36372 /
   AE 37363); the flagged update runs from SE 36380 / AE 37371, called only by SE 40367 / AE 41381 (Actor anim SG). Other callers:
   `Actor::ClearDeathState` (SE 36605 / AE 37613) and `Actor::UpdateAnimation` (SE 36370 / AE 37361).
3. **The pass sets the keyframed bodies.** In it every bone with a `bhkBlendCollisionObject` at blend 1 sets its Havok body at
   the bone's new world, with the bone's motion as velocity (flag 0x2000, "use velocity"; section 4).

Also: `Job_Ragdoll_post_physics`' per-actor update (SE 40362 / AE 41447) writes no bone; it writes the 3D root's local from the
reference's position (`UpdateActor3DPosition`, AE 37995) and reads bone worlds for body-part angles (SE 36481 / AE 37480).
physics-movement.md 4.2 said it put bodies back into bones; for a ragdolled actor that happens inside the world pass
(`bhkBlendCollisionObject` at blend 0: node from body, SE 76349 / AE 78177).

## 2. Design

### 2.1 What is versioned, and the revision to the plan

The plan's B4 redirected both writers into a per-actor back buffer of locals and worlds and copied it to the live skeleton (the
front) at the sync point. Half of that holds:

- **Bone locals can be redirected.** The pose write is a leaf: it stores 48 bytes per mapped bone and calls nothing. Nothing reads
  an NPC's bone locals between the pose write and the world pass except the world pass itself (measured: section 3; in redirect
  mode the only foreign writes are new actors' equipment nodes at their 3D load, which the copy keeps). Game logic reads world transforms, never locals (section 6).
- **The world pass cannot be redirected.** It is `NiNode::UpdateDownwardPass` over the actor's whole 3D: each object's virtual
  `UpdateWorldData` (SE 69178 / AE 70539) saves the previous world, then either computes parent x local or hands over to its
  collision object; `bhkBlendCollisionObject` (SE 77037 / AE 78911) drives the keyframed Havok body from the node, or, ragdolled,
  the node from the body; `BSFlattenedBoneTree` updates its entries; `BSFaceGenNiNode` steps the face animation and queues the
  morph (animation.md F7); controllers run. A back-buffer world pass would have to reimplement all of that, and its side effects
  (body velocities, morph queue, previous worlds) are not pose data that a copy can carry. So it stays the engine's, on the front.

So the versioned state is: **back = the bone locals (and the 3D root's local) the lane computes; front = the live skeleton,
whose worlds change only when the world pass runs, and that pass runs at the sync point.** Readers between sync points see a
complete earlier pose, which is N1. The cost moves from a memcpy to "copy the locals in, then run the world pass per stepped
actor" (section 3 measures both).

### 2.2 Front and back per actor

| | Front (the live skeleton) | Back (`ActorBack`, CS-owned) |
|---|---|---|
| What | every node's local, world and previous world; flattened tree entries; keyframed bodies' velocities and blend state | per mapped bone (the graph's bone array at +0x160): the target address, its node or tree and entry, and the 48 bytes the pose write produced; the 3D root's local from `UpdateActor3DPosition` (B5) |
| Size | the engine's | 48 bytes x mapped bones; the slice measures 30-38 locals an actor in the crowd, so about 1.5-1.8 KB an actor and under 0.15 MB for 80 |
| Written by | the world pass at the sync point; plugins (CBPC, RaceMenu, studio poses) as today | the pose write (generate in list 3, the ragdoll post step in list 4), on the lane's threads |
| Read by | game logic on the main thread; the lane's cross-actor reads (head tracking, detection); CS's copy group | the sync point only |

### 2.3 Which writes are redirected

| Writer | SE / AE | Today | Under B4 |
|---|---|---|---|
| Pose write into locals | 62933 / 63856 (leaf; callers 62644 / 63589 generate, 62622 / 63563 ragdoll post step, 62625, 62631 / 63566, 63568, 63572) | live locals, list 3 or list 4 | **redirected** to the back (the slice's redirect mode) |
| Per-actor world pass | 36951 / 37976 from 36380 / 37371 (list 6) | live worlds, keyframed body velocities | **moved** to the sync point, on the front, after the locals are copied in |
| 3D root local from the reference | AE 37995 (`UpdateActor3DPosition`, from Ragdoll post physics SE 40362 / AE 41447) | live root local, list 4 | redirected to the back (B5; not in the slice) |
| Ragdoll bodies into bones | inside the world pass (SE 76349 / AE 78177) | live worlds | moves with the world pass |
| CBPC, RaceMenu, Improved Camera studio poses | plugin code | live locals of bones the graph does not map, or rare whole-pose overrides | unchanged: front-owned; the copy writes only the bytes the pose write produced, so their bones keep their values and the world pass picks them up |

### 2.4 The sync point and its copy

One per lane step, on the main thread between two main iterations (B5), with the host threads available:

1. For every actor the lane stepped: copy its back locals into the front (48 bytes per bone, only at addresses still in the
   actor's live 3D).
2. Run the world pass for those actors (SE 36951 / AE 37976 with the counter raised, as Non render-safe AI does), in parallel on
   the host threads: actors' subtrees are disjoint (a mount goes before its rider, as SE 40367 / AE 41381 already orders).
3. Then the rest of B5's sync (task pool, SKSE tasks, Papyrus, frame counter, the "simulation step published" message).

In lockstep (this slice) the sync point is the frame-job wait's return (MainTick), and step 2 has already run in list 6. The
slice measures (section 3, Numbers): the copy (compare and copy) per actor, the validation walk per actor, and the engine's world
pass per actor, which is what step 2 adds to the sync point.

### 2.5 Structural edits on the lane

The mask (SE 517486 / AE 404075) stays the deferral rule. `ShouldUseTaskQueue` (SE 38079 / AE 39033) is "the job cycle is active
and another thread holds a bit". The engine's jobs claim their own bit at their start (Actor animation, Cell animations, Ragdoll
post physics, Non render-safe AI twice, IO, Post process; helper SE 38080 / AE 39034); the per-actor jobs they fan out
(`RunOneActorAnimationUpdateJob`, `ProcessActorAnimSG`) claim none and rely on the parent's and the main thread's bits [V,
b4-readers]. Under B5:

- The lane's jobs keep claiming their bits for the whole lane step, and the main iteration claims its bit while it runs the
  player's 3D work. Each then sees the other's bit, so gated edits from either queue to the task pool, which drains at the sync
  point.
- **Gated today** (queue when another thread holds a bit): `Update3DModel_Impl` as a whole block (SE 38404 / AE 39395, model
  swaps, head build, attaches), Load3D / Unload3D in `UpdateNonRenderSafe`'s end, the biped part attaches below equips
  (`BipedAnim::UpdateParts3D`, AE 15678, queued unless the parent is the thread's current node), motion-type changes and
  collision updates in the animation job's sequence follow-up (AE 0x1402f75f0), the ragdoll start in the knock state machine.
- **Direct today, and so lane-internal or a blocker:** the world pass itself (moves to the sync point); `ActorEquipManager`
  calls from Actor anim SG (direct; only their biped attach is gated); the get-up state's `SetHeading`,
  `UpdateRigidConstraints` and character controller changes (SE 38859 / AE 39896, the actor's own state); the shader-state
  refresh (AE 106349); and, on the main thread, the projectile finalize's 3D attach (AE 44222 from Main::Update +0x8F2), which
  attaches into cell nodes the lane's Cell animations pass walks (section 8).


## 3. The slice: `Simulation::PoseBack`

`src/Simulation/PoseBack.{h,cpp}`, installed at plugin load beside `Scheduling::EngineJobs`. With `CS_POSE_BACK` unset or
`off` (the default) `Install` returns before any hook: nothing is detoured and nothing runs.

- **`CS_POSE_BACK=capture`** (`cs.pose_back`). Lockstep: the lane step is the main update, so nothing the engine does changes.
  - The pose write (SE 62933 / AE 63856) is detoured. When the bone array's nodes name an NPC (userData, not the player), it
    finds the bytes the engine will write exactly as the engine does (a node's local, or a flattened tree entry's node or entry),
    calls the engine, and keeps the 48 bytes per target in the actor's back (`ActorBack`, a per-actor lock, sharded by actor).
  - The world pass (SE 36951 / AE 37976) is detoured. When it will update (the counter or the save-load bit, the pass's own
    test), it calls the engine and then walks the actor's 3D in a fixed order (each object, then a flattened tree's entries),
    keeping every world transform.
  - The sync point is a MainTick callback (after `WaitForFrameJobs`, SE 34554 / AE 35409, main thread). For every high actor
    with a back of this update it walks the live 3D again (the validation: the same objects in the same order, and every
    pose-write target still one of them), then compares each back world and back local with the live bytes. A match is copied
    over the live bytes (the same bytes, so the copy is real work and changes nothing); a mismatch is counted, named and left.
- **`CS_POSE_BACK=redirect`**: as capture, and the pose write writes the back only: the live bytes are saved before the engine's
  write and put back after it. The world pass's start copies the back locals in (validated against the live 3D). If the live
  bytes are not the ones put back, another writer wrote them in between; today the later write wins, so the slice keeps it, drops
  the back's value and counts a **foreign write**. Locals still pending at the sync point (no pass ran) are copied in there.
  This is the redirect the plan asked for, prototyped behind the switch (section 2.1 says why the world pass is not redirected).
- **`CS_POSE_BACK_PROBE=1`** (`cs.pose_back_probe`): the Q10 probe (section 4) and the readers' probe (section 6). It detours
  `CalculateLOSLocation` (SE 36755 / AE 37771) and `GetLookingAtLocation` (SE 36597 / AE 37605) and counts, per call, the thread
  and whether the target's world pass of this update had run.
- Lines: `[PoseBack] window:` every 300 updates (actors synced, objects and locals an actor, the hooks' and the sync's costs),
  and at the exit step `[PoseBack] totals`, `probe`, `reader` and `names`.

### 3.1 Identity

/O2, native-vulkan, `CS_TEST_BACKGROUND=1`, probe on. "Worlds" counts objects and flattened entries compared at the sync point;
"locals" counts pose-write targets. Every run passed, with Stage A's proofs: a barrier in every frame round (the last round in
flight at exit in some), every engine job round matched, 0 engine reads outside a copy group member; pose-watch sampled the
player's and the NPC's palettes in every update but the last.

| Run | Mode | Label | Worlds compared / mismatched | Locals compared / mismatched | Structure changed | Foreign writes (redirect) |
|---|---|---|---|---|---|---|
| pose-watch | capture | `b4c` | 37.7M / 0 | 1.25M / 0 | 1 | |
| ragdolls | capture | `b4c` | 19.3M / 15 | 1.33M / 0 | 11 | |
| first-person-switch | capture | `b4c` | 71.9M / 0 | 2.73M / 0 | 1 | |
| stall-walk | capture | `b4c` | 42.7M / 0 | 1.06M / 0 | 1 | |
| crowd-anim | capture | `b4c` | 401.7M / 0 | 17.9M / 175 (38 no longer live) | 67 | |
| pose-watch | redirect | `b4r` | 37.7M / 0 | 1.25M / 0 | 1 | 0 (1.25M applied at the pass) |
| ragdolls | redirect | `b4r` | 19.3M / 14 | 1.34M / 0 | 10 | 0 |
| first-person-switch | redirect | `b4r` | 71.4M / 0 | 2.83M / 0 | 1 | 0 |
| stall-walk | redirect | `b4r` | 42.7M / 0 | 1.07M / 0 | 1 | 0 |
| crowd-anim | redirect, final build | `b4r3` | 427.9M / 0 | 18.1M / 40 (all `SHIELD`, after the pass) | 68 | 120, kept (38 no longer live) |

The pose watch (capture and redirect) still sampled both palettes every update and saw the NPC's local and world change in every
update at the capture and at the update's end: in redirect mode the capture's locals are the last update's, which the watch
also counts as a change every update.

Every mismatch is a write after the writer CS hooks, named:

- **Worlds after the pass** (ragdolls only, 14-15 of 19.3M): equipment attached after the pass: `Weapon` nodes of guards,
  bandits and citizens drawing weapons, a bow's `Bow_MidBone`, an armour piece. The task pool's attaches run in Post process,
  after Non render-safe AI. Under B5 the task pool drains at the sync point, after the world pass there, so the order holds.
- **Locals after the pose write** (crowd-anim only, 175 of 17.9M in capture): newly placed bandits' `WEAPON`, `SHIELD`,
  `NPC Head MagicNode [Hmag]` and their flattened tree's weapon entries (`WeaponSword`, `WeaponMace`, `WeaponAxe`), in the
  updates their 3D loads and equips. In redirect mode the same writes land between the pose write and the world pass (120
  foreign writes); the first redirect build let the back's value win there, the final one keeps the foreign write.
- **Structure changed** (1 a run; 10-11 in ragdolls, 67-70 in crowd-anim): an actor's object list changed between the pass and
  the sync point (attach or detach in Post process); its worlds are not compared that update.

### 3.2 Cost

Per actor, from the crowd-anim capture run's window lines (`b4c-crowd`; segments by actors synced: the scene's own NPCs, then
+40 and +80 placed bandits; the probe on, the CPUs shared with another session's runs part of the time):

| Segment (actors synced) | pose write capture, a write | pass capture, a pass | the engine's world pass, an actor | sync: validate, an actor | sync: compare and copy, an actor | of it the locals | sync, an update (max) |
|---|---|---|---|---|---|---|---|
| n0 (about 60) | 2.1 us (11 locals an actor-update, averaged over actors) | 4.4 us | 14.0 us | 10.8 us | 5.7 us | 0.86 us | 1.09 ms (2.4) |
| n40 (about 100) | 3.6 us (30) | 6.1 us | 23.6 us | 15.8 us | 8.3 us | 1.95 us | 2.57 ms (5.1) |
| n80 (about 140) | 3.7 us (38) | 6.3 us | 25.9 us | 17.6 us | 9.0 us | 2.35 us | 3.95 ms (7.6) |

The redirect run (`b4r3-crowd`) is the same within noise for the sync (n40 2.40 ms, n80 3.77 ms an update); its pass capture
includes the copy-in walk (15.7 us at n40, 18.8 at n80). The back's size: 30-38 locals an actor at 48 bytes, about 1.5-1.8 KB an
actor, under 0.15 MB for 80 actors; the slice's world records (566-622 objects at 0x40 bytes) are about 40 KB an actor and go
in B5.

Reading:

- **The back copy's writes on the lane are small**: the pose write's capture is 2-4 us a write (about 1.4-3.5 KB), the pass's
  capture walk 4-6 us a pass. In B5 the walk goes (the world pass runs at the sync point on the front, nothing to capture).
- **The sync point's copy of what B5 keeps (the locals) is 0.8-2.4 us an actor**, compare included; at 80 placed actors
  (140 synced) about 0.33 ms an update on one thread. A plain memcpy of 30-40 locals is a fraction of that.
- **The world pass is the real sync-point cost**: the engine's pass is 14-26 us an actor in the crowd (31 at the peak), so
  moving it to the sync point costs 1.4 ms (n40) to 3.6 ms (n80) of thread time per lane step, which must be spread over the
  host threads (actors are disjoint) to stay under about 0.5 ms of main-thread time.
- The slice's own validation (14-18 us an actor: a full walk and sort) and world compare (6-7 us) are diagnostics: B5 keeps the
  actor's 3D root pointer and a structure stamp instead.

### 3.3 Redirecting the writers

Done for the pose write (redirect mode, above): 0 foreign writes in pose-watch, ragdolls, first-person-switch and stall-walk,
and in crowd-anim only the placed bandits' equipment nodes at 3D load (kept as today in the final build). Shots passed in every
mode. Not done for the world pass, by design (section 2.1).

## 4. Q10: what keyframed bodies and hit detection read

**Answer: the front.** In the normal state an NPC's Havok bodies are keyframed to the live skeleton's bone **world** transforms,
and they are set at the world pass, not at the Havok step and not from the behaviour graph's pose buffers. So hit detection
reads the pose of the last world pass, which under B4 is the front. Evidence:

- **Code** [V, b4-keyframe, Ghidra AE and SE]: `NiAVObject::UpdateWorldData` (SE 69178 / AE 70539) hands a node with a collision
  object to `bhkBlendCollisionObject::UpdateWorldData` (SE 77037 / AE 78911, slot 0x26). With blend 1 (keyframed) its blend
  (SE 77036 / AE 78910) runs "body from node" (SE 76350 / AE 78178), which first recomputes the node's world (parent x local)
  and then, because the list 6 pass passes update flag 0x2000 (the object's "use velocity" flag 0x20), runs the velocity
  keyframe (SE 76268 / AE 78100) against Havok's frame delta (SE 512261 / AE 389089). The decompile reads as velocity only (the body
  would reach the pose at the next step); the probe below shows the body already at the pass's world at the update's end, so
  the body's transform is set at the pass too and the velocity is the bone's own motion [V measured]. A pass without 0x2000 (Cell animations'
  selective pass, flags 2) hard-sets the body instead. With blend 0 (ragdolled) it runs "node from body" (SE 76349 / AE 78177):
  the bones follow the bodies.
- Only when the graph's ragdoll controls are on (hit reactions, death, getting up) does the step listener's pre step drive
  bodies from the graph's pose buffers: `hkbRagdollDriver::driveToPose` (SE 57723 / AE 58291) keyframes them
  (`applyHardKeyFrame`, SE 61579 / AE 62478) to the pose between graph +0x228 and +0x220 at the substep's alpha; with the
  controls off it only copies the character's pose. That is lane-internal: the same lane step produces both.
- **Probe** (`CS_POSE_BACK_PROBE=1`, at the sync point of every update, every NPC object with a `bhkBlendCollisionObject`):
  over the five capture runs, 1.7M to 14.7M blend collision objects a run (blend 1: 94-96% outside ragdolls; ragdolls 64%; no
blend between 0 and 1 seen). For keyframed bodies whose bone moved this update (55,537 in pose-watch, 154,378 in ragdolls,
2.66M in crowd-anim), the body was nearer this update's bone world than the last update's in 91-99% (pose-watch 99.1%, ragdolls
97.8%, first-person-switch 96.0%, stall-walk 81.5% with teleports, crowd-anim 91.3%; redirect crowd-anim 97.4%), at a mean
0.01-0.07 units from this update's world against 0.57-1.10 from the last one's (stall-walk 0.37 against 2.71). Body plus
velocity x Havok's step lands about one update's motion beyond this update's world (pose-watch 0.75, crowd-anim 0.57): the
velocity is the bone's own motion over the last update
- So each body sits at its bone's world of the last world pass, with a velocity of the bone's own motion over the last update,
  which the next Havok step uses (continuous collision, and the extrapolated position until the next pass resets it).
- **Hit detection** [V, b4-keyframe]: projectile casts (SE 43008 / AE 44199 -> SE 76896 / AE 78772,
  `setPositionAndLinearCast` under the world lock, from the projectile update driven by the main thread) and the crosshair
  pick (SE 25591 / AE 26127, `linearCast` under the read lock, main thread) test the bodies' current Havok transforms. Melee
  hits (the HitFrame handler, SE 37650 / AE 38603) use no bodies: reference distance and a cone from positions and heading, and
  the player's pitch from a bone world.

Under B4 the world pass runs at the sync point on the front (section 2.4), so the bodies are set from the front there, and
casts between two sync points read bodies that follow the front, advanced by the lane's Havok steps. With the lane stepping the
world beside the main iteration, the casts need the world lock against the step (the step holds the write side for its whole
length, physics-movement.md 4.5): that is blocker 3 in section 8, not a front-or-back question.

## 5. Third-party plugins

Installed in the test profile (`C:\Modding\MO2\profiles\Default\modlist.txt`): CBPC, Faster HDT-SMP, ImprovedCameraSE, RaceMenu,
XP32 skeleton. No IK plugin (no Precision, TDM, AMR or look-at mod; the SE profile has Precision, not researched here); the engine's own foot IK runs inside the graph update
(animation.md F4) and is lane work. Main::Update offsets are AE, from 36564.

| Plugin | Reads | Writes | Thread and point | Under B4 / B5 | Mitigation |
|---|---|---|---|---|---|
| Faster HDT-SMP (source `external_refs/hdtSMP64`) | bone **worlds** of every bone in its systems (`SkyrimBone::readTransform`, `hdtSkyrimBone.cpp:23-74`); the skeleton root's world rotate | dynamic bones' **worlds** only (`writeTransform`, `hdtSkyrimBone.cpp:92-120`), no locals, no propagation; force-update nodes get `UpdateWorldData`; on a reset a full world pass from locals; armor skeleton merges (`AttachChild` / `DetachChild`) on attach events | reads at `FrameEvent` after Main::Update returns (the main loop's call, SE 35551 +0x11F / AE 36544 +0x160), main thread with a TBB fan-out joined there; solves on a TBB task; writes at `FrameSyncEvent`, Main::Update +0x9DC (SE +0x56D), main thread, before the capture [V source] | reads the front: right. Its kinematic bones get their velocity from the world delta between two reads, so a front that changes only at 60 Hz while the main iteration runs at 144 gives zero, then double velocities (jitter) [I]. A sync copy between +0x9DC and the capture would erase its bones | the sync point after the lane's world pass and before Main::Update returns, never between +0x9DC and the capture (B5); SMP in lockstep by default (Q9) until it handles the step message |
| CBPC (`cbp.dll`, no source; disassembled with its PDB) | the bone's parent **world** (`parent->world` +0xA0), collider bones' worlds (hands, fingers, other actors') | **locals** (rotate +0x48, translate +0x6C, absolute: cached rest + offset) of `NPC L/R Breast`, `NPC L/R Butt`, `HDT Belly`, `NPC Pelvis`, `NPC Spine1` for female actors (ConfigMap in `CBPCMasterConfig.txt`), then `UpdateWorldData` on that bone only | an inline DetourXS detour on **Main::Update's entry** (AE `0x645ea0`, AE-only build), main thread, ConcRT fan-out joined before the original runs [V disassembly]. physics-movement.md 5.2 guessed the Post process job; that is wrong | its locals are on bones the graph does not map in the test skeleton (none of its nodes appeared in the pose write's targets: 0 mismatches at the sync point over the crowd runs), so the back copy never overwrites them and the world pass at the sync point picks them up as today. Beside a lane it writes the front at the main rate: fine | copy only the bytes the pose write produced (the slice's rule); no lane read of front locals while it runs (entry to its join) |
| ImprovedCameraSE | the player's head and bone worlds | the player's local scales, flattened tree entries, first-person hides (local scale 0.001 on neck, quiver, bow, then `NiAVObject::Update`); studio poses: whole NPC local poses (`ActorAdjustments::Apply`) only for actors with a pose stack (none by default) | `UpdateThirdPerson` at SE 39446 / AE 40522 +0x94 (the player's 3D update, list 6); the camera update (main); the scene accumulators (render) [V disassembly] | player only; the player stays on the main iteration. A studio-posed NPC writes front locals the pose write would overwrite | keep posed or frozen actors in lockstep (per-NPC rule) |
| RaceMenu (`skee64`) | | bone local overrides (scale, position, rotation) on 3D load and Papyrus calls, then a queued `UpdateWorldData` (`NiTransformInterface.cpp:454-495`) [V source] | events (load, Papyrus), main thread or task | front-owned; the pose write never writes scale; a position or rotation override on a mapped bone is overwritten by the next pose write today as well | none needed beyond the slice's rule |

The general rule from all four: **the back-to-front copy writes only what the lane produced** (the pose write's 48 bytes per
mapped bone, later the root local), never scale and never unmapped bones. The slice follows it.

## 6. Game-logic readers of NPC bones

All of these read **world** transforms (translate +0xA0, rotate +0x7C) [V, b4-readers' decompiles]; none of the game-logic
readers checked reads locals.

| # | Reader | SE | AE | Reads | Thread |
|---|---|---|---|---|---|
| 1 | `Actor::CalculateLOSLocation` | 36755 | 37771 | the eye or head node (`middleHigh +0x158`, via SE 38928 / AE 39975) or the torso (+0x160, SE 38929 / AE 39976) | rows 2-4, 7, 9; the light level in list 6 |
| 2 | `Actor::CalculateDetection` / `DoDetectionJob` | 36758 / 41659 | 37774 / 42742 | the head node, and row 1 through `CalculateLOS` (SE 36752 / AE 37768) | the Detection job (SE 38100 / AE 39056), list 3, beside Actor animation |
| 3 | Projectile per-frame update | 42911 -> 42913 | Main::Update +0x2F3 -> 44091 -> 44093 -> job list -> 44231 -> 44122 -> vfunc 0x558 | the caster's magic or fire node (beams, flames), row 1 on the target (missiles, cones) | job threads driven from the main thread, before lists 2-3 |
| 4 | Pending projectiles' finalize | 42914 (43030 per projectile) | Main::Update +0x8F2 -> 44094 -> 44222 -> 44200 -> 41248 | row 1 on the target; 44222 also attaches the projectile's 3D | **the main thread**, while lists 2-3 run |
| 5 | `Actor::GetLookingAtLocation` (vfunc 0x2D8) | 36597 | 37605 | the eye or head bone, looked up by name each call | the player's dialogue look (AE 40498 from `PlayerControls`), the HUD (AE 51728), `MagicTarget::AddTarget`, head tracking (row 6) |
| 6 | `Actor::ProcessTracking` (vfunc 0x910) | 36984 | 38009 | another actor's row 5 (the head-track target) | **the lane**: SE 40436 / AE 41453 -> 37363 |
| 7 | `TESObjectWEAP::Fire` (arrow launch) | 17693 | 18102 | the weapon's fire node | the arrow-release animation event (SE 41778 / AE 42859, the lane), Papyrus `Fire`, the console, the task pool |
| 8 | `ActorMagicCaster::GetMagicNode` | 33361 / 33667 | 34142 / 34447 | the magic node, its pointer cached at caster +0xC0 | the spell-fire animation events (lane), `MagicCaster::UpdateImpl` in Combat and magic (list 3) |
| 9 | VATS and combat aim | 40230; 46022 | 41233; 47286; 21550 | row 1 on the target | combat jobs and VATS |
| 10 | Knock and get-up state | 38859 | 39896 | ragdoll bone worlds, to set the heading | the lane (the animation job) |

Runtime probe (`CS_POSE_BACK_PROBE=1`, section 3): the slice detours rows 1 and 5 and counts each call by thread (main or not)
and by whether the target actor's world pass of this update had run yet (it reads the pose of this update, or of the last one).

| Run (capture, probe) | `CalculateLOSLocation` calls: main / other threads | ... read this update's pose | `GetLookingAtLocation`: main / other | ... this update's pose |
|---|---|---|---|---|
| pose-watch | 0 / 1,359 | 0 | 0 / 5,241 | 0 |
| ragdolls | 0 / 502 | 0 | 0 / 1,893 | 0 |
| first-person-switch | 0 / 1,893 | 0 | 3 / 10,563 | 0 |
| stall-walk | 0 / 136 | 0 | 0 / 3,541 | 0 |
| crowd-anim | 0 / 65,299 | 0 | 0 / 200,043 | 0 |

Every call read **the last update's pose**: each actor's world pass (list 6) had not run yet in that update. So today's
game-logic readers already read what B4 calls the front, one update behind the bone locals. Call sites (return addresses,
AE): `GetLookingAtLocation` from `Actor::ProcessTracking` (AE 38009 +0x688, head tracking, the lane: 124,642 in crowd-anim),
from AE 51728 +0x92 (the HUD, job threads), AE 39770 +0x9D; `CalculateLOSLocation` from `Actor::CalculateLOS` (AE 37768 +0x2C5,
+0x322: detection), AE 47301 +0x81 (combat), and CS's own call-site zone thunk (EngineZones, the water reflections' call). The
three main-thread calls were the player's dialogue look in first-person-switch. No projectile was fired in these runs, so the
main-thread projectile readers (rows 3-4) were not exercised; their position in Main::Update (+0x2F3, +0x8F2, before the
lists' world pass) means they read the last update's pose too [V for the order].

The cached node pointers (the high process data's head and torso nodes, the caster's magic node at +0xC0) point into the front,
which stays the live tree under this design, so they stay valid; a design that cloned the front would have had to redirect them.

## 7. How B5 drives it

B5's lane step and sync point use B4 as follows:

1. **Lane step** (fixed rate, default 60 Hz, user setting): for the NPCs on the lane, lists 2-7's NPC work. The pose write
   (generate and ragdoll post step) writes the back (the slice's redirect hook, made per-actor by the lane's actor set). The
   world pass is not run on the lane: SE 36380 / AE 37371 leaves the actor's flag set (actor +0xE8 bit 0), which is how the
   engine already defers it when the counter is down (SE 36951 / AE 37976's own test). `UpdateActor3DPosition` (AE 37995) in
   Ragdoll post physics writes the root's local into the back too.
2. **Main iterations** between two lane steps read the front only: the last sync point's worlds, bodies and root locals.
   The slice's reader probe shows that is what they read today too (section 6).
3. **Sync point** (main thread, host threads helping): back locals to front for the actors the lane stepped (the slice's
   copy), the world pass for those actors with the counter raised (parallel; mounts first), then the task pool drain, SKSE tasks,
   Papyrus, IO completions, `gFrameCounter` +1, the stage reset, and the "simulation step published" SKSE message. Plugins
   that handle the message (SMP, CBPC) do their NPC reads there.
4. **Lockstep opt-out** (user setting, and the default when a known hooking plugin is loaded without the message): one lane
   step per main iteration, which is the slice's lockstep configuration and today's behaviour.
5. **Per-NPC lockstep** (Q8): an NPC in combat, dialogue, a scene or the interaction radius is stepped every main iteration;
   its back is copied and its pass run at every iteration's sync, at the lane's cost per actor.
6. **Display**: CS draws NPCs from B3's records, tagged by lane step, interpolated between the last two (decision 298's
   records; their sequence numbers become lane steps).

## 8. B5 blockers, largest first

1. **Main::Update runs NPC work on the main thread.** The projectile update (Main::Update +0x2F3: AE 44091 -> job list; +0x8F2:
   AE 44094 -> 44222, on the main thread) reads NPC bones (section 6, rows 3-4), casts against NPC bodies, and attaches 3D into
   cell nodes directly (AE 44222, not gated). The effects updates (+0x741 AE 41391, +0x8E6 AE 41390), the TES grid and the
   paused path sit in the same function. B5 needs Main::Update split into a main iteration and a lane step (main-loop.md 4.4),
   with projectiles, effects and their 3D on the lane. Evidence: b4-readers' call chains [V]; size: the largest piece of B5.
2. **One Havok world for the player and the NPCs.** The step (Cell animations) holds the world's write lock for its whole
   length; the player's controller integration (`UpdatePlayerMovementJob`, AE 41445), camera casts, the crosshair pick (AE 26127)
   and projectile casts (AE 44199) take the read side (physics-movement.md 4.5, b4-keyframe [V]). A lane stepping the world
   beside the main iteration either blocks the main iteration for each lane step (about 1 ms in Cell animations at 4 CPUs today)
   or needs the player's movement and the main thread's casts moved off the shared world. Keyframed bodies are set at the world
   pass (section 4), so moving the pass to the sync point keeps them consistent with the front; the step is the conflict.
3. **Plugins on the main loop.** Both physics plugins in the test profile hook Main::Update itself: CBPC detours its entry
   (AE `0x645ea0`, AE only) and writes NPC bone locals there; HDT-SMP reads at the main loop's call (SE 35551 +0x11F / AE 36544
   +0x160) and writes at +0x9DC (section 5). With a lane at 60 Hz and the main iteration faster, SMP's kinematic velocities see
   a front that moves on one iteration in two or three [I]. So lockstep is the default with either loaded (Q9), which is every
   profile with physics; decoupling for those users needs the plugins to adopt the "simulation step published" message.
4. **The world pass on the sync point.** Measured at 14-26 us an actor (section 3.2): 1.4-3.6 ms of thread time per lane step at
   40-80 placed actors (100-140 synced). It must fan out over the host threads at the sync point, mounts before riders, with the
   counter raised (SE 517635 / AE 404167) and the mask bits held as Non render-safe AI holds them. Not a mechanism question, a
   cost one: the sync point is on the main iteration's path.
5. **Animation events that act on the world.** Arrow release fires the weapon (`TESObjectWEAP::Fire`, AE 18102, from
   `ArrowReleaseHandler` AE 42859) and spell fire runs `MagicCaster::Fire` from the graph's event handlers, on the lane's thread:
   both create projectiles (3D, Havok phantoms). They have to queue to the sync point like the task pool's edits, or run on the
   lane with projectiles (blocker 1).
6. **Direct structural edits on the lane.** `ActorEquipManager` calls from Actor anim SG (AE 39814 / SE 38789, direct; only the
   biped attach below is gated), the get-up state's heading, constraints and controller (AE 39896 / SE 38859), the shader-state
   refresh (AE 106349), and the 3D load and equip writes the slice saw land between the pose write and the pass (120 foreign
   writes in crowd-anim). They are the lane's own actor's state, so safe while the main iteration reads only the front, but each
   needs checking that no main-thread reader follows the node pointers they replace mid-step (the high process's cached head and
   torso nodes, the caster's magic node at +0xC0).
7. **Rare world-pass callers outside Non render-safe AI.** `Actor::ClearDeathState` (AE 37613 / SE 36605, from resurrect and
   revert) and `Actor::UpdateAnimation` (AE 37361) call the pass directly; a save load runs it in the animation job (the save-load
   bit). The lane must route them to the sync point (the slice's redirect copies locals in at any pass, which covers them).
8. **The clocks** (N4): `gFrameCounter`, the visibility stamp (`fMaxFrameCounterDifferenceToConsiderVisible`, animation.md F8)
   and `NiUpdateData.time` (AE 0x1420f6a40, advanced in Cell animations) must step once per lane step; today CS steps the counter
   once per update (decision 35).
9. **The mask's 31 bits** (main-loop.md Q6): the lane's threads each take one and never return it.

## Numbers

Back to back, /O2, no build running, probe off (stage `rw-b4-base` = 824b2913f; `rw-b4` = the branch). crowd-anim is
`native-vulkan+crowd-anim` (16 CPUs, uncapped); the census is `native-vulkan+sched-census+sched-invariant` at 4 CPUs
(`run.affinity=4`), uncapped (`saved_settings.Advanced={"Update Rate Cap"=0}`), pose watch and `dclf.stats` on. Rates are drawn
updates a second, medians over each segment without 30 updates at each end; "group" is barrier to group end (`groupparts.py`).
`cpu_load`: no saturation in any run, other processes at most 5.7-9.2 CPUs, no tools. The census runs fail only on the
invariant's known I-1 / I-2 limits at 4 CPUs, as in every earlier round.

| | base 824b2913f (`t1base`) | branch, off (`t1off`) | branch, capture (`t1cap`) | branch, redirect (`t1red`) |
|---|---|---|---|---|
| crowd-anim n0 / n40 / n80: updates/s | 256 / 182 / 149 | 267 / 180 / 148 | 192 / 119 / 83 | 190 / 119 / 93 |
| ... group | 0.58 / 0.82 / 1.02 ms | 0.54 / 0.84 / 1.05 | 0.61 / 0.92 / 1.29 | 0.59 / 0.88 / 1.10 |
| ... WaitForFrameJobs | 1.77 / 2.60 / 3.64 ms | 1.67 / 2.66 / 3.61 | 2.66 / 4.87 / 7.79 | 2.71 / 4.92 / 7.26 |
| census 4 CPUs still / turn / walk: updates/s | 165 / 163 / 227 | 172 / 169 / 237 | 142 / 138 / 210 | 128 / 128 / 200 (rerun `t2red`: 134 / 131 / 196) |
| ... WaitForFrameJobs, still | 3.69 ms | 3.59 | 4.63 | 5.08 (rerun 5.02) |
| ... group | 1.36 / 1.31 / 0.90 ms | 1.30 / 1.25 / 0.84 | 1.32 / 1.32 / 0.84 | 1.49 / 1.47 / 0.89 |
| pose watch (census): player palette sampled | 18,496 of 18,497 | 19,073 of 19,074 | 17,491 of 17,492 | 16,845 of 18,236 (one second of 1,482 updates without captures); rerun 16,601 of 16,602 |
| the slice's sync, an update (crowd n0 / n40 / n80) | | | 0.90 / 2.10 / 3.74 ms | 0.86 / 2.06 / 3.43 ms |
| ... of it the locals, an actor | | | 0.30 / 0.79 / 1.13 us | 0.29 / 0.77 / 1.05 us |

**Reading.** With the switch off the branch matches the base (crowd within 4%, the census 3-4% higher: run noise; no `[PoseBack]`
line, no hook). With the slice on, the update rate falls (crowd 25-44%, census 7-22%): the main thread's sync point is the
slice's diagnostic (a full walk, sort and world compare of every high actor's 3D: 0.9-3.7 ms an update), and the pass capture
walk lengthens list 6 (WaitForFrameJobs). What B5 keeps of it, the locals copy, is about 1 us an actor (0.1-0.2 ms an update at
140 actors); B5's real sync-point cost is the world pass (section 3.2).

## Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`, AE unless marked. Stages `rw-b4` (the branch), `rw-b4-base` (824b2913f) and
`rw-b4-se` (SE), deleted at the end.

| Config | Build | Label | Result |
|---|---|---|---|
| native-vulkan+pose-watch, capture + probe | first slice build | `b4-cap1` | passed; 0 / 37.7M world and 0 / 1.25M local mismatches; showed the probe and reader lines |
| pose-watch, ragdolls, first-person-switch, stall-walk, crowd-anim (native-vulkan), capture + probe | the slice before the foreign rule | `b4c-*` | all passed; section 3.1; first-person-switch and stall-walk shared the CPUs with another session's runs for 7-22 s (functional only) |
| the same five, redirect + probe | the same | `b4r-*` | all passed; crowd-anim's 120 foreign writes took the back's value (fixed: they are kept) |
| crowd-anim, redirect + probe | final | `b4r2-crowd` | **hang** at n40: the render thread in `GraphHost::Async::WaitTicket` 15.7 s, no slice frame in any stack (section, open items) |
| crowd-anim, redirect + probe | final | `b4r3-crowd` | passed; 120 foreign writes kept, 0 / 427.9M world mismatches |
| crowd-anim, census 4 CPUs: base, off, capture, redirect, back to back | 824b2913f; final | `t1base-*`, `t1off-*`, `t1cap-*`, `t1red-*` | passed (census: invariant limits only); Numbers |
| crowd-anim census 4 CPUs, redirect | final | `t2red-census4` | rerun of `t1red`, whose pose watch had one second of 1,482 updates without captures at the look step; not repeated (16,601 of 16,602 sampled). The same burst came in the switch-off pose-watch `v1` run below (2,920 updates in one second at the look step, while the non-unity build saturated the CPUs): not the slice's |
| native-vulkan, guest, d3d11, native-d3d12 quick; native-vulkan stall-walk, pose-watch, first-person-switch | final, switch off | `v1-*` | all passed; crowd-anim with the switch off is `t1off-crowd`. stall-walk and pose-watch shared the CPUs with the non-unity build (functional only). pose-watch: barriers 1,734 of 1,735, every round matched, 0 engine reads outside a member |
| SE 1.5.97 d3d11, native-vulkan, guest quick; native-vulkan quick with capture + probe | final | `se-*` | all passed (`game.save=SETest`, TressFXSSE off, ImprovedCameraSE off in native, shot references off, `*TerrainHelper.esp` added to the SE profile and removed after). SE capture: 0 / 264k world and 0 / 59k local mismatches; barriers 104 of 104; keyframed bodies at this update's bone world 92% |
| `-DSC_UNITY_BUILD=OFF` (Dev-Fast, `build/NoUnity`) | final | | built clean, no warning in the slice's file (beside functional runs only) |

## Decisions made by the agent (to confirm)

1. **The world pass is moved, not redirected** (section 2.1): B4's back holds bone locals (and later the root local); the
   front is the live skeleton, and its worlds, flattened entries and keyframed bodies change only at the sync point's world
   pass. A back-buffer world pass would have to reimplement every object's `UpdateWorldData` and its side effects.
2. **The pose write is redirected at the leaf** (SE 62933 / AE 63856), which covers the generate, the ragdoll post step and the
   rare callers in one hook.
3. **A foreign write wins** (redirect): a live local that changed between the pose write and the copy-in is kept and the back's
   value dropped, as the later write wins today. Without this rule the crowd run's equipment nodes took the animated value for one
   update at their 3D load.
4. **The copy writes only what the lane produced** (48 bytes per mapped bone, never scale, never unmapped bones), so CBPC,
   RaceMenu and studio-pose writes stay front-owned.
5. **The lockstep sync point is the frame-job wait's return** (MainTick), on the main thread; B5's sync point is between two main
   iterations, after the lane's step, and never between SMP's write (+0x9DC) and the capture.
6. **The slice compares before it copies**: a mismatch is left as it is, so capture and redirect change no behaviour; the copy of
   matching bytes is kept so the cost is real.
7. **The probes are diagnostics** behind `CS_POSE_BACK_PROBE`, and only with the slice on.
8. **Q10's answer is "front", with the mechanism corrected**: bodies are set at the world pass from the live bones, so they follow
   whatever version the pass ran on; the open question for B5 is the shared world's lock (blocker 2), not which pose.

## Open items and risks

- **The world pass at the sync point is not built or measured as a parallel fan-out**: the 14-26 us an actor is the pass as list
  6 runs it today, on job threads beside other work.
- **The root local** (`UpdateActor3DPosition`, AE 37995, in Ragdoll post physics) is not redirected in the slice; it is the other
  lane writer of front state that main-thread logic reads through the 3D (positions come from the reference, +0x54).
- **Projectile readers** (rows 3-4) were not exercised: no run fired projectiles. A run with archers would show main-thread reads.
- **SE** runs only the quick configs; the slice's hooks resolve on SE (both ids checked by `sgids.py`), but the identity runs
  were AE only.
- **The redirect crowd run hung once** (`b4r2-crowd`: the render thread waited in `GraphHost::Async::WaitTicket` for 15.7 s at
  n40; no PoseBack frame in any stack, the main thread in DCLF's fade fold). The rerun (`b4r3-crowd`) and every other run passed.
  Logged as an intermittent render-graph hang, not attributed to the slice; watch for it.
- **SMP and CBPC under a real lane** are inferred from source and disassembly (section 5), not run.
- **The world records' size**: the slice keeps every world transform of the actor's 3D (about 40 KB an actor) for the identity
  check; B5 does not need them.

## Proposed decision-log line

300 (or next). **rw-b4: versioned NPC poses designed; a lockstep back copy proven** ([rw-b4.md](rw-b4.md)). B4's back copy is
the bone locals the lane computes, written by the pose write redirected at its leaf (SE 62933 / AE 63856: the generate, and the
ragdoll post step for graphs with their ragdoll in the world); the per-actor world pass (SE 36951 / AE 37976) is moved to the
sync point and runs there on the front, because it also drives keyframed bodies, flattened trees and face animation. The front
is the live skeleton. `Simulation::PoseBack` (`CS_POSE_BACK=capture|redirect`, off by default, no hook) keeps the back in
lockstep and copies it at the frame-job wait: over pose-watch, ragdolls, first-person-switch, stall-walk and crowd-anim, 0 world
mismatches in 0.57 billion compares outside 15 equipment attaches after the pass, and 0 local mismatches outside new actors'
equipment nodes at 3D load; redirect mode passed all five, keeping those foreign writes as today. Q10: keyframed bodies are set
from the live bone worlds at the world pass (91-99% at this update's bone world), so hit detection reads the front; every
measured `CalculateLOSLocation` and `GetLookingAtLocation` on an NPC already reads the last update's pose. Per actor at 80
placed actors: pose-write capture 3.7 us, the locals' copy about 1-2 us, the engine's world pass about 26 us (B5's sync-point
cost, to fan out over the host threads). B5's blockers, largest first: Main::Update's projectile and effects work, the shared
Havok world's lock, CBPC and HDT-SMP on the main loop (lockstep by default with them), the world pass's cost, animation events
that create projectiles. With the switch off the branch matches 824b2913f back to back; quick in four modes, the functional
suite and SE quick passed; the non-unity build is clean.
