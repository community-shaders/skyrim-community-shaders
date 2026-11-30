# Engine threading map: animation and skinning

Mapper `map-animation`, 2026-11-29. Skyrim SE 1.5.97 and AE 1.6.1170. Ghidra over HTTP (AE and SE databases, read-only), CS's
source at org_integration d1c48b7c6, and two measured runs. "id" is an Address Library id, written SE / AE. Each claim is marked
**[V]** verified (Ghidra, disassembly or measurement) or **[I]** inferred. The detailed findings with decompile excerpts are in
appendix A (F1-F9); raw address lists and run labels in appendix B.

> **CS's side has changed since this map.** It describes CS at org_integration d1c48b7c6. Stage A replaced the engine-read
> window, its leases, `WindowWriters` and the close's wait with one copy group per update that starts at the render-safe
> barrier and whose end signals stages 5-9 (`Snapshot::CopyGroup`, [../plans/rw-stagea.md](../plans/rw-stagea.md), decision
> 295). The post-render list's Sky, Shared particles and Update grass jobs run on the main thread at the frame-job wait
> ([../plans/rw-b2.md](../plans/rw-b2.md)), and the simulation lane splits Main::Update into passes
> ([../plans/rw-b5.md](../plans/rw-b5.md)). The engine's side is unchanged.

## 1. Summary

- **Animation is a chain of jobs in the serving thread's cycle, not one stage.** Per update, for every high-process actor: the behavior
  graph update, pose generate and the write of **local** bone transforms run in "Main prepare render" (`Job_Actor_animation`,
  SE 38098 / AE 39054, a per-actor fan-out); ragdoll driving in the same list (`Job_Ragdoll_animation`, 38108 / 39064, one serial
  loop over all actors). The **world** bone transforms (what skinning reads) come later, from the cells' Dynamic-node
  `UpdateSelectedDownwardPass` in `Job_Cell_animations` (38111 / 39067, "Main render scene", after main stage 5), beside the Havok
  world step; ragdoll post physics follows. Model swaps, equips and the player's 3D update are in `Job_Non_render_safe_AI`
  (38133 / 39089, "Main render end", after the world draw); face morphs in `Job_Face_morphing` (38139 / 39096, last list). F1-F7.
- **The "non-render-safe" restriction is two things.** (1) The list order: structural 3D edits and the player's 3D update run in
  "Main render end", which starts after main stage 6 (the world view drawn). (2) A cooperative per-thread **3D-work mask**
  (AE 0x14319aec0, helper SE 38080 / AE 39034): the main thread holds its bit from the update's start to the world draw's end, and
  several animation jobs hold theirs while they run; `TaskQueueInterface::ShouldUseTaskQueue` (SE 38079) makes any other thread
  defer its 3D edit to the task queue while someone else holds a bit. It is not a lock and not about transforms. F3, F6.
- **The main thread never waits for animation by event.** It waits through order: in vanilla and guest, Main::DrawFrame's wait for
  `Job_UI` (stage (0,2), list 4) implies list 3 is done; in every mode `WaitForFrameJobs` (SE 34554 / AE 35409) joins the whole
  serving cycle at the end of Main::Update. The next update's input poll ("Poll controls") is itself inside that cycle. F5.
- **Engine animation LOD exists already**: beyond 400 units (`fAnimInterpNearDist`) behavior graphs update every 0.08-0.25 s
  with pose interpolation between (`fAnimInterpMinTime/MaxTime/FarDist`), invisible actors at the maximum interval, plus a
  per-distance bone-count table (`fBoneLODDistanceScale`). Interpolation, generate and the world pass still run every update.
  Visibility comes from render-side state (`kNotVisible`, the skin stamp against `gFrameCounter`, same frame only), which CS
  produces on the game thread in native. F4, F8.
- **Measured (native Vulkan, uncapped, 16 CPUs):** 0 -> 80 added NPCs takes updates from 170 to 107 a second (+3.4 ms per update,
  about 43 us per actor). Of that, +1.1 ms is `WaitForFrameJobs` (the serial tail: Cell animations, Ragdoll post physics, Non
  render-safe AI, about 7 us per actor each) and +2.0 ms is CS's own game-thread work (the snapshot capture +12 us per actor, the
  game frame +6.5 us; Dev-Fast). The animation jobs proper (list 3) are **off** the critical path in native: list 4 waits 2.7-4.1
  ms for CS to raise stage 5 after its game half. The render thread keeps 148-166 fps. Section 4.
- **Decoupling.** No cheap way exists to drop the `WaitForFrameJobs` join (everything in the next update reads the tail's
  results). The short-term lever is CS's: raise stage 5 as soon as the capture's scene-graph reads are done (with audits) and
  cut the per-actor capture and game-half costs (O5). The real decoupling is animation as its own fixed-rate stage, run in a
  window between main iterations that do not read actors, with one clock for `NiUpdateData.time`, `gFrameCounter` and the skin
  stamps; Havok likely stays at the main rate (O3). SE and AE share the job table entry for entry, so the hook points exist on
  both.

### Sources already in the tree

- `docs/development/skyrim-engine-notes.md`: "Which frame's bit each reader sees" (the stage order in Main::Update),
  "The actors' animation stamp", "Cell animations", "Animated cell object update".
- `docs/development/plans/render-side-effects.md` S1 (stage events 5-9), S2 (frame counter), S4 (render-unsafe mask), S6, S9.
- `docs/development/plans/rel-playeranim.md` (decision 292): the engine runs "Player animation" every update; the pose watch.
- `docs/development/plans/cpu-scheduling.md` "Skyrim's job system": rings, 6-worker lists, `Finish` spins on `SwitchToThread`.
- `docs/development/plans/decoupled-input-streaming.md` 2.1-2.3: Main::Update's call order, the serving thread's job table.

## 2. State table

Ids SE / AE. "List N" = the serving list (F1/F5). Threads: M main, S serving thread, W JobThreads, R CS's render thread, F CS's
frame values sampling job (a worker). Rate coupling = what breaks if game-thread iterations run at a different rate from the
state's writer.

| State | Writer (function, thread, phase) | Readers | Sync | Rate coupling |
| --- | --- | --- | --- | --- |
| Behavior graph state (`hkbBehaviorGraph` at graph +0x208, node states, variables, events) | `BShkbAnimationGraph` update `FUN_140bb2370` (AE 63587) from `BSAnimationGraphManager` update (AE 63358) via `UpdateAnimationGraphManager` (SE 1404f1140 / AE 32899); W in list 3 (Actor animation SE 38098 / AE 39054); the player's on W in "Player animation" (SE 38099 / AE 39055); paused/menu: M | Papyrus/`GetGraphVariable*` (any thread, takes the manager lock), AI (list 2/3 jobs), plugins (Nemesis/OAR/DAR condition evaluation inside the graph's update; TDM, SmoothCam read graph vars) | manager lock (manager +0xA0, recursive, spin), sync points of list 3 | Steps by the update's delta (`VATS mult * frameDelta`). Faster updates just give smaller deltas: fine. Slower than updates (decoupled) means AI and scripts read a graph one step behind |
| Pose buffers and anim-interp timers (graph +0x220/+0x228, +0x1E8/+0x1EC, +0x230) | same | the generate in the same call | same | the interval is time based (0.08-0.25 s), so already rate independent beyond 400 units |
| Bone **local** transforms (NiAVObject +0x48..+0x78; flattened tree entries) | generate + `FUN_140bc2fe0` (AE 63856), W list 3 (the player in its own job) | the world pass (list 4); game logic reading bones' local; HDT-SMP/CBPC style physics plugins (their own hooks/threads) | none beyond the list order | written every update (interpolated between graph steps) |
| Bone **world** transforms (NiAVObject +0x7C..+0xAC), NPCs | Cell animations (SE 38111 / AE 39067) -> `FUN_14019c0f0` (AE 13291) -> `FUN_1402b3ae0` (AE 18889) Dynamic node `UpdateSelectedDownwardPass`; W list 4 after main stage 5 | vanilla renderer (accumulation, skin palettes at draw), CS DCLF frame values sampling (F, inside the engine-read window), shadow casters, hit detection and IK raycasts in the next update's jobs, camera (player), head tracking, Havok ragdoll keyframing, plugins (SMP, CBPC, Precision, TDM target points) | list order; DCLF `WindowWriters` waits for F; the cell-animation spin lock `0x1420f7628` | the one value the renderer reads. In vanilla written beside the main view's draw (mixed N-1/N). In native written after the game half, so each ticket samples the previous update's world pose (a one-update lag the engine has always had for NPCs) |
| Bone world transforms, player (third and first person) | Non render-safe AI (SE 38133 / AE 39089) -> `FUN_1407394b0` (AE 40522): `NiAVObject::Update(root, {clock, 0x2001})`, wait main stage 7, then first person; W list 6 | as above; the player camera (built from the 3D root in `PlayerCharacter::Update`, next update) | stage 7 | the camera and the body are one update apart by construction (rel-judder.md); a render-rate camera would need a render-rate body |
| Global animation clock `DAT_1420f6a40` (NiUpdateData.time) | `FUN_14019c0f0` += delta; W list 4 | every `NiAVObject::Update` the engine issues (player, TES +0x98 root, controllers) | none | steps once per update |
| Ragdoll / keyframed bodies (`bhkRagdoll`, `hkbRagdollDriver`) | Ragdoll animation (SE 38108 / AE 39064) -> `FUN_140770dc0` (AE 41373): **one serial loop over all high actors** (one W job), list 3; Ragdoll post physics (SE 38112 / AE 39068) after the Havok step (event 0xD) | Havok world step (W list 4), the bones (post physics), collision queries | list order, event 0xD, Havok world lock (I) | physics steps with the update's delta (`fMaxTime:HAVOK` caps it) |
| Havok world step | `UpdateExteriorWorldJob` (SE ? / AE 18870) or `FUN_1402b3ae0`; W list 4 | everything physical in the next update | event 0xD | physics rate = update rate (capped by `fMaxTime`) |
| Character controller position | Actor movement (SE 38097 / AE 39053) `UpdateActorMovementJob` / `UpdatePlayerMovementJob`; W list 3 | anim graph root motion (callback +0x08), `FUN_14066afa0` (graph world-from-model) | list order | |
| Animation update data inputs: visibility | `kNotVisible`: HighActorCuller (vanilla render) / CS `DecideActorPreCull` (native, M at capture) | `ModifyAnimationUpdateData` (SE ? / AE 38054) | none (read in list 3, written at the previous capture) | one update stale; fine |
| Same: skin stamp `lastAccumulatedFrameCount` (+0x80) vs `gFrameCounter` | accumulators (vanilla) / CS `ActorRate.cpp` (M, Main::Update) and `AfterRenderHalf` (counter) | `ModifyAnimationUpdateData` | none | requires "same frame": counter and stamp must step together |
| Same: camera position | `PlayerCamera::Update` (M, UpdatePlayer) | graph LOD distance | none (live node) | |
| 3D-work mask `0x14319aec0` (AE 404075) | AE 39034 / SE 38080 helper: main thread bit set by Main::Update, cleared by Main::Draw (vanilla) or `AfterRenderHalf` (native); job bits by Actor animation, Cell animations, Ragdoll post physics, Non render-safe AI | `TaskQueueInterface::ShouldUseTaskQueue` (SE 38079 / AE 0x1406d1f00) in 3D edits (`AIProcess::Update3DModel`, `FUN_140711020` death/knockdown work, equips) | `lock or`/`lock and` | a cooperative claim, not a lock; defers 3D edits to the task queue |
| Model swaps, equips, unequips | `Actor::UpdateNonRenderSafe` (SE 36642 / AE 37360) via `ProcessActorAnimSG` (AE 41381 for the body); W list 6 | the scene graph (structure), renderer | after main stage 6 (vanilla: the world is drawn) | the structural "non-render-safe" work |
| FaceGen expression state, morph queue `0x14313fa18` | `BSFaceGenNiNode::UpdateDownwardPass` (AE 26985) in the world pass | Face morphing (SE 38139 / AE 39096), W list 7 | list order | morphs drawn one update later |
| Face vertex morphs (head `BSDynamicTriShape` vertices) | `FUN_140432550` per node, W list 7 | renderer (dynamic vertex upload), DCLF sampling | list order | |

## 3. Call order relative to Main::Update (AE addresses; SE 35565 / AE 36564, AE 0x140645ea0)

Left: the main thread. Right: what the serving chain runs meanwhile. `(g, n)` is stage event n of group g (0 jobs, 1 main).

```
MAIN THREAD (Main::Update)                         SERVING THREAD + JobThreads
-----------------------------------------------    ------------------------------------------------------------
+0x3E   BSThreadStagesManager frame start (resets events)
0x14064613f StartFrameJobs (SE 34555 / AE 35408) -> list 1 "Main update cells":
                                                      TES animation (non-actor cell refs; sets (0,0x18)),
                                                      combat manager, partial terrain update
                                                      end: set (0,1), wait (1,1)
Main::UpdatePlayer (SE 35581 / AE 36581):
  PlayerCharacter::Update (SE 39375 / AE 40447),
  camera helper sets (1,2), PlayerCamera::Update
BSTreeManager (tree wind clock)
0x140646187 wait (0,0x18)   <- TES animation done
ProcessLists update (actors, main thread)
housekeeping round robin, TES grid update
0x1406466cf..f9 set (1,1) (1,2) (1,3) (1,4)  ---->  list 2 "Main update player": Actor update (per actor, W) ...
                                                      Wait Player Update 1 waits (0,3),(1,2); end waits (1,3)
                                                    list 3 "Main prepare render":
                                                      Actor movement (per actor, W)  | sync
                                                      Player animation (one job, W)   + Detection, Pick ref, Auto aim...
                                                      | sync on player signal
                                                      Actor animation (per actor, W, list 5 fan-out; sets (0,7))
                                                      | sync
                                                      Ragdoll animation (ONE loop over all high actors; sets (0,9))
                                                      | sync ... end waits (1,4)
0x140646753 wait (0,1)      <- list 1 done
late ProcessLists, projectiles, TES late node update (TES +0x98 Update)
scene cull setup, room walk
0x140646937 Main::DrawFrame (SE 35556 / AE 36555)
  vanilla/guest: Main::Draw:
    sun cull, set (1,5) --------------------------->  list 4 "Main render scene" (after list 3 ends):
    primary culls, world draw, set (1,6)               Quest for events, UI (sets (0,2)), process lists, ...
    first person, set (1,7)                            Wait For Shadow Culling waits (1,5)
  wait (0,2) <- Job_UI (so list 3 is done)             Cell animations: Havok step (0,0xD), world pass of every cell's
  DrawInterface, set (1,8); Unlock, set (1,9)            Dynamic node (NPC bone WORLD transforms, facegen step); (0,0xE)
                                                       Ragdoll post physics waits (0,0xD); (0,0xF)
  native routed: CS thunk instead:                     IO ... end waits (1,6)
    capture, game half (window open,                 list 5 "Main render 1st person": garbage, ref movement, path,
    frame values sampling kicked),                     avoidance, Havok reset, particles, pathing; end waits (1,7)
    window close (waits for the sampling),          list 6 "Main render end":
    AfterRenderHalf: mask clear, counter+1,            Non render-safe AI: per actor ProcessActorAnimSG (model swaps,
    set (1,5)..(1,9) ------------------------------>     equips, fades), player 3D Update (waits (1,7)), PostAIJobUpdate
    publish, PaceGameUpdate (update cap wait)          Animated cell object update (Havok node transforms)
                                                       Post process (task queues, Papyrus), Poll controls (input)
                                                       end waits (1,8),(1,9)
                                                    list 7 "Main post render": Face morphing (per face, W), sky,
                                                       shared particles, grass
0x140646948 UpdateTimeManager (next delta)
0x14064694d WaitForFrameJobs (SE 34554 / AE 35409) <- the whole chain
then (paused only) inline copies, sound, task queues
```

Notes:

- In native the stage events 5-9 are raised together after the game half, so lists 4-7 run strictly after the game half. In
  vanilla, list 4 starts at the sun cull, in the middle of Main::Draw.
- Input is polled by "Poll controls" in list 6 and read by the next update's `PlayerCharacter::Update`
  (decoupled-input-streaming.md 2.2). So input of update N+1 is gated by every NPC job of update N that precedes it in the chain.

## 4. Why many animating NPCs slow the main thread

### 4.1 The mechanism (from sections 3 and the findings)

1. **One frame fence.** Main::Update ends in `WaitForFrameJobs` (SE 34554 / AE 35409), which waits for the serving thread's whole
   cycle: seven serving lists, one after another. Every per-NPC job of the update (actor update, movement, animation, ragdoll,
   the world pass, ragdoll post physics, non-render-safe AI, face morphs) is inside that cycle. The next update cannot start
   until all of it is done, and its input poll ("Poll controls", list 6) is itself inside it.
2. **Serial chain, parallel lists.** Within a list the entries run on up to 6 JobThreads, but the lists run strictly one after
   another, and inside them several pieces are one job over every actor:
   - `Job_Ragdoll_animation` (AE 39064): one loop over every high actor on one thread (F2).
   - The world pass: one `UpdateSelectedDownwardPass` of each cell's Dynamic node (`FUN_1402b3ae0`, AE 18889). Every actor in
     the player's cell is walked by one thread (F6).
   - The Havok step (`UpdateExteriorWorldJob`, AE 18870): one job, then Ragdoll post physics waits for it (event 0xD).
   - Non render-safe AI: per-actor jobs, then the player's 3D update, `PostAIJobUpdate` and Post process serially.
   - The player's animation is synced before any NPC's (F5).
3. **In native, the tail starts late.** CS raises stage events 5-9 only after its game half (F9). So list 4 onward (the world
   pass, physics, ragdoll post physics, non-render-safe AI, face morph) all run after the capture and game half, on the main
   thread's critical path when updates are uncapped. In vanilla list 4 starts at the sun cull, overlapped with Main::Draw.
4. **CS's game half scales with actors too.** The capture (`Snapshot` Build) and the game frame (DCLF's game half, the frame
   values sampling it waits for at the window close) read every actor's 3D.
5. **Lock contention is minor.** The per-manager animation lock (+0xA0) is per actor; the cell-animation lock `0x1420f7628` is
   held by one job; the main thread spins on `SwitchToThread` only inside `JobList::Finish` it calls itself (none on the
   animation lists). The main thread's waits are kernel waits (`WaitForSingleObject` in `WaitForFrameJobs`).

### 4.2 Measurement

Runs `map-animation-crowd-nv` (`1129-141223-map-animation-native-vulkan-crowd-anim-map-animation-crowd-nv`) and
`map-animation-crowd-d3d11` (`1129-141417-map-animation-d3d11-crowd-anim-map-animation-crowd-d3d11`), config `crowd-anim.toml` (appendix B): the pinned scene, uncapped updates ("Update Rate
Cap" 0, no frame limit), stall probe on, 16 CPUs, no CPU saturation (`cpu_load` 0 s). Segments: n0 (the scene's own actors),
n40 and n80 (40 and 80 melee bandits placed at the player with `player.placeatme 1bcd8 40`, combat AI off). Dev-Fast build
(/Od for CS's code; the engine's jobs are the engine's own code, so their times are representative). Means per update, in
microseconds; the job columns are the stall probe's per-job wall times (EngineZones' `job N: name` sites).

**Native Vulkan** (routed updates):

| Part (mean us per update) | n0 | n40 | n80 | slope per added actor |
| --- | --- | --- | --- | --- |
| Updates per second | 170 | 122 | 107 | |
| Renders per second (render thread) | 166 | 153 | 148 | |
| Main::Update | 5,886 | 8,209 | 9,320 | +43 |
| CS's DrawFrame thunk (all of the below three and the rest) | 3,323 | 4,659 | 5,353 | +25 |
| - `cs.capture` (snapshot Build) | 536 | 1,202 | 1,491 | +12 |
| - `cs.game_frame` (CS's game frame: DCLF game half, caster selection, UI) | 1,994 | 2,366 | 2,517 | +6.5 |
| - rest of the thunk (AfterCapture incl. the actor pre-cull, the window close's wait for sampling, AfterRenderHalf, publish) | 793 | 1,091 | 1,345 | +7 |
| `WaitForFrameJobs` (main thread blocked on the serving chain) | 1,855 | 2,628 | 2,986 | +14 |
| Main::UpdatePlayer | 219 | 243 | 256 | +0.5 |
| job: Wait For Shadow Culling (list 4 blocked until CS raises stage 5) | 2,689 | 3,646 | 4,114 | |
| job: Actor update (list 2) | 107 | 161 | 278 | +2.1 |
| job: Actor movement | 178 | 269 | 280 | +1.3 |
| job: Player animation | 80 | 94 | 96 | 0 |
| job: Actor animation (fan-out over 6 workers) | 162 | 353 | 470 | +3.9 |
| job: Detection | 107 | 307 | 376 | +3.4 |
| job: Cell animations (Havok step, Dynamic-node world pass) | 762 | 1,134 | 1,310 | +6.9 |
| job: Ragdoll post physics | 412 | 778 | 971 | +7.0 |
| job: Non render-safe AI | 314 | 617 | 843 | +6.6 |
| job: Face morphing | <40 | 62 | 62 | |

**d3d11** (the engine renders on the main thread; CS loaded):

| Part (mean us per update) | n0 | n40 | n80 |
| --- | --- | --- | --- |
| Updates per second | 40 | 36 | 34 |
| Main::Update | 24,775 | 27,679 | 29,882 |
| Main::DrawFrame (the engine's render, plus CS's capture) | 8,347 | 11,173 | 12,862 |
| `WaitForFrameJobs` | 214 | 307 | 438 |
| `WaitForJobTask #2` (0x140646753, list 1's end) | 15,511 | 15,368 | 15,667 |
| job: Partial Terrain Manager Update | 15,837 | 15,718 | 16,040 |
| job: Cell animations / Ragdoll post physics / Non render-safe AI | 757 / 495 / 402 | 1,055 / 817 / 622 | 1,218 / 970 / 860 |
| job: Actor animation | 210 | 370 | 464 |

What it shows:

1. **The engine's NPC jobs cost the same in both modes** (Cell animations, Ragdoll post physics, Non render-safe AI, Actor
   animation: within 10% of each other at n80). About 7 us per actor per job for the three serial tail jobs, 4 us for the
   parallel animation fan-out (16 CPUs) [V].
2. **Native: the NPC animation proper (list 3) is not on the critical path.** "Wait For Shadow Culling" (list 4's first entry)
   waits 2.7-4.1 ms for CS to raise stage 5, so list 3 is long finished by then. What the main thread waits for at
   `WaitForFrameJobs` (1.9 -> 3.0 ms) is the tail: Cell animations + Ragdoll post physics (list 4), list 5, Non render-safe AI
   (list 6), face morphs (list 7). Their sum at n80 is about 3 ms, the measured wait [V].
3. **Native: CS's own game-thread work grows with actors as much as the engine's tail does.** Of the +3.4 ms per update from n0 to
   n80, +2.0 ms is inside CS's DrawFrame thunk (+0.95 the capture, +0.5 the game frame, +0.55 the rest), +1.1 ms is
   `WaitForFrameJobs` [V]. Dev-Fast is /Od for CS's code, so CS's share is overstated against an /O2 build; the engine jobs are not.
4. **d3d11: the main thread waits in a different place.** `WaitForFrameJobs` is short (0.2-0.4 ms) because list 4 onward overlap
   Main::Draw (stage 5 is set at the sun cull). The cost of actors shows in Main::DrawFrame instead (+4.5 ms: the engine draws
   them on the main thread). [Aside, outside this area: in d3d11 the main thread also waits 15.5 ms every update for list 1's
   "Partial Terrain Manager Update" (`WaitForJobTask #2`), against 0.1 ms in native; it looks like a timer-resolution sleep.
   Reported to the lead for the streaming map; not investigated here.]
5. **The render thread barely notices** (166 -> 148 renders a second): the coupling is the game thread's.
6. So "many NPCs slow the main thread" is, in native, (a) the serving chain's serial tail after stage 5, which `WaitForFrameJobs`
   joins, plus (b) CS's per-actor capture and game half, which runs before stage 5 and so delays the tail's start. Reducing (b)
   or starting the tail earlier (stage 5 raised as soon as the window closes for DCLF's sampling, before the rest of the game
   half) shortens the critical path without any engine change.

## 5. Decoupling options

The goal: the main thread's iteration (input, player, camera, publish) must not slow down when many NPCs animate. Today every
NPC's animation, world pass, ragdoll, non-render-safe AI and face morph sits in the serving chain that `WaitForFrameJobs` joins
at the end of each update. Options, cheapest first.

### O1. Tune the engine's own animation LOD (INI only)

`fAnimInterpNearDist`, `fAnimInterpFarDist`, `fAnimInterpMinTime`, `fAnimInterpMaxTime` (F4) already run far behavior graphs
at 4-12 Hz with pose interpolation. Lowering the near distance or raising the min time cuts the graph update cost (the largest
part of `RunOneActorAnimationUpdateJob`) for most NPCs.

- Cost: none. Risk: visibly choppier mid-distance NPCs; the interpolation, generate and world pass still run every update.
- Does not decouple anything; it shrinks the slope. Measure the graph update's share first (open question Q2).

### O2. Stop joining the tail lists every update (pipeline the frame jobs one update deep)

Let Main::Update N+1 start while "Main render scene" to "Main post render" of update N still run, and join them before the
first point of N+1 that needs them.

- What needs them in N+1: list 1 (TES animation, terrain), the player update (camera reads the 3D root that Non render-safe AI
  moved), list 2/3's actors (read bones' world, Havok results, equips), the task queue drain (Post process job, Papyrus). In
  practice nearly everything in N+1 reads what lists 4-7 wrote. The earliest join would be `StartFrameJobs`, which only moves
  the wait from the end of N to the start of N+1: the main thread still waits the same time per iteration.
- Blockers: the serving thread is one in-order chain with per-update events reset at Main::Update's start
  (`BSThreadStagesManager` frame start, Main::Update +0x3E); a second cycle cannot start until the first ends. Rejected for the
  same reason in decoupled-input-streaming.md section 5.4.
- Verdict: no gain on its own.

### O3. Animation as its own fixed-rate stage (recommended direction, large)

Run the NPC animation chain (Actor animation, Ragdoll animation, the world pass of the Dynamic nodes, Ragdoll post physics,
the NPC part of Non render-safe AI, Face morphing) at a fixed rate (for example 60 Hz, or the render rate) on its own, and let the
main thread iterate faster with only the player, camera, input and publish. Per main-thread iteration the NPC cost then is
zero on most iterations, and a full step every 1/60 s.

What it takes:

1. **Split the serving chain.** Today one `idParallelJobList` per serving list holds both player and NPC entries. The NPC entries
   (Actor update, Actor movement, Actor animation, Ragdoll animation, Cell animations' Dynamic-node pass, Ragdoll post physics,
   ProcessActorAnimSG, Face morphing) go to a second chain driven by an accumulator of game time. Hook points: the serving list
   builder `FUN_1405fc5c0` (AE 35419) or the entries themselves (SE 38094/38097/38098/38108/38111/38112/38133/38139, AE
   39050/39053/39054/39064/39067/39068/39089/39096), returning at once on iterations that do not step, and stepping with the
   accumulated delta on those that do (the engine already handles long deltas: anim-interp and `fMaxTime:HAVOK`).
2. **One clock.** `DAT_1420f6a40` (the NiUpdateData time), `gFrameCounter` and the skin stamps (F8) step with the animation
   stage, not the main iteration, or the visibility test breaks (actors seen as invisible at 0.25 s graph rate).
3. **Double-buffer what the main iteration reads.** The main iteration's readers of NPC bones (the player's hit tests and IK
   raycasts against NPCs, AI detection in lists 2/3, the camera when locked on, plugins such as TDM and Precision) must read a
   consistent pose: either the last completed animation step (a published copy of bone world transforms for every high actor,
   which is what DCLF's frame values already sample for drawing) or the live one while the stage is idle. The engine has no such
   copy; every reader reads `NiAVObject::world` in place. So the realistic rule: **the animation stage runs only between main
   iterations that do not read actors** (a window, like the engine-read window), and the main iteration skips actor-reading work
   on iterations where the stage runs. That is a scheduling rule, not a data copy, and it keeps engine code unchanged.
4. **Havok.** The world step (event 0xD) is shared by NPCs, the player's character controller and loose objects. Keeping the
   player responsive at a higher rate means the Havok step stays at the main rate (or the player controller's integration is
   split from the world step, which the engine cannot do). So physics probably stays on the main iteration, and only ragdoll
   post physics moves with animation.
5. **The 3D-work mask** stays as is: the stage sets its bit like Actor animation does, so structural edits from other threads
   queue (F3).
6. **CS side:** DCLF's frame values sample per ticket. With animation at its own rate, a ticket would sample palettes only when
   the stage published a new pose (a pose epoch), and repeat the rows otherwise. The rules already cover it: rows reach the GPU
   only through staged records (rule 10), repeats draw still what did not move (rule 9).

Costs and risks: large. Every NPC-reading engine path in the main iteration needs an audit. Mods that hook actor updates (SKSE
plugins iterating `ProcessLists` each update, CBPC/SMP running per frame on bone transforms, OAR/Nemesis in the graph update)
assume one update = one animation step. SE and AE share the table (F1) and every entry has a pair, so the hook points exist on
both; offsets in the bodies differ.

### O4. Shorten the serial parts inside the chain (moderate, keeps the coupling)

From the measurement (section 4) the serial pieces are: Ragdoll animation (one loop over every high actor on one thread), the
Dynamic-node world pass (one `UpdateSelectedDownwardPass` per cell, so every actor in a cell is walked by one thread), the
Havok step (`iNumThreads:HAVOK` = 1), the player's part of Non render-safe AI, and the serving thread's own list-to-list hand
offs. Splitting the Dynamic-node pass per actor (each actor's 3D root `UpdateSelectedDownwardPass` as its own job) is the
largest single lever if the measurement confirms it. Risk: the pass's order (mounts before riders, the parent node's world
before the child) must hold; actors are siblings under the Dynamic node, so per-actor jobs are independent except mounts.

### O5. Start the tail earlier and shrink CS's per-actor game half (small, measurable now)

In native, lists 4-7 start only when `SideEffects::AfterRenderHalf` raises stage 5 after the whole game half (F9); "Wait For
Shadow Culling" waited 2.7-4.1 ms for it (section 4.2). The engine's own contract only needs stage 5 after the last reader of
the NPC world transforms and Havok state on the game side, which is DCLF's frame values sampling inside the engine-read window
(`WindowWriters` already holds Cell animations until the sampling is done).

- Raise stage 5 (and the mask clear) right after the capture's last scene-graph read, and let `WindowWriters` keep Cell animations
  and Animated cell object update behind the sampling job as today; raise 6-9 at their current point. Then the world pass,
  Havok step and ragdoll post physics overlap CS's game frame instead of following it. Risk: anything else in CS's game half that
  reads NPC world transforms, Havok bodies or the scene structure after the capture (shadow caster selection, the light walk,
  UI producers) would race list 4, and so would list 4's other post-stage-5 entries: `IO` (3D attaches of finished loads), `VM render-safe`, `Low messages`, `Reset Low list helper`. Each needs an audit or a lease (the same rule as the frame values sampling).
- Cut the capture's per-actor cost (+12 us per actor in Dev-Fast) and the game frame's (+6.5 us), and start the sampling job sooner
  (decision 292's follow-up, rel-playeranim section 9). These do not decouple; they remove CS's share of the slope.
- Expected gain, from the n80 numbers: up to the 4.1 ms list 4 waits minus the sampling's own time, bounded below by the tail's
  ~3 ms. Measure with the same config (`crowd-anim.toml`).

## 6. Open questions

1. **Does the Dynamic-node selective pass reach every NPC skeleton?** Verified: `FUN_1402b3ae0` (AE 18889) calls vfunc +0x168 on
   `cell3D->children[4]`. Not traced: that actors' 3D roots and bones carry the selective-update flags it follows, and the exterior
   path through `FUN_140221e60` (grid cells). A hardware write watch on one NPC bone's world translate (+0xA0) would settle the
   writer and thread in one run (the method in the water-normals note).
2. **What share of `RunOneActorAnimationUpdateJob` is the behavior graph update vs the interpolation/generate?** Decides whether
   O1 (INI LOD) helps. A Tracy zone or the stall probe on `FUN_140bb2370` vs `FUN_140bb2a40` would tell.
3. **Which game-side readers of NPC bone world transforms run in the main iteration** (hit detection, IK raycasts, head tracking,
   `Detection`, plugins)? Needed for O3's "window" rule.
4. **Does CS's game half read NPC world transforms, Havok bodies or scene structure after the capture** (shadow caster selection,
   the light walk, UI producers)? Needed before O5 raises stage 5 early.
5. **The d3d11 15.5 ms wait for "Partial Terrain Manager Update"** (`WaitForJobTask #2`) every update, absent in native: likely a
   timer-resolution sleep. Outside this area; flagged for the streaming map.
6. **`DeferredUpdate` (`DAT_1431be0d0`, 0x140ba4f20):** who creates it and whether any path enables it on PC (`bUseSPUGenerate` is 0).
   If a consumer thread exists, it is a ready-made way to move generate off the update's jobs.
7. **SE offsets inside the bodies** (the update data fields, graph +0x1E8 etc.) were not re-read on SE; the table, the job entries
   and ShouldUseTaskQueue were. The SE program's names are sparse (Ghidra), so SE ids come from the table and address-library.
8. **Plugins:** CBPC (18 threads, scaling with updates, cpu-scheduling.md), HDT-SMP, OAR/Nemesis and TDM hook the animation or bone
   transforms. How each behaves with animation at its own rate is unknown.
9. **Is `FUN_14019c3e0` (AE 13292, `NiAVObject::Update(TES +0x98)`, main thread) a world-root update** that also reaches actors?
   +0x98's node was not identified.

## Appendix A. Findings (engine reference)

### F1. The serving thread's job table (AE 0x142011920, 16-byte `{fn, name}` entries) [V]

Read with Ghidra `read_memory` (AE 1.6.1170; the SE table at 0x141dee210 has the same entries in the same order, SE ids below).
Each `JobListEnd` closes one serving list. The serving thread (JobListManager, AE id 35423, SE id 34567, below normal priority)
runs the lists one after another. The entries of one list are jobs that run in parallel on the JobThreads between sync markers
(F5). An entry that builds its own job list (`GetJobListByIndex(n)`, `QueueJob`, `Begin`, `Finish`) fans out again and waits for
it, helping. List names as `SetupJobLists` builds them: "Main update cells", "Main update player", "Main prepare render", "Main
render scene", "Main render 1st person", "Main render end", "Main post render".

SE / AE ids of the entries used below: Actor update 38094 / 39050, Actor movement 38097 / 39053, Actor animation 38098 / 39054,
Player animation 38099 / 39055, Ragdoll animation 38108 / 39064, Cell animations 38111 / 39067, Ragdoll post physics 38112 / 39068,
Non render-safe AI 38133 / 39089, Face morphing 38139 / 39096, Animated cell object update 38143 / 39100; the signal/sync marker
34545 / 0x1405fadb0 [V].

| Serving list | Entries (function, AE address) |
| --- | --- |
| 1 Main update cells | TES animation 0x1406d2420, Water audio, Texture update, Combat manager 0x1406d23f0, Partial Terrain Manager Update 0x1406d3880 |
| 2 update player | Actor update 0x1406d2540, Wait Player Update 1 0x1406d2510 |
| 3 prepare render | Actor update end, **Actor movement** 0x1406d2600, Actor movement signal/sync, **Player animation** 0x1406d2780, Player Anim signal, Animation files 0x1406d2890, Movement avoid box, Detection, Pick reference, Auto aim, Player Anim sync, **Actor animation** 0x1406d2670, Actors Update SigSync, **Ragdoll animation** 0x1406d28f0, VM update, Ragdoll signal/sync, ClonePools Update, Combat and magic, Destructible |
| 4 render scene | Quest for events, Quests/Scenes update sync, UI, Process lists, Update low list helper 1-3, Script clear, Wait For Shadow Culling 0x1406d2800, Shadow Culling sync, **Cell animations** 0x1406d29d0, **Ragdoll post physics** 0x1406d2aa0, World update sync, Reset Low list helper, Low messages, VM render-safe, IO 0x1406d3060 |
| 5 render 1st person | Garbage, Garbage signal/sync, Ref movement, Path update, Bounds manager, Avoidance manager, Sleep manager, AI signal/sync, Havok reset, Havok signal/sync, Post swap, Particles, Pathing and nav-mesh |
| 6 render end | **Non render-safe AI** 0x1406d3210, Anim SG signal/sync, **Animated cell object update** 0x1406d3770, Cell update signal/sync, Post process, Poll controls |
| 7 post render | **Face morphing** 0x1406d36b0, Sky, Shared particles, Update grass, End signal/sync, Post reset |

After the table (0x142011df0..) come the dynamic list descriptors `uiDynamicPreRenderBatch:JobList` and
`uiDynamicActorAnimBatch:JobList` (AE 0x142011e20; the 6-thread request at 0x142011e48 that cpu-scheduling.md names is this
descriptor's thread count) [V for the strings, I for which list each sizes].

### F2. The animation jobs, decompiled (AE) [V]

| Job | Body |
| --- | --- |
| `Job_Actor_update` 0x1406d2540 | job list 3: `ProcessLists` 0x140770410 queues per-actor updates, Begin, Finish, then `SetJobTaskEvent(4)` |
| `Job_Wait_Player_Update_1` 0x1406d2510 | `WaitForJobTask(0, 3)` then `WaitForJobTask(1, ...)`: waits for the main thread's stage events (the player update) |
| `Job_Actor_movement` 0x1406d2600 | job list 4: `ProcessLists` 0x140769c60 queues movement per actor, Begin, Finish |
| `Job_Player_animation` 0x1406d2780 | `BGSFootIkRaycastInterfaceDB::sub(db)` (foot IK raycast DB reset/flip), then 0x140770ca0: `player->vtbl[1000/8 = 0x3E8 UpdateAnimation](player, VATS time multiplier * frame delta)`. **One job (on a JobThread), not fanned out.** |
| `Job_Actor_animation` 0x1406d2670 | sets its thread's bit in the 3D-work mask (F3), job list 5: 0x1407709c0 queues `RunOneActorAnimationUpdateJob` 0x140776a90 per actor handle (a scrap array built by 0x140777480 from `ProcessLists +0x30`) and `RunOneActorUpdateSkyCellSkinJob` for a second array; Begin, Finish, Clear; `SetJobTaskEvent(7)`; restores the mask bit |
| `Job_Ragdoll_animation` 0x1406d28f0 | 0x140770dc0: for each high actor handle (`ProcessLists +0x30`, count `+0x40`), skipping actors with flag bit 21 at `+0x10`, gets the ragdoll/`bhkCharRigidBodyController`-like object (0x140662910) and drives it (0x140e98d40 with the collision filter, 0x140e999e0); one job, serial over all actors, TLS memory context 0x3A; `SetJobTaskEvent(9)` |
| `Job_Ragdoll_post_physics` 0x1406d2aa0 | `WaitForJobTask(0, 0xD)`, sets its mask bit, job list 8: 0x140770f40 queues `UpdateRagdollPostPhysics` per high actor; Begin, Finish; 0x1407c72a0; restores the bit; `SetJobTaskEvent(0xF)` |
| `Job_Non_render_safe_AI` 0x1406d3210 | sets its bit twice (nested), `SetJobTaskEvent(0x13)`, `ProcessLists` 0x140771200(1), job list 9: 0x140771220 queues per-actor work; Begin, Finish; 0x140771a50; **`0x1407394b0(player)`** (the player's 3D update, AE id 40522, rel-judder.md); 0x14070e250(player +0xF8); 0x140771200(0); `SetJobTaskEvent(0x17)`; restores one bit; `Main::PostAIJobUpdate`; `SetJobTaskEvent(0x14)`; restores the other |
| `Job_Face_morphing` 0x1406d36b0 | job list 12: `impl_Job_Face_morphing` 0x140432f90 queues the facegen morph jobs; Begin, Finish |

`ProcessLists +0x1e6` is the "run actor updates" gate both 0x1407709c0 and 0x140770ca0 check [V]. `ProcessLists +0x30/+0x40` is
the high-process actor handle array [V by use; matches CommonLib `highActorHandles`].

### F3. The "render-unsafe" 3D-work mask (AE 0x14319aec0, AE id 404075) [V]

This is the restriction the effort wants removed. Mechanics, from the decompiles:

- Each thread gets one bit, lazily assigned in TLS `+0x688` from the counter `0x142013ae0` (`1 << (n + 1)`) [V].
- A job that may edit the scene graph ORs its own bit in at its start and restores the old state at its end (`FUN_1406d1f90(wasSet)`:
  set or clear with `lock or`/`lock and`) [V]. Jobs that do this: Actor animation, Ragdoll post physics, Non render-safe AI (twice) [V].
  The main thread's bit is set by Main::Update (AE 39034 with 1) and cleared by RenderPlayerView after the world draw
  (AE 39034 with 0; SE 38080) [V, render-side-effects.md S4].
- `TaskQueueInterface::ShouldUseTaskQueue` (AE 0x1406d1f00):

  ```c
  bool ShouldUseTaskQueue() {
      if (!FUN_1405fc020(1)) return false;          // the frame's job cycle is active
      uint me = tls->threadBit;                        // TLS +0x688
      return (g_3dMask /*0x14319aec0*/ & ~me) != 0;    // some OTHER thread holds the scene graph
  }
  ```

  So "a thread other than me is inside a scene-graph-editing phase" makes the caller defer its 3D edit (attach, detach, model
  swap in `AIProcess::Update3DModel`) to the task queue, which the main thread drains later (Main::Update +0xB1C.., "task
  queues", decoupled-input-streaming.md 2.1) [V for the test; I for every caller].
- Meaning: the bit is a **cooperative scene-graph write claim**, not a lock. While the main thread renders (bit set from the
  update start to the world draw's end), job threads that want structural 3D changes queue them. Actor animation sets its own
  bit, so while it runs any other thread's 3D change also queues [V]. The name "Non render-safe AI" is the AI work that may only
  run after the world was drawn: its list ("render end") starts after stage event 6, and it waits on 7 before the first-person
  update [V via rel-judder.md; I for the full list of what it does].
- CS native: decision 14/34: `SideEffects::AfterRenderHalf` clears the main thread's bit (the engine's clear in Main::Draw,
  AE 36559 +0xA0F / SE 35560 +0xA01, is thunked out), and phase 7 put it right after the capture.

### F4. One actor's animation update, top to bottom (AE) [V unless marked]

Per NPC, on a JobThread (job list 5, from `Job_Actor_animation`):

```c
// RunOneActorAnimationUpdateJob 0x140776a90 (data = the actor's handle)
actor = handle.GetSmartPointer();
dt = VATS::GetGlobalTimeMultiplier() * g_frameDelta;     // the update's delta (INISettingCollection singleton slot = the frame time)
FUN_14066afa0(actor);        // push the 3D root's world transform into each behavior graph's character (under the manager lock)
FUN_1402f75f0(actor);        // pending biped/armor 3D attach work for the reference (attach, Update(0,0), FUN_1402d94a0, FUN_1401d42f0)
FUN_1402f7730(actor);        // tick and expire timed entries at refr +0x68 (decrement by the frame delta, free at <= 0)
FUN_1402f78b0(actor, dt);    // the animation proper (below)
FUN_140711020(actor->currentProcess, actor);
FUN_14066ae70(actor, dt);    // character controller follow-up: vfuncs 0x910/0x918 when the controller's +0x29C is in range
```

`FUN_1402f78b0` (TESObjectREFR's animation update; the player's own is `PlayerCharacter::UpdateAnimation` 0x1407393a0, which does
the same for the first- and third-person 3D):

```c
tls->memContext = 0x3A;                       // TLS +0x768: the animation memory context
BSAnimationUpdateData d = { .deltaTime = dt, ... .forceUpdate(+0x2A) = FUN_1402e8570(refr) };
refr->vtbl[0x3C8](refr, &d);                  // ModifyAnimationUpdateData: Actor 0x1406a3750, Player 0x14074e7a0
IAnimationGraphManagerHolder::UpdateAnimationGraphManager(refr + 0x38, &d);   // 0x14054c1f0 -> BSAnimationGraphManager update 0x140ba3c50
biped = refr->vtbl[0x3F8](refr);              // the BipedAnim (42 slots of 0x78 bytes)
for each of 42 biped slots: FUN_140212310(ctx, slot)   // update each worn item's own animation/3D (I: per-slot item controllers)
```

`Actor::ModifyAnimationUpdateData` 0x1406a3750 fills the update data. Fields as used:

| Offset | Value | Source |
| --- | --- | --- |
| +0x00 | delta time | caller |
| +0x08 / +0x10 | callback 0x14069f770 and its argument (the actor): runs after the behavior graph's `update`, before `generate` (the root motion / character controller hand-off, I) | |
| +0x18 | `&Main::WorldRootCamera()->world.translate` (+0xA0): the **camera position** the LOD uses | the live world camera node |
| +0x20 | actor +0xE0 | |
| +0x28 (u16) | bones-to-generate limit: 0xFFFF in ragdoll; `iMinBonesToGenerateWhileSitting:Animation` (5) when sitting (`+0xC8 & 0x3C000 == 0xC000`); 3 with actor `+0x204` bit 23 | |
| +0x2A | forceUpdate: `FUN_1402e8570` (refr vfunc 0x100, or a door), or the actor is a teammate/combat-relevant (vfunc 0x240 with a default object, `+0xC8` state 9) or `+0x204` bits 17/29 | |
| +0x2B | `FUN_14069e840`: graph variables (three `FixedStrings` +0x578/+0x580/+0x588 bools) all false: interpolation allowed | the graph, under its lock |
| +0x2C | **isVisible**: 3D present and not `kNotVisible` (3D `+0xF4` bit 20) unless race flag `+0x108` bit 7; else `gFrameCounter - skinShader->lastAccumulatedFrameCount (+0x80) < fMaxFrameCounterDifferenceToConsiderVisible` (0.0667: the same frame only) | **render-side state** (the pre-cull and the accumulators' stamps, render-side-effects.md S6/S9) |
| +0x2D | `bUseSPUGenerate:Animation` (default 0) and not in ragdoll | PS3 leftover; selects the deferred generate path below |
| +0x2E | not in a "sync" set (FUN_140548620 on 0x143137780) and not mounted | |

`BSAnimationGraphManager` update 0x140ba3c50 (the manager as `param_1`; Ghidra's decompile drops `this` at the call):

1. Takes the manager's lock (`Mutex::Lock1` on manager +0xA0; a recursive owner-thread-id lock that spins) [V].
2. Sync of graph variables and bound channels (`+0x10` array, `FUN_140ba57b0`), then each graph's pre-step (`FUN_140bb2b30`).
3. Each graph: `BShkbAnimationGraph` update `FUN_140bb2370(graph, &d, events)`: the **behavior graph update** (`graph +0x208`
   is the `hkbBehaviorGraph`, its vfunc +0x28 is `update(context, dt)`, `graph +0xC0` the `hkbCharacter`), then the callback
   (+0x08), then `FUN_140bb0460` (up to 5 rounds of event dispatch: annotations and behavior events copied out to the
   manager's event array). Then foot IK (`FUN_140ab9eb0` on `graph +0x100`) when `bFootIK:Animation` (1) and the character
   has a foot IK driver (`+0x110 +0x40 +0x88`).
4. Releases the lock. Events out (`FUN_140bb2920`) for graphs with pending events.
5. **Generate**: unless the deferred-update object exists and is enabled (`DAT_1431be0d0`, created by 0x140ba4f20 with a
   128-count semaphore; `DeferredUpdate`), retakes the lock and runs `FUN_140bb2a40(graph, &useSpu)` per graph: the pose
   generate (`FUN_140bafda0(graph, bonesToGenerate +0x240)`) and **the write of the generated pose into the skeleton's
   NiNode local transforms** (`FUN_140bc2fe0(skeletonMapper, bones +0x160, count)`) [V for the calls; the write's target is
   I from the argument shapes, the bone array at graph +0x160 with 0x80-byte entries whose +0x70 is the NiNode].
   Otherwise the manager is pushed to the deferred queue (spin with `Sleep(0)` until accepted) and its semaphore released:
   generate runs on a consumer thread. With `bUseSPUGenerate=0` the queue path is not used [I: the flag only matters with the
   queue present].

**Animation LOD by distance ("anim interp")** in `FUN_140bb2370` [V]:

- Two countdown timers per graph (+0x1E8, +0x1EC) and two pose buffers (+0x220, +0x228, swapped each real update).
- Unless forceUpdate (+0x2A), and when interpolation is allowed (+0x2B) and the actor is visible (+0x2C, or the buffers hold a
  valid pose): the squared distance from the camera (+0x18) to the graph's root node (`graph +0x218`, world translate +0xA0),
  scaled by the root node's `+0xF0` (I: the camera FOV factor via `DAT_141ad2930 / x`), picks an update interval:
  `fAnimInterpNearDist` 400 -> `fAnimInterpMinTime` 0.08 s, lerped to `fAnimInterpFarDist` 800 -> `fAnimInterpMaxTime` 0.25 s.
  An invisible actor gets FLT_MAX distance, so the maximum interval. `fAnimInterpSlop` 0.25 lets the interval stretch.
- While the timer has not run out the behavior graph is **not** updated: `FUN_140baf880` picks the bone count and
  `FUN_140bafda0` **interpolates** between the two stored poses (`+0x230` blend weight `1 - t/(t - t')`) and writes that.
- `FUN_140baf880` is a second LOD: the number of bones to generate from a per-graph distance table (`graph +0x190`, count
  `+0x1A0`, 8-byte entries `{float distSq, u16 bones, u8 flag}`), scaled by `0x1420224a0 / rootNode +0x78` (scale), capped by the
  skeleton's bone count (+0x170) and the update data's limit (+0x28).

So far NPCs already run their behavior graphs at 4-12 Hz and interpolate in between, but the **interpolation, generate and
pose write still run every update for every high-process actor**, and the distance is to the **live camera node**.

Settings (AE value addresses; `Setting {vtbl, value +8, name +0x10}`): `fAnimInterpNearDist` 0x1420224e8, `fAnimInterpFarDist`
0x142022500, `fAnimInterpMinTime` 0x1420224b8, `fAnimInterpMaxTime` 0x1420224d0, `fAnimInterpSlop` 0x142022518, `bFootIK`
0x142022530, `iMinBonesToGenerateWhileSitting` 0x142013848, `bUseSPUGenerate` 0x142013830,
`fMaxFrameCounterDifferenceToConsiderVisible` 0x142013818 [V].

### F5. How the serving lists run, and the stage events (AE) [V]

`FUN_1405fc5c0` (AE 0x1405fc5c0, called by `SetupJobLists` 0x1405faf00 once per serving list)
builds **one idParallelJobList per serving list** and `QueueJob`s every entry. The entries of a list therefore run **in
parallel on the JobThreads**, separated only by three marker "functions" (each is a `ret 0` stub; the builder compares pointers):

| Marker | AE | Meaning in the builder |
| --- | --- | --- |
| `*signal/sync` (most) | 0x1405fadb0 | `AddSyncPoint(list, 1)` then `(list, 2)`: signal, then wait for everything before it |
| `Player Anim signal` | 0x1405fad90 | signal only |
| `Player Anim sync` | 0x1405fada0 | sync only |

The `JobListEnd` entry is not queued: its function is stored at list +0x10 and run by the serving thread after the list's done
event. The serving thread then starts the next list. List names as built: "Main update cells", "Main update player", "Main prepare
render", "Main render scene", "Main render 1st person", "Main render end", "Main post render". The thread count for every serving
and dynamic list is `0x142011e40` (6) [V]. Dynamic lists made beside them: ActorCombat (0x80 jobs), DynamicPreRender (0x200),
DynamicActorUpdate, DynamicActorMovement, **DynamicActorAnim** (0x80 each), DynamicCellNode (0x400), PathRequests [V names;
which `GetJobListByIndex(n)` each is: I].

So in "Main prepare render": [Actor update end, Actor movement] -> sync -> [**Player animation**, then signal; Animation files,
Movement avoid box, Detection, Pick reference, Auto aim run beside it] -> sync on the player's signal -> [**Actor animation**] ->
sync -> [**Ragdoll animation**, VM update] -> sync -> [ClonePools, Combat and magic, Destructible] -> end. The player's animation
always finishes before any NPC's starts, and Ragdoll animation waits for every NPC's [V from the table and the builder].

**Stage events.** `SetJobTaskEvent(n)` (SE 68165 / AE 69514, 0x140cfd370) sets event `n` of **the calling thread's group**
(TLS +0x880 picks the group in `BSThreadStagesManager +8`); `WaitForJobTask(group, n)` (SE 68167 / AE 69516, 0x140cfd410) is a plain
`WaitForSingleObject(INFINITE)`. The main thread is group 1, the serving thread and JobThreads group 0 (from who sets and waits) [I
for the TLS assignment, V for every site below]. `SetupJobLists` makes 0x1A group-0 events and 10 group-1 events [V].

Group 0 (job-side) events and their setters: 1 list 1 end; 2 `Job_UI`; 3 `Job_Combat_manager`; 4 `Job_Actor_update`; **7
`Job_Actor_animation`**; **9 `Job_Ragdoll_animation`**; 0xA/0xB `Job_Combat_and_magic`; **0xD the Havok world step**
(`UpdateExteriorWorldJob` 0x1402b1d30, or `FUN_1402b3ae0` for an interior); **0xE `Job_Cell_animations`**; 0xF `Job_Ragdoll_post_physics`;
0x10 `Job_Garbage`; 0x13/0x17/0x14 `Job_Non_render_safe_AI`; 0x18 `Job_TES_animation` [V].

Group 1 (main-side) events: 1-4 Main::Update (AE 0x1406466cf..f9) after the TES grid update; 2 also by the camera helper
`FUN_140733d10` (from `PlayerCharacter::Update`); 5 `CalculateAndDrawShadowCasterLights` (AE 0x1414cbcd4, after the sun cull); 6/7
Main::Draw and Main::DrawFrame (6 after the world view, 7 after first person or at once without it); 8 after DrawInterface
(DrawFrame 0x1406441e4); 9 after Renderer::Unlock [V sites; meanings from render-side-effects.md S1].

**Who waits on what** (every `WaitForJobTask` caller, 14 sites) [V]:

| Waiter | Waits for | Meaning |
| --- | --- | --- |
| Main::Update 0x140646187 | (0, 0x18) | TES animation (cells' non-actor `UpdateAnimationJob`) done; main thread |
| Main::Update 0x140646753 | (0, 1) | list 1 "Main update cells" done; main thread |
| Main::DrawFrame 0x140643f43 | (0, 2) | `Job_UI` done (list 4): **after** the world draw, before the interface |
| `Job_Wait_Player_Update_1` | (0, 3), (1, 2) | list 2 waits for the player's update on the main thread |
| list 1 end `Job_JobListEnd` | (1, 1) | list 2 starts after main event 1 |
| list 2 end 0x1406d25e0 | (1, 3) | |
| list 3 end 0x1406d29b0 | (1, 4) | "prepare render" ends no earlier than main event 4 |
| `Wait For Shadow Culling` 0x1406d2800 | (1, 5) | **"render scene" (cell animations, the Havok step, ragdoll post physics) starts after the sun's shadow cull** |
| `Job_Ragdoll_post_physics` | (0, 0xD) | after the Havok step |
| list 4 end 0x1406d2e80 | (1, 6, or 8 in a pausing menu) | |
| list 5 end 0x1406d3640 | (1, 7) | |
| `FUN_1407394b0` (player 3D update, in Non render-safe AI) | (1, 7) | first-person update after the first-person draw |
| list 6 end 0x1406d3660 | (1, 8), (1, 9) | |
| `Job_Post_process` | (0, 0x14) | |
| `BSTaskPool_HandleTask` (0x140657afe) | (0, 0x17) | task pool waits for Non render-safe AI's actor pass |

And at the end of Main::Update, `JobListManager::WaitForFrameJobs` (SE 34554 / AE 35409, 0x1405fc210) waits for the serving
thread's whole cycle (its done event, `ServingThread +0x60`).

**Consequence:** the main thread **never waits for the actor animation lists by event**. It waits for them through ordering:
in d3d11/guest, Main::DrawFrame's (0, 2) wait sits in list 4, which starts only after list 3 (all animation) ended; and in every
mode, `WaitForFrameJobs` joins everything. In CS native (routed), Main::DrawFrame is not called, so the only joins are
`WaitForFrameJobs` and CS's own (the engine-read window close; F8).

### F6. Where the skeleton's world transforms and physics are written (AE) [V unless marked]

`FUN_140bc2fe0` (the generate's write) stores each bone's **local** transform: a quaternion turned into the 3x3 at `node +0x48`
and the translation at `node +0x6C` (NiAVObject local), or, for a `BSFlattenedBoneTree` bone without a node, its entry's local
(entries of 0x80 bytes at tree +0x130; entry +0x70 the node, entry +0x34 the entry's world) [V]. Nothing in the animation job
propagates world transforms [V: no `NiAVObject::Update` or `UpdateDownwardPass` call in `RunOneActorAnimationUpdateJob`'s tree,
only the biped items' own graphs through `FUN_140212310` -> `UpdateAnimationGraphManager` 0x14054ede0].

The world transforms come later, in "Main render scene":

- `Job_Cell_animations` (0x1406d29d0; sets its 3D-mask bit) -> `FUN_14019c0f0(TES, Main::QFrameAnimTime)` [V]:
  - `DAT_1420f6a40 += delta`: **the global animation clock** that every `NiUpdateData.time` of these passes uses (the player's
    3D update and `TES 0x14019c3e0` read it) [V].
  - Under the cell-animation spin lock `DAT_1420f7628` (recursive, owner thread id) [V].
  - Exterior: job list `TES_CellAnimations`: `UpdateExteriorWorldJob` (0x1402b1d30: **the Havok world step**, `bhkWorld` vfunc
    +400 with 0 [I: that +400 is the step], then `SetJobTaskEvent(0xD)`), sync, the sky cell's animated references
    (`FUN_1402b40f0`), sync, `Pre_UpdateManagedNodesJob`, the grid cells (`FUN_140221e60`), Begin, Finish. Interior:
    `FUN_1402b3ae0(cell, clock)` inline.
  - `FUN_1402b3ae0` (per cell; AE id 18889 per SWF's table): the Havok world step for an attached interior (`cell +0x44 == 7`),
    event 0xD, then **`cell3D->children[4]` (the Dynamic category node, where actors' 3D roots live) `UpdateSelectedDownwardPass`
    (vfunc +0x168)** with `{time, flags 2}`, then the task-queue follow-ups (`FUN_140654d00`, `FUN_140655060`) [V]. SWF calls this
    `SWF_MOVE_SELECTIVE_UPDATE` (`selectiveUpdateCalls` 18889 +0xF5 and 18894 +0x11A).
  - So **NPC bone world transforms are propagated here**, after main event 5, on JobThreads, while Main::Draw renders in vanilla
    [V for the call; I that the selective pass is what reaches the skeletons: the actors' 3D carry selective-update flags; not
    traced for the exterior grid-cell path through `FUN_140221e60`].
- `Job_Ragdoll_post_physics` (after 0xD): per high actor `UpdateRagdollPostPhysics`: ragdoll/keyframed bodies back into the bones.
- **The player** is different: its 3D is updated in `Job_Non_render_safe_AI` -> `FUN_1407394b0` (AE id 40522):
  third-person `NiAVObject::Update(root, {clock, 0x2001})`, `WaitForJobTask(1, 7)`, then the first-person root the same way,
  vfunc 0x2A8, `FUN_1406a2690` (movement type sync). A mounted player's mount goes first (`FUN_140771520(mount, 1)`) [V].
- Main::Update 0x14064679e: `FUN_14019c3e0` (AE 13292): `NiAVObject::Update(TES +0x98, {clock, 1})` on the main thread [V; which
  root +0x98 is: I].
- `ProcessActorAnimSG` (0x1407766c0, queued per high actor by `FUN_140771220` into Non render-safe AI's list 9) ->
  `FUN_140771520(handle, recursing)`: mount first; then `Actor::UpdateNonRenderSafe` (vfunc 0x588, 0x14066aa10:
  `AIProcess::Update3DModel_Impl` = **model swaps and attaches**, magic caster follow-up, the fade step `FUN_1406eb630`); when the
  3D is visible (not `kNotVisible`, or `Main::IsRoomVisible`), the light/stealth level (`FUN_140713710`); queued equips and
  unequips (`FUN_14070e250` -> `ActorEquipManager::EquipObject/UnequipObject`); a shader-state refresh for actors flagged at
  actor +0xE8 bit 20 [V]. The name "Anim SG" = the animation scene-graph pass: structural 3D edits, not transforms.

### F6b. Corrections from rw-b3 and rw-b4 (SE / AE) [V unless marked]

rw-b3.md and [rw-b4.md](../plans/rw-b4.md) measured and decompiled what F6 inferred:

- **NPC bone worlds are written in Non render-safe AI (list 6), not in Cell animations.** The per-actor world pass SE 36951 /
  AE 37976 runs the 3D root's `UpdateDownwardPass` (vfunc 0x160) with `{clock, 0x2001}` only while Non render-safe AI's counter
  (SE 517635 / AE 404167; raised by SE 40365 / AE 41379) is non-zero or a save loads (`BGSSaveLoadGame` +0x340 bit 1); otherwise
  it sets actor +0xE8 bit 0 (SE +0xE0). The animation job calls it from `Actor::UpdateTrackingAfterAnimation` (SE 36372 /
  AE 37363), which only flags; SE 36380 / AE 37371, called only by SE 40367 / AE 41381 (Actor anim SG, from `ProcessActorAnimSG`
  SE 40430 / AE 41446), runs it. Other callers: `Actor::ClearDeathState` (SE 36605 / AE 37613), `Actor::UpdateAnimation`
  (SE 36370 / AE 37361).
- **The pose write** is SE 62933 / AE 63856: per bone of the graph's array (+0x160, 16-byte `{object, index}` entries; count
  graph +0x240), 12 floats (a rotation from the normalised quaternion, then the translation) at the node's +0x48, or a flattened
  tree entry's node, or the entry itself. Never the scale. Callers: the generate SE 62644 / AE 63589 **only when the graph's
  ragdoll is not in a Havok world**; otherwise the step listener's post step SE 62622 / AE 63563 on the Havok step's thread
  (Cell animations); also SE 62625, 62631 / AE 63566, 63568, 63572.
- **Keyframed bodies are set at the world pass.** `NiAVObject::UpdateWorldData` (SE 69178 / AE 70539) hands a node with a
  `bhkBlendCollisionObject` (vtable SE 289685 / AE 239339) to its `UpdateWorldData` (SE 77037 / AE 78911): blend 1 runs body from
  node (SE 76350 / AE 78178) with the velocity keyframe (SE 76268 / AE 78100) under update flag 0x2000; blend 0 runs node from
  body (SE 76349 / AE 78177). Measured at the update's end (rw-b4 probe): bodies sit at this update's bone world (mean 0.01-0.07
  units) with the bone's motion as velocity.
- **Ragdoll post physics writes no bone**: SE 40362 / AE 41447 syncs the reference from the controller (SE 42527 / AE 43690),
  reads bone worlds for body-part angles (SE 36481 / AE 37480) and writes the 3D root's local (`UpdateActor3DPosition`,
  AE 37995).
- **Head tracking runs in the animation job and reads other actors' bones**: `Actor::ProcessTracking` (SE 36984 / AE 38009, vfunc
  0x910) calls `GetLookingAtLocation` (SE 36597 / AE 37605) on its target. Every such read measured read the target's last
  update's pose (rw-b4.md section 6).

### F7. FaceGen morphs (AE) [V unless marked]

- `BSFaceGenNiNode::UpdateDownwardPass` (0x140432230) calls `FUN_1404330c0(node, updateData)` (TLS memory context 0x54): unless the
  node is hidden (`+0xF4` bit 0) or has no animation data (`node +0x150`, a `BSFaceGenAnimationData`), it stores the update time
  (`+0x158`), steps the expression/phoneme keyframes (`FUN_14041d750(data, frameDelta, ...)`) and, when they changed, appends the
  node to the global morph queue (`0x14313fa18`, count `0x14313fa28`) [V for the calls and queue reads; the step's meaning I from
  the names `BSFaceGenKeyframeMultiple::TransitionUpdate`/`Interpolate`].
- So the facegen animation steps **inside the scene-graph world pass** (Cell animations' Dynamic-node pass for NPCs, the player's
  3D update in Non render-safe AI) [I: follows from F6].
- `Job_Face_morphing` (SE 38139 / AE 39096, "Main post render", the last list) -> `impl_Job_Face_morphing` 0x140432f90: one job
  per queued node, `FUN_1404334e0` -> `FUN_140432550(node, flag)`: the morph applied to the head's dynamic vertices
  (`BSDynamicTriShape`; I). The queue is cleared after queuing [V]. When paused, Main::Update calls `FUN_140432550` inline
  (0x140646a8a) [V call; I that it is the paused path].
- Rate coupling: morphs computed in update N's post render list are drawn by the renders of update N+1. In native, DCLF samples the
  dynamic vertices in the window (snap3-facegen.md, snap3-facenoise.md; not re-read here).

### F8. Render-side inputs the animation reads (render -> game feedback) [V]

`ModifyAnimationUpdateData` and the graph update read three values that the renderer produced:

| Input | Written by (vanilla) | In CS native | Effect on animation |
| --- | --- | --- | --- |
| 3D `kNotVisible` (flags bit 20) | `HighActorCuller::Operate` (AE 40335 / SE 39262) from Main::Draw's camera setup (`Main::SetupSunAndSky` AE 36561 / SE 35562) | `SideEffects::DecideActorPreCull` on the game thread at the capture (decision 12, render-side-effects.md S6) | update data +0x2C isVisible; invisible -> FLT_MAX distance -> 0.25 s graph interval |
| skin `BSShaderProperty::lastAccumulatedFrameCount` (+0x80) vs `gFrameCounter` (AE 411489 / SE 525008) | the accumulators' pass registration (0x1414b2a60 etc.) in the render | `ActorRate.cpp` stamps actors in last frame's shadow views at Main::Update; CS increments `gFrameCounter` once per update in `AfterRenderHalf` (decision 35) | a culled actor that casts a shadow counts as visible only with a stamp of **the same frame** (`fMaxFrameCounterDifferenceToConsiderVisible` 0.0667) |
| camera position | `Main::WorldRootCamera()` world translate (+0xA0), moved by `PlayerCamera::Update` on the main thread | the same live node, read by the animation jobs | anim-interp distance; bones LOD table |

If game updates and renders run at different rates, the stamp test is what couples: "this frame" means "this game update" only
because CS moved the counter to once per update (decision 35). Any scheme that runs animation at its own rate must keep the stamp
and the counter on the same clock.

### F9. CS native's position in this order [V from CS source; times measured, section 4]

- Routed update: Main::DrawFrame is not called. CS's thunk at Main::Update's DrawFrame call (`MainUpdate_DrawFrame`,
  `Snapshot/Publication.cpp`) captures, runs the game half (DCLF `GameFrameStart` opens the engine-read window and kicks the frame
  values sampling job `FrameValues::KickSample`, which samples placements and **skin palettes from bone world transforms**), closes
  the window (`EngineReadWindow::Close`, which since decision 292 first waits for that sampling job), then
  `SideEffects::AfterRenderHalf`: the S7 writes, the 3D mask clear (`setRenderUnsafe(false)` = AE 39034 / SE 38080), `gFrameCounter`
  +1, and **stage events 5 to 9 in order** (the `SetJobTaskEvent` detour drops the engine's own 5-9 inside the render half). Then the
  publish and `PaceGameUpdate`, then UpdateTimeManager and `WaitForFrameJobs`.
- So in native, "Main render scene" (Cell animations: the Havok step and the NPCs' world transforms; Ragdoll post physics),
  "render 1st person", "render end" (Non render-safe AI: model swaps, equips, the player's 3D update) and "post render" (face
  morphing) all start only when the game half is done. They run while the main thread sits in the update-cap wait (capped) or
  straight into `WaitForFrameJobs` (uncapped).
- `WindowWriters` (DCLF) makes Cell animations (SE 38111 / AE 39067) and Animated cell object update (SE 38143 / AE 39100) wait for
  the sampling job and suspend the window while they write.
- In guest and d3d11 the engine's own order holds: Main::Draw sets 5 after the sun cull, so Cell animations' world pass runs beside
  the main view's culls and draw (F6), and DCLF samples at the game half's start, before it.

## Appendix B. Raw notes

### B.1 Addresses (AE 1.6.1170 unless marked; ids from the address library)

| What | AE address | AE id | SE id / address |
| --- | --- | --- | --- |
| Serving job table | 0x142011920 | | 0x141dee210 |
| `SetupJobLists` | 0x1405faf00 (inside 35402) | | |
| Serving list builder | 0x1405fc5c0 | 35419 | |
| signal/sync, signal, sync markers | 0x1405fadb0 / 0x1405fad90 / 0x1405fada0 | | 34545 (0x140575190) / 0x140575170 / 0x140575180 |
| `SetJobTaskEvent` / `WaitForJobTask` | 0x140cfd370 / 0x140cfd410 | 69514 / 69516 | 68165 / 68167 |
| `WaitForFrameJobs` / `StartFrameJobs` | 0x1405fc210 / 0x1405fc180 | 35409 / 35408 | 34554 / 34555 |
| Job_Actor_update | 0x1406d2540 | 39050 | 38094 (0x14063fe70) |
| Job_Actor_movement | 0x1406d2600 | 39053 | 38097 (0x14063ff30) |
| Job_Actor_animation | 0x1406d2670 | 39054 | 38098 (0x14063ffa0) |
| Job_Player_animation | 0x1406d2780 | 39055 | 38099 (0x1406400b0) |
| Job_Ragdoll_animation | 0x1406d28f0 | 39064 | 38108 (0x140640220) |
| Job_Cell_animations | 0x1406d29d0 | 39067 | 38111 (0x140640300) |
| Job_Ragdoll_post_physics | 0x1406d2aa0 | 39068 | 38112 (0x1406403d0) |
| Job_Non_render_safe_AI | 0x1406d3210 | 39089 | 38133 (0x140640b20) |
| Job_Face_morphing | 0x1406d36b0 | 39096 | 38139 (0x140640f00) |
| Job_Animated_cell_object_update | 0x1406d3770 | 39100 | 38143 (0x140640fc0) |
| 3D-work mask / its helper | 0x14319aec0 / 0x1406d1f90 | 404075 / 39034 | 38080 (0x14063f8d0) |
| `ShouldUseTaskQueue` | 0x1406d1f00 (Ghidra; id 39033 +0x20 in this database) | | 38079 (0x14063f810) |
| Queue actor anim jobs / ragdoll loop / ragdoll post queue | 0x1407709c0 / 0x140770dc0 / 0x140770f40 | 41370 / 41373 / | |
| `RunOneActorAnimationUpdateJob` | 0x140776a90 | 41453 | |
| TESObjectREFR anim update (UpdateAnimation body) | 0x1402f78b0 | 20123 | |
| `PlayerCharacter::UpdateAnimation` | 0x1407393a0 | 40521 | |
| `Actor::ModifyAnimationUpdateData` | 0x1406a3750 | 38054 | |
| `IAnimationGraphManagerHolder::UpdateAnimationGraphManager` | 0x14054c1f0 | 32899 | 0x1404f1140 |
| `BSAnimationGraphManager` update | 0x140ba3c50 | 63358 | |
| `BShkbAnimationGraph` update / generate+write | 0x140bb2370 / 0x140bb2a40 | 63587 / 63589 | |
| interpolate / bone LOD / pose write | 0x140bafda0 / 0x140baf880 / 0x140bc2fe0 | 63581 / 63575 / 63856 | |
| Graph world-from-root placement | 0x14066afa0 | 37364 | |
| `Actor::UpdateNonRenderSafe` | 0x14066aa10 | 37360 | 36642 (0x1405f4150) |
| Actor anim SG (per actor, Non render-safe AI) | 0x140771520 (from `ProcessActorAnimSG` 0x1407766c0) | 41381 | 40367 (render-side-effects.md) |
| Queue anim SG jobs | 0x140771220 | 41380 | |
| Player 3D update | 0x1407394b0 | 40522 | |
| TES cell animations driver | 0x14019c0f0 | 13291 | |
| Per-cell Havok step + Dynamic-node pass | 0x1402b3ae0 | 18889 | |
| `UpdateExteriorWorldJob` | 0x1402b1d30 | 18870 | |
| TES late node update | 0x14019c3e0 | 13292 | |
| `BSFaceGenNiNode::UpdateDownwardPass` / morph enqueue / morph apply | 0x140432230 / 0x1404330c0 / 0x140432550 | 26985 / / | |
| Global animation clock `NiUpdateData.time` | 0x1420f6a40 | | |
| Cell-animation spin lock | 0x1420f7628 | | |
| `DeferredUpdate` object / its init | 0x1431be0d0 / 0x140ba4f20 | | |
| Settings (value addresses) | `fAnimInterpNearDist` 0x1420224e8, `fAnimInterpFarDist` 0x142022500, `fAnimInterpMinTime` 0x1420224b8, `fAnimInterpMaxTime` 0x1420224d0, `fAnimInterpSlop` 0x142022518, `bFootIK` 0x142022530, `fBoneLODDistanceScale` 0x1420224a0, `iMinBonesToGenerateWhileSitting` 0x142013848, `bUseSPUGenerate` 0x142013830, `fMaxFrameCounterDifferenceToConsiderVisible` 0x142013818, serving thread count 0x142011e40 | | |

Note (memory, earlier sessions): this Ghidra AE program's bytes differ from the running 1.6.1170 at some addresses; trust the
address-library ids above, and verify bytes live before patching.

### B.2 Method

- Ghidra MCP `http://127.0.0.1:8089`: `decompile_function`, `disassemble_function`, `get_xrefs_to`, `read_memory`,
  `search_functions_by_name?name_pattern=`, `list_strings?filter=`; always `&program=/skyrim/ae/SkyrimSE.exe.unpacked.exe` (or
  `/skyrim/se/...`). Read-only, nothing renamed.
- The job table dump and setting names: small scripts reading `read_memory` (16-byte `{fn, name}` pairs; `Setting {vtbl, value +8,
  name +0x10}`). Every `WaitForJobTask`/`SetJobTaskEvent` call site with its arguments: xrefs plus the three instructions before
  each call.

### B.3 Runs

- `1129-141223-map-animation-native-vulkan-crowd-anim-map-animation-crowd-nv` (passed) and
  `1129-141417-map-animation-d3d11-crowd-anim-map-animation-crowd-d3d11` (passed), stage `map-animation` = the main checkout's
  Dev-Fast build at d1c48b7c6 (DLL 2026-11-29T13:39:17, sha256 7c1f3e08a624), `CS_TEST_BACKGROUND=1`.
- Baseline reference (quiet scene, 4 CPUs uncapped): `1129-133259-rel-playeranim-native-vulkan-sched-census-sched-invariant-rpa-fix-u4c`:
  update 5.3 ms, `WaitForFrameJobs` 2.3 ms mean, Wait For Shadow Culling 1.4 ms, Cell animations 1.0 ms.
- Config `crowd-anim.toml` (in this session's scratchpad; not committed): `extends = ["base"]`, `run.exclusive`, `cs.stall_probe`,
  `game.uncapped`, `saved_settings.Advanced."Update Rate Cap" = 0`; steps `tgm`, `tcai`, timescale 0, 13:00, SkyrimClear, tutorial
  hidden; 20 s, mark `n0`; 12 s, `player.placeatme 1bcd8 40`; 6 s, mark `n40`; 12 s, `player.placeatme 1bcd8 40`; 6 s, mark
  `n80`; 12 s, exit. Analysed by splitting `stall-updates.csv` at the marks, dropping 30 updates at each end.
