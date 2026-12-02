# snapsim: writer-published simulation snapshots (phase 3 design)

Lead `snapsim`, branch `fix/snapsim-design` (org_integration 5118031e6), worktree `org-port-worktrees/snapsim`. Design only;
one baseline measurement. Spec: [continuation-2026-12-01.md](continuation-2026-12-01.md) phase 3. Ids are Address Library ids,
SE / AE. Marks: **[V]** verified (code, a run or a cited note), **[I]** inferred.

Inputs: [rw-b3.md](rw-b3.md) (WriterPublish), [rw-b4.md](rw-b4.md) (back copies), [rw-b5c.md](rw-b5c.md) section 6 (where
the lanes still meet), [read-window-elimination.md](read-window-elimination.md), [render-thread-snapshots.md](render-thread-snapshots.md),
[snap0-contract.md](snap0-contract.md), [cpu-scheduling.md](cpu-scheduling.md), [cpu-perf.md](cpu-perf.md), [rc.md](rc.md),
[render-thread-decisions.md](render-thread-decisions.md), and the engine RE maps in `D:\Dev\engine-re\docs\development\engine\re\`
(cited by file and section; their marks are G, G-AE, D, I).

## Summary

- **The goal.** CS never reads live engine state and holds no engine writer. Today four locks remain (section 0): the copy
  group's stage hold (L1), the overlapped lane's read window (L2), the update-end join (L3) and guest's stage-5 hold (L4).
- **The design.** Each engine writer family publishes what CS draws into a CS-owned **simulation publication** at a point
  that its own lane orders after the writes. A publication is versioned by lane step and sealed whole; readers take the
  newest sealed one, latest wins, as the frame snapshot does. Writers never wait for readers, and readers never read a buffer a
  writer is filling. Main-thread writers (the player, projectiles, temp effects, the join's jobs) publish on the main thread,
  where the capture already runs. Nothing else reads engine memory.
- **Where the publish points are.** Mostly at the end of job functions CS already detours: the per-actor world pass job
  (SE 40430 / AE 41446), Particles (SE 38132 / AE 39088) and Animated cell object update (SE 38143 / AE 39100) are wrapped
  by the lane today ([V] `Lane.cpp` `ActorJob`, `WriterJob`). New choke points: the end of Cell animations' passes, Player3D's
  end, the join, and the engine's light queue. rw-b3's per-node detours are not used: they cost 11-14% of the crowd's rate.
- **Palettes are CS's own computation** from the published bone worlds (rw-b3 section 6). CS stops calling the engine's
  palette update on its workers, which is an engine write.
- **The switch.** `CS_SIM_SNAPSHOT` = `off` (today) | `observe` | `read` | `free`. `read` moves every reader but keeps the
  locks; `free` drops them.
- **Three leads by writer family:** actors (A), world objects, materials and particles (B), scene structure, lights and
  visibility (C). Then the locks are removed in the order of section 7.
- **User calls (marked U1-U3):** the physics plugins' bone writes once the window is gone (U1), the engine's own main-thread
  code that the window protects today (U2), and the memory budget if it exceeds the estimate (U3).

## 0. The locks today

| Lock | What waits | When | Code | Measured cost |
|---|---|---|---|---|
| **L1** the copy group's stage hold | the engine's list 4 from Cell animations, then lists 5-7. Native: stages 5-9 are set at the group's end (`SideEffects::AfterGroup`). In a lane pass this is the lane's list-4 wait; in lockstep it is `WaitForFrameJobs` | every update with frame jobs, from the render-safe barrier to the group's end | `Snapshot/CopyGroup.cpp` `ReleaseEngine`, `Complete` | the group: 0.54 / 0.70 / 0.94 ms at 0 / 40 / 80 NPCs, 16 CPUs (rw-b3 section 5) |
| **L2** the read window | the overlapped tail's writers (per-actor world pass jobs, Particles, Animated cell object update). The main thread waits at the window's open for writers in flight | main-only passes beside an outstanding tail: from Main::Update's entry (to the stage reset), then from the housekeeping round robin (AE +0x7F6) or the temp effects call (AE +0x8E6) to the copy group's end | `Simulation/Lane.cpp` `WriterScope`, `OpenWindow`, `CloseWindow`; `Publication.cpp` `Build` | crowd-anim: 55,331 writer waits, **38.8 s** of host time; the main thread waits in 90% of its windows, 0.145 ms each; 3% of the uncapped game thread (cpu-perf section 2) |
| **L3** the update-end join | the main thread, at the frame-job wait's first callback, before Player3D writes the player's 3D | main-only passes whose group still runs | `CopyGroup::JoinAtUpdateEnd`, `MainTick::AddFront` (decision 306) | 4% of the uncapped game thread in crowd-anim (cpu-perf section 2) |
| **L4** guest's stage-5 hold | the engine's own stage 5 in guest, so Cell animations onwards | every guest update | `CopyGroup.cpp` `GuestStageEvent` | about 0.6 ms of main thread a lane pass (coldstart, decision 323) |

This tree's baseline (`ss-base`, section 5.1): 34.3 s of writer waits, 89% of windows waited, update-end joins waited in 30-59% of passes.

## 1. The live reads under the copy group or a read window

Found in code: every copy group member (`CopyGroup::Join`, `Submit`, `MemberScope`), every `CopyGroup::Touch` site, and every
main-thread reader between a window's open and the group's end. The rw-b5c ids M1-M7 are kept. "Lane-written" means a writer
on another lane can write it while the reader runs once the locks are gone.

### 1.1 Main thread, inside the window (main-only passes) and before the barrier (lane passes)

| # | Reader | Code | Reads | Lane-written by |
|---|---|---|---|---|
| M1 | The engine's world cull, with CS's portal walk in it | Main::Update AE +0x951..+0x9BF | world bounds of every object, fade and LOD state | the actor world pass (NPC bounds), Animated cell object update, Particles. **Engine code, not CS's read** (U2) |
| M1b | The housekeeping round robin's FaceGen manager step | Main::Update AE +0x7F6 (SE 35568 / AE 36567) | FaceGen state | Face morphing runs at the join today (rw-b5c), so only the tail's world pass (`BSFaceGenNiNode` update, SE 26417 / AE 26998) races it. **Engine code** (U2) |
| M2a | Light Limit Fix's point lights | `LightLimitFix::CaptureLights` (`LightLimitFix.cpp:793`), from `RenderScene.cpp:279` | `ShadowSceneNode` active and shadow light lists; each light's world and fade | lights attached to actors (world pass), flicker (Cell animations, SE 17211 / AE 17613), torches (`UpdateRefLight` SE 19251 / AE 19677); list edits are queued and applied at `ProcessAllQueuedLights` (lights.md) |
| M2b | The native shadow light selection | `NativeCasters::CaptureSet` (`NativeCasters.cpp:215`) | `shadowLightsAccum`, each light's camera and world | as M2a |
| M2c | Grass Collision's NPC bodies | `GrassCollision::Capture` (`GrassCollision.cpp:280`): read once a lane step (`NpcGeneration`) | keyframed collision bodies' transforms | the world pass (keyframed bodies are set there, rw-b4 section 4) |
| M2d | Advanced Skin's wetness and DCLF's skin material slots | `Skin/Runtime/Wetness.cpp:76`, `SkinMaterials.cpp:403`, once a lane step | actor skin properties | the world pass (shader-state refresh, rw-b4 2.5), equips |
| M2e | Face tint | `Snapshot/FaceTint.cpp` capture | queued tint jobs | head builds (SE 24227 / AE 24731) on the caller's thread; already a game half and a render half (decision 8) |
| M3 | DCLF's game half: frame requests, primary cull plans, coordinator walks | `FrameRequests.cpp`, `PrimaryCull.cpp`, `Classification.cpp:72` (`FindCategoryNodeLive`), `LodSegments.h:48` | scene structure (children, properties, fade nodes), world bounds, LOD segments | structural edits are queued to the join (task pool, PostAIJobUpdate) except list 4's IO job attaches and the direct ones of rw-b4 2.5 |
| M5 | CBPC's bone writes at Main::Update's entry | plugin | NPC bones | the world pass. **Plugin writes, not CS's read** (U1) |
| M6 | HDT-SMP at Main::Update AE +0x9DC / SE +0x56D | plugin | NPC bones | the world pass. **Plugin writes** (U1) |

The other 20 snapshot captures (`RegisterCapture`: sky, weather, water, camera, clouds, post, settings and so on) read
main-thread-owned state on the main thread. They are captures under the contract, not lane races, and stay.

### 1.2 Copy group members (worker threads, from the render-safe barrier to the group's end)

| # | Member | Code | Reads | Lane-written by |
|---|---|---|---|---|
| M4a | The frame values' sampling: placement items | `FrameValues.cpp` `RunSample` -> `Sample` -> `SampleItems` (`MemberScope` at 953, joined at 3034) | due movers' world, previous world and bound; the row's other half (sun entry, fade node, forward sort, layer fade node) | actors (world pass, Player3D), graph animation (SE 19726 / AE 20120), the cells' world pass (SE 18458 / AE 18889 +0xF5, SE 18463 / AE 18894 +0x11A), Havok-driven nodes and their children (Animated cell object update), projectiles (main), reference moves (SE 19115 / AE 19517) |
| M4b | Palettes | `SampleItems` through `SkinPalettes::Update` (the engine's `kUpdateSkinInstance`, AE 0x140e4ff90) | bone world transforms; **writes** the skin instance's palette | the world pass; CBPC and HDT-SMP bones (main thread) |
| M4c | Roots | `SampleRoots` | dependents' sun entries and fade nodes, fade root bounds | fade and LOD writers (the engine cull's `BSFadeNode::OnVisible` SE 98848 / AE 105485; `EnableImpl`/`DisableImpl` on tasklet threads; `Actor::SetAlpha` SE 37777 / AE 38722 from the VM thread) |
| M4d | Shading rows | `SampleShadingRows` (`FrameValues.cpp:2202`) | lighting and effect shader properties and materials | controllers in Cell animations (`BSLightingShaderPropertyFloatController` SE 101371 / AE 108364 and the colour, effect and alpha-test controllers), `SetMaterialAlpha` writers, the task pool's texture swap (task 0x61) |
| M4e | Game-side frame value pools | `ForEachRegistered(Pools::GameSide)`: fade-root-bounds, fade-seeds, tree-seeds, landscape-seams, water rows, skin materials | fade nodes, tree and land data, water shapes, skin properties | mostly static data written at attach; fades as M4c |
| M4f | Texture transforms (per-render pool's frame start, the game half) | `TextureTransformsPool.cpp:100` | the engine's TexcoordOffset buffer | the controllers (Cell animations) write the other buffer; the main thread flips it once a lane step (rw-b5c section 3) |
| M4g | First-person root views | `ApplyRootViewSamples` (rows taken on the main thread by `TakeRootViews`) | first-person rows | the main thread's first-person update. Game-thread state (decision 315): not a lane race |
| M4h | Frame-start captures | `FrameRequests.cpp:227` (`Submit("frame-start captures")`) | structure and bounds of requested roots | as M3 |
| M4i | Cut plans | `PrimaryCull.cpp:635` (`Submit("CS.DCLF.CutPlans")`) | world bounds and structure under cut points | as M3 and M4a |
| M4j | Light cull filter | `LocalLightCull.cpp:421` | light worlds and radii, light lists | as M2a |
| M4k | Cull counters (diagnostic) | `CullCounters.cpp:263` | bounds and flags | as M4a |
| M4l | Scene captures on DCLF's scene lane | `SceneCapture.cpp` Touch sites (367-780), `ScenePump.cpp:167`; `MaterialPort.cpp:22`, `GeometryPort.cpp:148`, `MaterialPortVanilla.cpp:481` | node, geometry, property and alpha fields of new or changed objects | structural writers (as M3) and material writers (as M4d) |

Two live reads sit outside both locks and move with the families: ShadowBuild's UV-scroll index (`ShadowBuild.cpp:62`, on the
scene pass, rc section 1) and the loading-screen model's samples (decision 147: they stay).

### 1.3 Who waits for whom, by mode

| Mode | L1 | L2 | L3 | L4 |
|---|---|---|---|---|
| Native, decoupled, 8+ CPUs (overlapped tail) | lane passes | main-only passes | main-only passes | - |
| Native, decoupled, under 8 CPUs, or lockstep | every pass with frame jobs | - (no tail) | main-only passes | - |
| Guest | - | - | main-only passes | every update |
| D3D11 | DCLF and the copy group do not run | | | |

## 2. The writers: what each publishes, when, and through which choke point

### 2.1 The publication

`Simulation::Publication` (new, `src/Simulation/Publication.{h,cpp}`).

- **A step's publication** holds one table per family. Records are values with CS keys (FrameValues' move keys, actor
  form ids, light keys), never engine pointers a reader would follow. Engine references that a record keeps alive go through
  `Snapshot::Retire`'s engine lane, as today.
- **Building.** The lane step's writers fill step N's tables while readers read step N-1's. Each family's last publish point
  marks its table done. The step is sealed when every family is done. In lockstep the step is the update.
- **Sealed steps** go into a latest-wins slot (OMS `LatestSlot`, as `Snapshot::Publish`). A reader holds a `shared_ptr` to the
  sealed step it took. Three steps are alive at most: building, newest sealed, and the one a slow reader still holds.
- **Main-thread values** go into the same step's tables at their writers' ends on the main thread (the player at Player3D,
  projectiles, temp effects, the join). The main thread reads the main-thread tables of the current pass and the lane tables of
  the newest sealed step.
- **The frame snapshot carries it.** `Snapshot::Build` takes the newest sealed step and stores it in `FrameSnapshot::sim`. DCLF's
  game half, the copy group's members and the render side read only that pointer. `NpcGeneration` becomes the step's id.

Pairing does not change. Today the copy group of update P reads NPC worlds that list 6 of the previous step wrote; the
publication of that step is what update P reads [V, rw-b3 section 2: "the group reads the previous update's poses"].
One visible difference: today the window's gate lets a capture beside the tail see some actors at step N and others at
step N-1. A sealed step has all actors at one step. At a 60 Hz lane this is at most one tail (3-3.5 ms at 80 NPCs, rw-b5c
section 4) later for some actors. Main's call; I expect no visible change.

### 2.2 Family A: actors

| Writer | What it writes | Thread, list | SE / AE | Publishes | Choke point |
|---|---|---|---|---|---|
| Per-actor world pass job | NPC bone worlds, geometry worlds and bounds, keyframed bodies, face animation, attached lights' worlds, the skin's shader state | job thread, Non render-safe AI (list 6; the overlapped tail) | 40430 / 41446 (body 40367 / 41381; the pass 36951 / 37976 +0x66, rw-b3 section 2) | per actor: the transform half of its movers' rows; its skins' bone worlds and the palettes CS computes from them (current and previous); attached lights (world, radius, colour, fade); keyframed body transforms for Grass Collision; the 3D root's world and bound | **exists**: `Lane.cpp` `ActorJob` (installed only with the overlap today; install it under the switch in every mode) |
| Player's third-person 3D update | the player's bone worlds, rows, lights | main (decoupled, `Player3D` at the main tick) or list 6 (lockstep) | 39446 +0x94 / 40522 +0x94 | as above, for the player, into the main-thread table | **exists**: CS's call hook (rw-b3, `PlayerThird`) |
| Rare NPC root updates (loads, equips, resurrections) | NPC worlds outside list 6 | callers' threads | AE 24740 +0x5A3, 19742 +0x1D3, 37652 +0x49E, 24732 +0x152, 19535 +0x34D, 36991 +0x25D (rw-b3 section 2) | the actor is marked dirty and republished at the join | **new**: a dirty set filled by `Update3DModel_Impl` (SE 38404 / AE 39395; actor-appearance "CS today and opportunities") and SKSE `NiNodeUpdateEvent`; the join republishes |
| Face morphing | face morph vertices | main thread at the join (rw-b5c) | 38139 / 39096 | per actor's face geometry: the morphed rows CS draws | **new**: after the job at the join (main thread) |
| Head build and tint | FaceGen head, tint job queue | caller | 24227 / 24731, `QueueTintJob` 26454 / 27040 | unchanged: FaceTint's game half takes the queue (decision 8) | exists |
| Pose write | bone locals | list 3 and list 4 | 62933 / 63856 | nothing: CS draws no locals (rw-b4 section 2) | - |
| CBPC, HDT-SMP | NPC physics bones | main thread (entry, AE +0x9DC) | plugins | the bones they own, re-read on the main thread at the capture and patched into the actor's palette input (rw-b4 2.3: bones the graph does not map are front-owned) | **new**: a per-actor list of front-owned bones (from PoseBack's mapping), read at the capture. See U1 |

**Palettes.** CS computes them at the actor's publish: bone world times the skin data's skin-to-bone, as `kUpdateSkinInstance`
(AE 0x140e4ff90) does, with CS's own previous palette (rw-b3 section 6). The bone worlds are proven in observe mode: 0 bone
mismatches over 11.3M actor-update checks in crowd-anim (rw-b3 section 3). CS no longer calls the engine's palette update on its
workers, so the frame-counter idempotence trap of rw-b3 section 6 is gone too.

**Cost.** rw-b3 measured a full `SampleRow` per mover at every node pass costing 11-14% of the crowd's rate in lockstep. This
design differs in three ways: it publishes once per actor at the job's end (no per-node detours), only the transform half, and
the copy group no longer samples those movers or their palettes (palettes were a quarter of the sampling's item work, rw-a5).
In the overlapped tail the cost moves off the main thread entirely (the tail ran 3.2-3.5 ms of a 16.7 ms lane period at 80
NPCs, rw-b5c section 4).
Lockstep and under 8 CPUs it is on `WaitForFrameJobs`' path: lead A measures it against the group's saving (section 5).

### 2.3 Family B: world objects, materials and particles

| Writer | What it writes | Thread, list | SE / AE | Publishes | Choke point |
|---|---|---|---|---|---|
| Graph animation | non-actor references' world transforms (banners, mill fans, wisps) | job threads, Cell animations (list 4) | 19726 / 20120 | movers' transform half | **exists**: SWF `SWF_MOVE_GRAPH_ANIMATION` (rw-b3: 0 mismatches, near free) |
| The cells' world pass | the Dynamic node pass and animated references; controllers run inside | job threads, Cell animations | 18458 / 18889 +0xF5, 18463 / 18894 +0x11A | movers' transform half; for each controlled property, its shading row fields (emissive, alpha, colours) | **exists** for movers (SWF `SWF_MOVE_SELECTIVE_UPDATE`); **new** for properties: a list of controlled properties per pass, published at the pass's end |
| Material controllers | `BSLightingShaderPropertyFloatController` (emissive `+0xF8`, alpha at `mat+0x80`, UV into the next TexcoordOffset buffer), colour, effect float and colour, alpha-test controllers | inside the passes above | 101371 / 108364, 101405 / 108398, 101422 / 108415, 101439 / 108432, 101454 / 108448 | through the property list above; the texture transforms' values of the buffer the step wrote, and ShadowBuild's UV-scroll index **with** the shadow materials' texcoords (rc section 1) | **new**: Cell animations' end (the job's last worker; `EngineJobs` knows the job) |
| Light flicker | light fade and translation | Cell animations workers | 17211 / 17613, 17212 / 17614 | light records | Cell animations' end |
| Animated cell object update | Havok-driven nodes and their children (lanterns, clutter) | job thread, list 6 (tail) | 38143 / 39100 (the node write `FUN_140ea55a0`, 76538 / 78382) | the transform half of the movers keyed by the job's objects, after the job, so the children's propagation is included | **exists**: `Lane.cpp` `WriterJob` (rw-b3's node-write hook missed the children: 40k-185k mismatches a run) |
| Particles | particle arrays | job thread, list 5 (tail) | 38132 / 39088 (body 18975 / 19387) | per system: positions, sizes, colours, bound | **exists**: `WriterJob` |
| Shared particles, Post reset | master particle systems | main thread at the join | 18716 / 19206; 18717 / 19208 | as Particles, into the main-thread table | **new**: after each at the join |
| Projectiles | projectile 3D | main thread (Main::Update; `FinishPending` after the temp effects) | 42946 / 44126 (`Manager::Update` 42913 / 44093) | movers' transform half into the main-thread table | **exists**: SWF (rw-b3 `Projectile`) |
| Temp effects | `ShaderReferenceEffect` data, rewritten in place | main thread, TryLock | 40376 / 41390 | each live effect's 0x88-byte data (effects-controllers "Shader reference effects") | **new**: after 41390 |
| Reference moves | `Update3DPosition` | caller | 19115 / 19517 | movers' transform half | **exists**: SWF (rw-b3: 0 mismatches) |
| TexcoordOffset flip | the index of the buffer to read | main, Main::Update AE +0x227 | - | the index with the step (rw-b5c already flips once a step) | exists (`Lane::TextureStep`) |

### 2.4 Family C: scene structure, lights, visibility and lifetimes

| Writer | What it writes | Thread | SE / AE | Publishes | Choke point |
|---|---|---|---|---|---|
| Task pool drain, PostAIJobUpdate, Papyrus post-render calls | attaches, detaches, model swaps, enables, texture swaps, script moves | main thread at the join (rw-b5c) | `Main_DrainTaskPool` AE 36588; 53118 / 53929 | a **structure delta**: each changed root and its subtree as DCLF's `SceneCapture` records it, captured on the main thread after the edit | **new**: the join's end (one point for the step's queued edits) |
| IO job attaches | attached 3D of finished loads | Job_IO, list 4 after stage 5 | (cell-lifecycle "Threads") | the same delta | **new**: decoupled, run IO completions at the join (as rw-b5c did for Post process); lockstep, publish at the IO job's end |
| Cell attach and detach, grid shifts, queued moves | cells' 3D, references | main thread | 18518 / 18976, 18594 / 19063, 18655 / 19130; `UpdateGridCells` 13148 / 13288 (+0x825), `ProcessQueuedMove` 39366 / 40438 (+0x6E) | the same delta | **new**: `CellAttachDetachEvent` (queue only: its sinks run inline) and after +0x825 / +0x6E |
| Direct structural edits (rw-b4 2.5): equipment from Actor anim SG, projectile finalize attach | biped parts, arrows | job threads; main | AE 15678; AE 44222 | the same delta, via the dirty set (family A) and the projectile's hook | new |
| Shadow scene lights | active and shadow light lists | queued from any thread; applied on main | `ProcessAllQueuedLights` 99703 / 106337 | the light list (keys); each light's values come from A and B | **exists as one point** (lights.md); in native CS's side effects run it |
| Fades and LOD | fade amount, LOD level, `kAccumulated` | the engine cull (main), S7 / S8 (CS, at the group's end), `EnableImpl` / `DisableImpl` (tasklets), `Actor::SetAlpha` (VM thread) | 98848 / 105485; 56038 / 56492, 56037 / 56491; 37777 / 38722 | fade records per root (amount, plan, LOD), and the row's other half | **new**: S7 / S8 move to the capture's end (CS's own writes, main thread); script fade writers through their functions' ends or a dirty scan at the join |
| The engine cull | visibility verdicts | main | Main::Update AE +0x951..+0x9BF | nothing: native skips it once CS's visibility covers its outputs (S6/S7 already replace them, rw-b5c M1) | U2 |
| Lifetimes | frees | `Job_Garbage` 38121 / 39077 (main, rw-b5c), last `DecRef` inline | | records hold keys, not pointers; references kept for draws retire through `Retire`'s engine lane | exists |

## 3. How the reads move

| Reader | Today | Under `read` and `free` | Family |
|---|---|---|---|
| Sampling: placement items (M4a) | live rows of due movers | actor, object and projectile records of the newest sealed step, plus main-thread records of this pass (player, projectiles); static movers from the structure delta | A, B, C |
| Sampling: palettes (M4b) | the engine's palette update on a worker, then a copy | the published palettes (current, previous) | A |
| Sampling: roots, other half (M4c) | live fade nodes, sun entries | fade records; sun entries from the structure delta | C |
| Shading rows (M4d) | live properties | static fields from the structure delta, controlled fields from B's property records | B, C |
| Game-side pools (M4e, M4f) | live | fade pools from C; tree seeds, landscape seams and water shapes from the delta (captured at attach); texture transforms and animated material rows from B | B, C |
| First-person rows (M4g) | main thread | unchanged | - |
| Frame-start captures, cut plans, cull counters (M4h, M4i, M4k) | live structure and bounds | the delta and the records' bounds | C (A, B for bounds) |
| Light cull filter (M4j), LLF (M2a), shadow selection (M2b) | live light lists and worlds | C's light list and A's and B's light records | A, B, C |
| Scene captures on the scene lane (M4l) | live, inside members | the delta: the capture is taken on the editing thread after the edit | C |
| Grass Collision NPC bodies (M2c) | once a step, live | A's body records | A |
| Skin wetness and material slots (M2d) | once a step, live | A's records | A |
| Coordinator, LOD segments (M3) | live walks | the delta; LOD segment state with the fade records | C |
| ShadowBuild's UV index | live on the scene pass | B's texture step, with the shadow texcoords | B |
| The 20 main-thread snapshot captures | main-thread state on the main thread | unchanged | - |

**The copy group after the move.** Its members read only the publication and CS's mirrors. They still run as jobs from the
game half, but nothing gates the engine on them: no barrier start, no stage release, no update-end join.

## 4. The switch

**Now (2026-12-02, [lockremove.md](lockremove.md)):** `CS_SIM_SNAPSHOT` takes `free` (the default) or `observe` (the live reads and
compares, which now race the lane's writers); `off` and `read` are fatal, and `CS_SIM_SNAPSHOT_FAMILIES` is gone. Where the lane is not
installed (AE 1.7.104, or Main::Update's sites patched by another plugin) no step is sealed: that is not a mode but the lane-less
fallback, where readers read the engine under the copy group's gate (L1, L3, L4; no tail, so no L2), logged once at install. The
table below is the design as written.

`CS_SIM_SNAPSHOT` (`cs.sim_snapshot`, kind Test while the leads work, then a behaviour switch with `free` as its default):

| Value | Writers | Readers | Locks |
|---|---|---|---|
| `off` (default until section 5's gate passes) | nothing installed | live, as today | L1-L4 |
| `observe` | publish | live, as today, and compare each read with the published copy: mismatches per family and writer, named (rw-b3's method) | L1-L4 |
| `read` | publish | the publication | L1-L4 kept: proves the images and the cost before any lock goes |
| `free` | publish | the publication | none: no read window, stages 5-9 set at the capture's end (native), guest's stage 5 not held, no update-end join |

`CS_SIM_SNAPSHOT_FAMILIES=actors,objects,scene` (default all) limits `observe` and `read` to some families while the leads
work. `free` requires all three; it is fatal otherwise, because a family on the old path would read without a lock.

`CS_WRITER_OBSERVE` folds into `observe` once lead B has moved its writers.

## 5. The measure

**Counters** (each run logs them):
- L2: the `[Lane] tail` line's windows, window waits and wait ms, writer waits and wait seconds, breaches.
- L3: the `[Snapshot] copy group` line's update-end joins waited and their mean wait.
- L4: the same line's "guest's stage 5 held".
- L1: the stall probe's barrier-to-group-end (`stall-group.csv`) and the lane's list-4 wait.
- New `[SimPub]` line: steps sealed, records per family, publish microseconds per family on the writers' threads, seal-to-capture
  latency, `observe` mismatches per writer, and engine reads on CS workers (the always-on successor of `CopyGroup::Touch`).

**Rates:** crowd-anim (n0 / n40 / n80): main iterations a second, lane steps a second, main-only pass p50, lane pass mean, the
tail's ms a step, `WaitForFrameJobs` (lockstep) or the list-4 wait (decoupled). Runs: native-vulkan at 16 CPUs (overlapped) and
4 CPUs (`run.affinity=4`), lockstep at 16 CPUs, guest at 16 CPUs. Back to back against the base, quiet CPUs (`cpu_load`), one
sample each unless a pair is too close (memory `cs-perf-run-count`).

**Gate to make `free` the default:**
- writer waits, window waits, update-end join waits and guest stage-5 holds are 0 (the code paths are not taken);
- 0 engine reads on CS workers; `observe` 0 transform, bone and palette mismatches outside the known first-update cases
  (teleport, attach), each named;
- crowd-anim at n80 no slower than `off` in every run kind above, and faster in the overlapped one;
- crowd-anim, lane-combat, stall-walk, judder-walk, pose-watch, first-person-switch and quick in the four modes pass, with the
  shots looked at.

### 5.1 Baseline (this tree, `off`)

`ss-base`: native-vulkan+crowd-anim, 16 CPUs, decoupled and overlapped, this branch's /O2 build (org_integration 5118031e6).
**Not a clean timing run:** other leads' builds used up to 11 of 16 CPUs for 74 s of the world, so the rates are low against
rw-b5c's quiet runs. The lock counts are the useful part.

| Segment | passes/s (main-only/s) | main-only pass | lane pass (frame-job wait) | copy group start to end | update-end joins waited (mean wait) |
|---|---|---|---|---|---|
| n0 | 438 (378) | 1.55 ms | 4.47 ms (2.42) | 0.55-0.64 ms | 29-33% (0.24-0.27 ms) |
| n40 | 290-302 (230-242) | 2.02-2.16 ms | 5.71-5.78 ms (2.95-2.98) | 0.76-0.94 ms | 44-53% (0.30-0.36 ms) |
| n80 | 195-207 (135-147) | 2.88-2.93 ms | 7.20-7.57 ms (3.39-3.63) | 1.17-1.37 ms | 56-59% (0.47-0.56 ms) |

Whole run (`[Lane] tail` at exit): 4,102 overlapped steps; **11,976 read windows, 10,627 waited (89%), 0.18 ms a window on
average, at most 2.3 ms**; **381,739 writer scopes, 44,334 waited, 34.3 s of host-thread time**; 0 writers inside a window,
0 NPC root passes on other threads while reading. The tail ran 2.9 ms a step after its release; list 4 wait 2.86 ms a step
(includes L1). L2 and L3 together cost the main thread about 0.25 ms of an average main-only pass at n0 and about 0.5 ms at n80 (window 0.18 ms averaged over the run, plus the joins),
before the tail's stretch. This matches cpu-perf's 38.8 s and 0.145 ms on its quieter run.

## 6. The implementation leads

Lead A goes first with the publication core; B and C start on `observe` against its interface once it lands (about two days).
Each lead works behind `CS_SIM_SNAPSHOT_FAMILIES` and changes no other family's code.

### Lead A: actors (`snap-actors`)

- **Files:** new `src/Simulation/Publication.{h,cpp}` (the step tables, seal, slot, `FrameSnapshot::sim`); `Simulation/Lane.cpp`
  (`ActorJob` installed under the switch in every mode, the join's republish of dirty actors); `Core/Gpu/WriterPublish.{h,cpp}`
  (actor records, CS palettes); `Core/Gpu/FrameValues.cpp` (actor movers and palettes from records); `Core/Engine/SkinPalettes.h`;
  `Snapshot/Publication.cpp` (take the sealed step); `GrassCollision.cpp`, `Skin/Runtime/Wetness.cpp`, `SkinMaterials.cpp`;
  `Simulation/PoseBack.cpp` (the front-owned bone list for U1).
- **Risks:** the publish cost in lockstep and under 8 CPUs (on the frame-job path); CS palettes differ from the engine's
  (scale, `BSDismemberSkinInstance` partitions, `BSFlattenedBoneTree` bones); rare root writers missed; physics plugins (U1).
- **Done:** `observe` 0 bone, palette and transform mismatches for actors in pose-watch, ragdolls, first-person-switch,
  stall-walk, crowd-anim and lane-combat; `read` for actors with the shots unchanged; the cost table of section 5 for `read`
  against `off`; SE quick.

### Lead B: world objects, materials and particles (`snap-objects`)

- **Files:** `Core/Gpu/WriterPublish.*` (object and projectile records; collapse its per-writer hooks into the publication);
  Cell animations' end in `Scheduling/EngineJobs` (a job-end callback); the controlled-property list (a hook at the world pass's
  controller update or a list built at attach); `Simulation/Lane.cpp` (`WriterJob` publishes); particles (DCLF's particle
  sampling); `Features/TextureTransforms/TextureTransformsPool.cpp`; `Core/Render/Shadow/ShadowBuild.cpp`; `FrameValues.cpp`
  (shading rows, object movers); temp effects' hook.
- **Risks:** inline writers no hook sees (FlameProjectile's local store, plugins that write `local` and call `Update`, rw-b3);
  controllers that write materials shared by many properties (one write, many rows); the Havok children's propagation if it runs
  outside Animated cell object update; particle record size.
- **Done:** `observe` 0 mismatches for every B writer over the same configs plus native-river and forest-walk (UV scroll, water,
  foliage); `read` for B with shots unchanged, including the shadow UV scroll (rc); cost table.

### Lead C: scene structure, lights and visibility (`snap-scene`)

- **Files:** `Core/Engine/Capture/SceneCapture.cpp`, `SceneTracker.*`, `Coordinator/*` (the delta instead of live walks);
  `FrameView/FrameRequests.cpp`, `Handoff/PrimaryCull.cpp`, `Shadows/Local/LocalLightCull.cpp`, `Lod/LodSegments.h`,
  `Fades/*`; `Snapshot/SideEffects.cpp` (S7 / S8 at the capture's end; `ProcessAllQueuedLights` publishes the list);
  `LightLimitFix.cpp`, `Shadows/Native/NativeCasters.cpp`; `Simulation/Lane.cpp` (IO completions at the join); the join's delta.
  Then the removal (section 7) in `CopyGroup.*`, `Lane.*`, `SideEffects.*`, `Scheduling/EngineJobs.*`.
- **Risks:** the widest reader set; structural edits outside the join (loaders' subtrees, the 90-222 non-NPC node passes on
  other threads of rw-b5c 2.1: `Actor::InitNonNPCAnimation`, TESModelDB's processor, `TESObjectLAND::AttachQuadMeshes`); script
  fade writers on the VM thread; U2.
- **Done:** `observe` 0 mismatches for C over the functional suite plus cadence-drop-cells, lod-view, lane-tour2 and menu-scenes;
  `read` for C with shots unchanged; then `free` passes the gate of section 5, and the removal of section 7.

## 7. Removing the copy group and read windows

In this order, each step a commit, each checked by quick in four modes and crowd-anim:

1. **All three families on `read`.** The engine-read counter on CS workers is 0 in the gate's configs.
2. **`free` behind the switch.** Native: `SideEffects::AfterGroup`'s items (S7, S8, the render-unsafe bit, the frame counter,
   stages 5-9) run at the capture's end on the main thread, in today's order. Guest: no stage-5 hold. No update-end join.
   `OpenReadWindow` and the entry and housekeeping windows are not opened (except U1's plugin window, if chosen).
3. **`free` the default** once the gate passes.
4. **Delete the window:** `Tail::WriterScope`, `OpenWindow`, `CloseWindow`, the `MainUpdate` and `Housekeeping` window hooks,
   `Lane::OpenReadWindow` and `CloseReadWindow`. `ActorJob` and `WriterJob` stay as publish points.
5. **Delete the group's gate:** `ReleaseEngine`, `GuestStageEvent`, `JoinAtUpdateEnd` and its `MainTick::AddFront`, the
   render-safe barrier callback (`EngineJobs::SetRenderSafeCallback`; its per-round count stays as a check), `pendingStage5`.
   The members become ordinary game-half jobs; `CopyGroup` shrinks to a dispatcher or goes. `Touch` becomes the always-on
   engine-read check of section 5 (read-window-elimination Q4).
6. **Delete `off`** and the live sampling paths (`SampleRow` on live movers, the engine palette call). `observe` stays as the
   diagnostic.
7. Docs: read-window-elimination.md, cpu-scheduling.md, the engine threading maps' CS side.

**Done (lockremove.md, 2026-12-02).** Steps 1-3 were 355-357. Step 4: the housekeeping and capture windows and
`OpenReadWindow`/`CloseReadWindow` are gone; `WriterScope`, `OpenWindow` and `CloseWindow` stay for U1's plugin windows (CBPC at
Main::Update's entry, HDT-SMP from the temp effects call to the capture). Step 5: `ReleaseEngine`, `GuestStageEvent`, the update-end wait,
the barrier callback and `pendingStage5` stay, taken only by the lane-less fallback; with the publication the seal releases the engine and
nothing waits for the group (members still start at the render-safe barrier). Step 6: `off` and `read` are removed as settings; the live
sampling paths stay for `observe` and the fallback.

## 8. Against the decision log

| Decision | This plan |
|---|---|
| 147 (the loading-screen model reads live) | agrees: unchanged |
| 293 (copy group as Stage A's end state; B3 writers publish) | completes B3. The copy group stops being an end state; 293 named B3 as the step after it |
| 295 (the group's end releases the engine) | **changes it:** stages 5-9 are set at the capture's end in native, and guest holds nothing. Reason: the group no longer reads the engine, so the hold protects nothing |
| 298, 304 (collect off by default, then removed) | **reverses 298's default for actors only under new terms:** per-job publishing, transform half only, CS palettes. 298 itself named CS palettes as the condition |
| 300 (B4 back copies) | agrees: independent. CS reads its publication, not the front. PoseBack's bone map is reused for U1 |
| 306 (`NpcGeneration`, the AddFront join) | `NpcGeneration` becomes the step id; the AddFront join goes in step 5 |
| 308 (the read window) | **changes it:** removed in step 4 |
| 311 (guest pacing) | agrees: the seal and stage 9 before the present stay; with no hold, `CS_PRESENT_RELEASE` still applies |
| 315 (the first-person subtree is game-thread state) | agrees: unchanged |
| rw-b5c's decision 4 (no overlap under 8 CPUs) | unchanged; lead A re-measures the overlap at 4 CPUs under `free`, since the tail being gated off during windows was one cause of its loss there (rw-b5c section 4) |
| rc (ShadowBuild's UV index moves with the texcoords) | agrees: lead B |

## 9. Calls

**The user's:**
- **U1. Physics plugins' bone writes.** CBPC writes NPC bones at Main::Update's entry and HDT-SMP at AE +0x9DC, both on the main
  thread. Today the window keeps them apart from the tail's world pass, which reads and writes the same skeletons. This is the
  engine and a plugin, not CS reading. Options: (a) keep a narrow plugin window (entry and +0x9DC only, only while one of these
  DLLs is loaded); (b) lockstep while they are loaded, which reverses 293's "decoupled always"; (c) no window, accepting the
  plugins' race with the tail. Recommended: (a). CS reads their bones on the main thread either way. **Kept as (a)** (user, 2026-12-02); what each
  plugin would change is in [external-mod-requirements.md](../external-mod-requirements.md#cbpc-and-hdt-smp).
- **U2. The engine's own main-thread code inside the window** (M1 the world cull, M1b the housekeeping FaceGen step). Without the
  window they run beside the tail. Recommended: native skips the world cull once CS's visibility covers its outputs, and the
  FaceGen step runs at the join. The user decides only if either changes what is seen (fades, LOD, a face up to one lane step
  later); otherwise main's call. **Implement the planned approach** (user, 2026-12-02; lead u2cull).
- **U3. Memory.** Estimate: at 80 NPCs, rows and palettes (about 40 movers and 60 bones an actor, current and previous) about
  1 MB a step, under 5 MB with three steps alive and the other families. Only above 64 MB would it be the user's.

**Main's:**
- The publish points of section 2, the switch values, the lead split and order, and the removal order.
- The sealed-step pairing (section 2.1).
- Lockstep and under-8-CPU cost: if `read` is slower than `off` there beyond noise, whether lockstep keeps the old path.

## Open questions

1. Does the Havok children's propagation run inside Animated cell object update? (lead B's first `observe`.)
2. Is a controlled-property list cheaper to build at attach or to collect at the controllers' update? (lead B.)
3. Which structural edits run off the main thread outside the join besides those of rw-b5c 2.1? (lead C, with `observe`.)
4. Does any SKSE plugin read CS's capture-time engine state through CS's API that would now see published values? None known.

## Runs

| Config | Build | Label | Result |
|---|---|---|---|
| native-vulkan+quick (warm-up, `run.timeout_s=1200`, `cs.hang_watchdog=0`) | 5118031e6 /O2, stage `snapsim` | `ss-warm` | passed |
| native-vulkan+crowd-anim | the same | `ss-base` | passed; section 5.1. CPUs saturated by other builds 74 s of the world (rates low, counts valid) |

The stage was deleted after the runs.

## Proposed decision-log line

(next). **snapsim: CS's reading lock is replaced by writer-published simulation snapshots** ([snapsim-design.md](snapsim-design.md)).
Engine writers publish what CS draws into a per-lane-step publication, sealed whole and read latest-wins through the frame
snapshot: actors at the per-actor world pass job's end with CS-computed palettes, Player3D on the main thread, world objects at
Cell animations' end and the lane's Animated cell object update and Particles jobs, structure as a delta at the join and the
cell events, lights at the engine's light queue. `CS_SIM_SNAPSHOT=off|observe|read|free`; `free` drops the copy group's stage
hold, the read window, the update-end join and guest's stage-5 hold, and becomes the default once crowd-anim, lane-combat,
movement and quick in four modes pass with those waits at 0. Three leads by family (actors, objects, scene), then the removal.
Changes 295 (stages released at the capture's end) and 308 (no read window); completes 293's B3. User calls: the physics
plugins' window (U1), the engine cull and FaceGen step (U2, only if visible).
