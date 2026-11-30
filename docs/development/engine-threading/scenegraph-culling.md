# Engine threading map: the scene graph and culling

Mapper `map-scenegraph`, 2026-11-29, for the lead `re-readwindow`. Skyrim SE 1.5.97 and AE 1.6.1170. Sources: Ghidra over HTTP
(read only; AE program `/skyrim/ae/SkyrimSE.exe.unpacked.exe`, SE `/skyrim/se/...`), the address libraries, CS code at
org_integration d1c48b7c6, and the earlier engine notes this page builds on (they are cited, not repeated):

> **CS's side has changed since this map.** It describes CS at org_integration d1c48b7c6. Stage A replaced the engine-read
> window, its leases, `WindowWriters` and the close's wait with one copy group per update that starts at the render-safe
> barrier and whose end signals stages 5-9 (`Snapshot::CopyGroup`, [../plans/rw-stagea.md](../plans/rw-stagea.md), decision
> 295). The post-render list's Sky, Shared particles and Update grass jobs run on the main thread at the frame-job wait
> ([../plans/rw-b2.md](../plans/rw-b2.md)), and the simulation lane splits Main::Update into passes
> ([../plans/rw-b5.md](../plans/rw-b5.md)). The engine's side is unchanged.

- `docs/development/skyrim-engine-notes.md`: "The primary's cull: the scene lists", "Engine side effects of the culls (T7a)",
  "T7b0" (who sets `kAccumulated`, the stage order inside one frame), "Where the engine imports the world: threads", "LOD swaps
  and their gates", "Scene state writers".
- `docs/development/plans/render-side-effects.md` (S1-S25) and decisions 12-14, 33-37 in `plans/render-thread-decisions.md`.
- Sibling maps in this folder: `main-loop.md`, `animation.md` (job table, the animation jobs), `render-effects.md` (stages and the
  mask; it covers the mask too, and this page agrees with it).

Marks: **[V]** verified here or in a cited note by Ghidra decompile or disassembly; **[M]** measured in a cited run; **[I]**
inferred. Addresses are AE unless marked SE. Ids are address-library ids, written "SE id / AE id".

## Summary

- **"Non-render-safe" is a thread-ownership rule for the scene graph, not a flag on objects.** One global bit set, the
  *render-unsafe mask* (SE 517486 `0x142f3a2c0` / AE 404075 `0x14319aec0`), holds one bit per thread that currently owns the
  scene graph. `TaskQueueInterface::ShouldUseTaskQueue` (SE 38079 / AE 39033) returns true when the frame jobs are running and
  **any other** thread's bit is set. About 100 sites (actor 3D updates, attach/detach, cell moves, Havok add/remove, Set3D-like
  vfuncs, life state, explosions, water placement) then queue the change on `BSTaskPool` instead of making it. The queue is drained
  at one fixed point: the **"Post process"** job (AE 39092), after the draw. [V]
- The main thread sets its bit at `Main::Update`'s start (AE 36564 +0xC4) and the engine clears it after the world draw
  (`Main::Draw`, SE 35560 +0xA01 / AE 36559 +0xA0F). So in vanilla: **while the main thread walks, culls and draws the live scene
  graph, every structural or 3D change from another thread is deferred to the post-draw drain.** The jobs that must change 3D
  directly (Actor animation, Cell animations, Ragdoll post physics, IO, Non render-safe AI, Post process) set their own bit for their
  run. "Non render-safe AI" (AE 39089) is the AI step whose 3D effects (the player's third-person 3D, AE 40522) may only happen once
  the render is done reading. [V]
- **Nothing else guards the scene graph.** `NiNode::AttachChild` (AE 70289), `DetachChild` (AE 70292), `NiAVObject::Update`
  (SE 68900 / AE 70251) and `UpdateDownwardPass`/`UpdateWorldData` write children arrays and world transforms in place with no
  lock; only reference counts are atomic, and the last release runs the destructor at once on the releasing thread. The few real
  locks are local: the portal graph's visibility map (AE 411193), the particle manager (AE 411271), the terrain/LOD manager
  (AE 402330, a recursive `BSSpinLock`), the `BSTaskPool` queue lock (AE 403767) and the render-pass pools. [V]
- **The engine has one native "double buffer"**: `NiAVObject::previousWorld` (+0xB0), copied from `world` (+0x7C) at the first
  `UpdateWorldData` of each new `gFrameCounter` (+0x104 stamp). It is a per-frame previous, not a published copy. [V]
- **In CS's native mode the renderer no longer reads the scene graph.** Routed updates never call `Main::DrawFrame`; the engine
  culls (`BSCullingProcess`, the scene lists, accumulators, render-pass registration) do not run; CS produces their game-visible
  side effects (S6-S11) from its own SIMD cull and readbacks. The only reader that needs the scene graph still is **DCLF's capture
  inside the engine-read window** (`EngineReadWindow`, open at DCLF's game half, closed after the routed game frame, now waiting for
  the sampling job, decision 292). CS keeps the engine's mask semantics: it clears the main bit after the window closes
  (`SideEffects::AfterRenderHalf`), so structural changes still land at the Post-process drain, outside the window. [V]
- **Coupling that remains is inside one update, not between update and render.** Every scene-graph writer (animation jobs, Havok
  node transforms, controllers, the IO pump, the task drain, the grid controller, LOD swaps) runs once per `Main::Update` and the
  main thread joins all of them (`WaitForJobTask`, `WaitForFrameJobs`, AE 35409) before its next iteration. With many NPCs the
  update stretches because those jobs are on the update's critical path, plus CS's sampling wait at the close. Untying the main
  thread's iteration (input, camera, player) from NPC animation means letting those writers span more than one main-thread
  iteration, which the single-version scene graph does not allow today. Options and blockers are in section 5.

## 1. Findings log

Appended as found. Each item: what, where, evidence, mark.

### 1.1 The render-unsafe mask and ShouldUseTaskQueue [V]

- Global: SE 517486 `0x142f3a2c0`, AE 404075 `0x14319aec0`, a `uint32` bit set.
- Per-thread bit: TLS block `+0x688`. First use allocates the next bit: `bit = 1 << (++counter & 31)`, counter AE `0x142013ae0`
  (SE `0x141df02b8`). So at most 31 threads ever get distinct bits; later threads alias (bit index wraps) [V for the arithmetic,
  I for whether more than 31 threads ever ask].
- Setter `SetRenderUnsafe(bool)`: SE 38080 `0x14063f8d0` / AE 39034 `0x1406d1f90`. `lock or` the bit in, or `lock and ~bit`. [V]
- Save-and-set: SE 38082 `0x14063f9a0` / AE 39036 `0x1406d2060`: stores "was my bit set" into an out byte, then sets it. Restore:
  AE 39037 `0x1406d2100` = `SetRenderUnsafe(saved)`. [V]
- `ShouldUseTaskQueue()` SE 38079 `0x14063f810` / AE 39033 `0x1406d1ee0`:

  ```c
  bool ShouldUseTaskQueue() {
      if (!JobsRunning(1)) return false;          // AE 0x1405fc020: ServingThread singleton +0x6C == 1
      uint mine = tls->renderUnsafeBit;           // allocated on first use
      return (g_renderUnsafeMask & ~mine) != 0;   // some OTHER thread owns the scene graph
  }
  ```

  `JobsRunning(n)` (AE `0x1405fc020`) reads `JobListManager::ServingThread` `+0x6C`: with `n == 1`, "the frame jobs are running";
  with `n == 0`, "any state but idle". Outside the frame jobs (load screens, paused menus) nothing is queued. [V]
- Writers of the mask (AE xrefs to `0x14319aec0`): the setter and save-and-set above, and inline save/set/restore in
  `Job_Actor_animation` (AE 39054 `0x1406d2670`), `Job_Cell_animations` (39067 `0x1406d29d0`), `Job_Ragdoll_post_physics`
  (39068 `0x1406d2aa0`), `Job_IO` (39084 `0x1406d3060`), `Job_Non_render_safe_AI` (39089 `0x1406d3210`, twice, nested) and
  `Job_Post_process` (39092 `0x1406d34b0`). Callers of the setter: `Main::Update` (+0xC4, set), `Main::Draw` (+0xA0F, clear) and
  those jobs' restores. SE has the same set (xrefs of `0x142f3a2c0`: `0x14063ffa0`, `0x140640300` Cell animations SE 38111,
  `0x1406403d0`, `0x140640970` IO, `0x140640b20` Non render-safe AI SE 38133, `0x140640db0` Post process SE 38136). [V]
- Callers of `ShouldUseTaskQueue` (SE xrefs, capped at 100): `AIProcess::Update3DModel_Impl`, `Actor::DoReset3D`,
  `Actor::SetLifeState`, `Actor::DoDamage`, `TESObjectREFR::MoveRefToNewSpace` (six sites: re-place in cell, vfunc `+0x428`
  set-3D-like, `+0x328`, `+0x330`), `PlayerCharacter::SwitchSkeleton`, `AIProcess::KnockExplosion`, `SpawnHazardEffect::Finish`,
  `BGSAutoWater::GeneratePlaceableWater`, `DoorObstacleAdapter::Func2`, and about 85 unnamed functions. The pattern at each:

  ```c
  if (TaskQueueInterface::ShouldUseTaskQueue())
      taskQueue->QueueX(ref);          // BSTaskPool vfunc, e.g. SE 0x1405c4180 / 0x1405c4240 / 0x1405c3930 / 0x1405c37d0
  else
      ref->vfunc_0x428(0);             // the 3D change itself, now
  ```

  (from `MoveRefToNewSpace` SE `0x140297b00` and `Update3DModel_Impl` SE `0x140650e00`). [V]
- Meaning, precisely: **a thread with its bit set is the scene graph's current owner; a change asked for by any thread while
  another thread owns it is queued.** The main thread owns it from `Main::Update`'s start to the end of the world draw. A job that
  sets its bit makes its own direct changes legal only when it is the sole owner (main bit clear), which holds for the jobs in the
  post-draw stages; and it makes every other thread defer meanwhile (its job-list workers included). [V for the logic; the stage
  timing is from `render-effects.md` 2.1 and `skyrim-engine-notes.md` T7b0]

### 1.2 The BSTaskPool drain: where deferred structural changes land [V]

- `TaskQueueInterface` singleton SE 517228 / AE 403759 is the `BSTaskPool`. Its drain is AE 36588 `0x1406479e0`:

  ```c
  void Main_DrainTaskPool() {      // AE 36588
      FUN_14033fa30();
      BSTaskPool_TakeToken(pool);  // AE 36889: WaitForSingleObject(pool->impl+0x28 semaphore), --count +0x30
      BSTaskPool_Process(pool);    // AE 36891: save-and-set mask bit; BSSpinLock AE 403767 (owner tid 0x1431993d8, count +4);
                                   //   while (queue->Pop(&task)) handler(&task);   handler = BSTaskPool_HandleTask AE 36991
      BSTaskPool_GiveToken(pool);  // AE 36887 0x1406546b0: ReleaseSemaphore, ++count
  }
  ```

- **Unpaused play:** the drain runs in `Job_Post_process` (AE 39092 `0x1406d34b0`), on the serving thread with its mask bit set,
  in the post-first-person stage, then it runs Papyrus' job list 1 and signals event 0x16. **Paused or menu mode:** `Main::Update`
  drains inline at +0xB7E..+0xBB2 (save-and-set +0xB7E, `FUN_14033fa30` +0xB84, take +0xB90, process +0xB9C, give +0xBA8, restore
  +0xBB2), inside `if (!framesRunning)`. SE matches: SE `Main::Update` (SE 35565 `0x1405b2ff0`) drains only when the frame jobs are
  off (SE 35914/35916/35912 between 38082 and its restore). [V]
- So deferred attaches and detaches, queued 3D updates and Havok adds land **after the world draw in vanilla**, and in CS native
  **after `EngineReadWindow::Close`** (the post-first-person stage starts only after CS signals stages 8 and 9 in
  `AfterRenderHalf`). [V for the order of calls in `Publication.cpp`; stage gating from `render-effects.md`]
- SKSE's `TaskInterface::AddTask` queue is processed from a hook in BSTaskPool's processing, so SKSE plugin tasks run in the same
  drain, on the Post process job's thread in unpaused play. [I: SKSE source, not checked against this build]
- The semaphore token (+0x28) has no other direct caller in AE (xrefs of 36887/36889: only `Main::Update` and AE 36588), so its
  other holder is inlined or absent. [V for the xrefs; open question 6.3]

### 1.3 Scene graph structure and transforms carry no locks [V]

- `NiNode::AttachChild` AE 70289 `0x140d1d100` (NiNode vtable AE 237098 `0x1419ab150`, slot 0x35): refcount `lock inc` on the child,
  `FUN_140d1c530` (sets `parent`), then a first free slot or append into the children array (`+0x110`: data `+0x118`, capacity
  `+0x120`, size `+0x122`, grow step `+0x126`; count `+0x124`). No lock. Ghidra names it `BSFaceGenNiNode::AttachChild` because
  the body is shared. [V]
- `NiNode::DetachChild1` AE 70292 `0x140d1d360` (slot 0x37): finds the child (by `parentIndex` `+0x38`, or a scan), clears
  `parent` (`+0x30`) and `parentIndex`, removes it from the array, drops references; when a count reaches 0 it calls vfunc `+0x08`
  (`DeleteThis`) at once. No lock. [V]
- Reference counts: `NiRefObject` `+0x08`, `lock inc`/`lock dec`; the last release deletes on the releasing thread. The engine has
  **no general deferred deletion of NiObjects**; the deferrals are specific: queued detaches (1.2), render passes (1.5), and CS's
  own retire queue for objects a snapshot names (`Snapshot::Retire`, rule 14 of the handoff). [V for the pattern in 70289/70292;
  I for "no general deferral" (no global NiObject release queue found)]
- `NiAVObject::Update(NiUpdateData&)` SE 68900 / AE 70251 `0x140d1bf70`: `this->UpdateDownwardPass(data, 0)` (vfunc 0x2C), then
  `parent->UpdateUpwardPass(data)` (vfunc 0x3D, bounds up the chain). About 240 direct callers in AE. [V]
- `NiNode::UpdateDownwardPass` AE 70301 `0x140d1dad0`: controllers first (when `NiUpdateData` flags bit 0: each controller
  vfunc `+0x138`), `UpdateWorldData` (vfunc 0x30), then each child's `UpdateDownwardPass`, merging `worldBound` (`+0xE4`) into the
  node's. Plain loads and stores. [V]
- `NiAVObject::UpdateWorldData` AE 70539 `0x140d27540` (Ghidra: `BGSDecalNode::UpdateWorldData`, shared body):

  ```c
  if (lastUpdatedFrameCounter < gFrameCounter || gFrameCounter == 0 || (data.flags & 2)) {
      lastUpdatedFrameCounter = gFrameCounter;   // +0x104
      previousWorld = world;                     // +0xB0 <- +0x7C, 0x34 bytes
  }
  world = parent ? (flags & (1 << 9) ? ... : parent->world * local) : local;   // +0x7C from +0x48
  ```

  `gFrameCounter` is SE 525008 / AE 411489 `0x14328cc6c`. CS moves it once per game update (S2, decision 35), so `previousWorld`
  means "this object's world at its first update of this game update", independent of render rate. CS does not read it
  (`FrameValues.cpp` keeps its own previous per render, handoff rule 9). [V]
- Who writes world transforms (each runs `Update`/`UpdateDownwardPass` on its own subtree, in place):

  | Writer | Thread | When in the update | Source |
  |---|---|---|---|
  | Actor animation (graph, bones) via `Job_Actor_animation` (AE 39054), job list 5 | job workers | "prepare render" stage | `animation.md` F2 [V] |
  | Player third-person 3D, `Job_Non_render_safe_AI` (AE 39089) -> AE 40522 | serving thread | post-first-person stage | `StallProbe.cpp`, decisions 280 [V] |
  | Cell animations (controllers, managed nodes) `Job_Cell_animations` (AE 39067) -> `FUN_14019c0f0(TES, time)` (AE 13291) | job workers | "render scene" stage, after stage event 5 | engine notes T7b0 [V] |
  | Animated cell object update (Havok node transforms, AE `FUN_140ea55a0`) `Job` AE 39100 | job group | post-first-person stage | engine notes [V] |
  | Ragdoll post physics (AE 39068) | job workers | "render scene" stage | [V] |
  | `UpdateAnimationJob` via "Main update cells" (`Job_TES_animation`) | job workers | from `Main::Update` +0x29F, joined at +0x2E7 | T7b0 [V] |
  | Projectiles' `Update3D` (SE 42946 / AE 44126) from the projectile manager (AE 44091 +0x2F3, 44094 +0x8F2) | main thread | `Main::Update` | engine notes [V] |
  | Camera node (`PlayerCamera::Update`, SE 49852 / AE 50784) | main thread | `PlayerCharacter::Update` | `decoupled-input-streaming.md` [V] |
  | 3D loads (`QueuedReference` finish via the IO pump AE 75705 in `Job_IO` AE 39084) | job thread | "render scene" stage | engine notes [V] |
  | Grid controller (cell attach/detach, synchronous Load3D) TES AE 13288 | main thread | `Main::Update` +0x825 | [V] |
  | LOD swaps (attach/detach blocks) drained by AE 31802 `FUN_14050e430` under `BSSpinLock` AE 402330 | job (`Job_Partial_Terrain_Manager_Update`) or main (grid controller) | "Main update cells" or +0x825 | engine notes "LOD swaps" [V] |
  | Particle masters `UpdateDownwardPass` (`Job_Particles`) under read lock AE 411271 | job workers | "render 1st person" stage | engine notes [V] |
  | BSTaskPool tasks (queued attaches, `QueueUpdateNiObject`, 3D model updates) | serving thread (Post process) | post-first-person stage | 1.2 [V] |

### 1.4 Culling in the engine, and what of it still runs in native [V unless marked]

- Vanilla culls all run inside `Main::DrawFrame` (SE 35556 / AE 36555) on the main thread and its list jobs: the actor pre-cull
  (`HighActorCuller`, from `Main::SetupSunAndSky` AE 36561), `DrawWorld_BuildSceneLists` (AE 36643, a job), the light assignment
  (AE `FUN_1414a2170`), `CalculateAndDrawShadowCasterLights` (AE 107132: sun cull, main event 5, the list cull jobs with one
  `BSGeometryListCullingProcess` each, `BSCullingProcess::Process1` AE 76553), first-person culling (AE 36563), the water culls, and
  each shadow light's `Accumulate`. Registration into `BSShaderAccumulator`s builds the render-pass lists. See engine notes "The
  primary's cull".
- **The one cull-shaped step in `Main::Update` itself:** the room walk. +0x951 `FUN_1401a4a00` (AE 13409) and +0x960 AE 106380,
  then `NiCullingProcess::SetFrustum` on scene-list process 0 (`*0x14338c8a0`, AE 415022) and on the water process `0x14338c648`
  with the world camera's frustum (`camera +0x150`), then +0x9BF `FUN_1401a43c0` (AE 13408): clears and rebuilds the portal graph
  entry's visibility map (process 0 `+0x30190`) through `BSPortalGraph` `Traverse` (AE 106378). The map is read under the
  read/write lock AE 411193 `0x1432846c8` by `Main::IsRoomVisible` (SE 35608 / AE 36618). CS's `PortalViews::Build` runs in this
  walk and CS answers `IsRoomVisible` (S10). [V]
- In **native routed updates** `Main::DrawFrame` is not called. CS's game frame (`RenderThread::GameFrame`) runs instead and calls
  only two engine helpers from DrawFrame's body: the world scene graph upkeep (SE 74986 / AE 76748 `0x140e2f420`: re-attach the
  `BSSceneGraph` camera `+0x128` under the root's first child if it moved, then `NiAVObject::Update` on it) and the render-pass
  return (SE 100722 / AE 107502, 1.5). The culls, the scene lists and the accumulators do not run. [V: `RenderThread.cpp:315-324`]
- Their game-visible products are CS's, on the game thread (decisions 12, 13, 37): `kNotVisible` and `Actor +0x274/+0x27C` (S6),
  `kAccumulated` bit 26 (S7), fade/LOD fields (S8), `lastAccumulatedFrameCount` (S9), the portal visibility answer (S10), the
  multibound result `BSMultiBoundShape +0x10` read by the tree loop AE 27094 (S11). [V, render-side-effects.md]

### 1.5 Render passes: a per-thread pool and a once-per-frame return [V, AE]

- `BSShader::MakeRenderPass` AE 107497 `0x1414e92a0` pops a `BSRenderPass` (0x48 bytes) from a free list chosen by the thread's
  TLS `+0x9F4` index (pool array at AE `0x14338cc70`, 0x28-byte stride: head, tail, owner tid `+0x10`, count `+0x14`), **without a
  lock**, and stamps the pool index into the pass (`+0x40`). Two pools of 0xFFFF passes each are made at init (AE `0x1414e9490`).
- `BSRenderPass::ClearRenderPass` AE 107498 `0x1414e93a0` does not free: it pushes the pass onto a global queue (AE 415154
  `0x14339ccb0`); when the ring (`0x1433dccc0/c8`, 0x4000 slots) is full it first runs the return itself.
- The return AE 107502 `0x1414e9720` pops the queue and pushes each pass back onto its own pool's free list under that pool's
  spin lock. Callers: `Main::DrawFrame` (AE 36555 +0x5F5), AE 82084 `0x140fa4f00` (interface), the full-ring fallback, and CS's
  routed game frame and its Scaleform recorder.
- So the pass lists are a single-producer-per-pool structure with a deferred, once-per-frame recycle: the recycle is "render-safe"
  only at a point where no thread is making passes. In native this matters only where engine code still asks for passes
  (`GetRenderPasses` from CS's classification or the Scaleform recorder). [I: which CS paths call it; open question 6.4]

### 1.6 CS's engine-read window and its writers [V, CS code]

- `EngineReadWindow` (`src/Features/DrawcallLimitFix/Core/Engine/EngineReadWindow.{h,cpp}`): one atomic word (open bit, writer
  suspension count, leases in flight). `Open()` in `FrameDriver::GameFrameStart` (DCLF's game half, inside CS's game frame or
  guest's `SetupSunAndSky`), `Close()` after the routed game frame in `Publication.cpp` `RoutedUpdate` (and at `EndUpdate`, and
  after unrouted DrawFrame calls); guest closes at its Present (`CloseAtPresent`). `Close` waits for the frame values sampling the
  window kicked (decision 292), then refuses new leases and drains those in flight.
- Leased readers (each takes a `Lease` per item or chunk): `FrameValues` sampling (placements: `world`; skin palettes: bone
  `world`s; shading), `PrimaryCull`, `Classification`, `FrameRequests`, `FadeSeeds`, `FadeRootBounds`, `LocalLightCull`,
  `CullCounters`.
- Writers that run inside the window and are fenced: `Job_Cell_animations`' update call and the animated cell object update's
  queue/wait calls (`WindowWriters.cpp`) wait for the sampling, then `Suspend()` the window until they finish.
- Unfenced engine writes during the window are kept out by the mask: the IO job's attaches into live parents and queued 3D updates
  go to BSTaskPool because the main bit is still set; CS clears it in `SideEffects::AfterRenderHalf`, **after** `Close`
  (`Publication.cpp:488-489`), and the drain runs later still. [V for the order; I that no IO-path attach bypasses
  `ShouldUseTaskQueue`]
- Structural edits are captured by event detours rather than walks (`SceneStore::InstallSceneEvents`, SceneWriterFramework
  families `CHILD_ATTACHED`, `CHILD_DETACHING`, `MOVED`, `HIDDEN`, `FADE_RESET`, `SWITCH_*`, `HAVOK_NODE_TRANSFORM`, `MOVE_PROJECTILE_3D`,
  the LOD segment and tree-animation hooks). So CS already sees a delta stream of every structural change. [V: `extern/SceneWriterFramework/include`]

## 2. Definition: what "non-render-safe" means in this engine

**Definition.** An operation is *non-render-safe* when it changes the scene graph's structure or an object's 3D (attach, detach,
replace a reference's 3D, move a reference between cells, add or remove a Havok body, rebuild an actor's model, change a node a
renderer walk follows), so that it must not run while another thread may be walking the scene graph. The engine enforces it in one
way only: the thread that walks the scene graph holds its bit in the render-unsafe mask, and every other thread asks
`ShouldUseTaskQueue()` before such an operation and queues it on `BSTaskPool` if the answer is yes. The queue is applied at one sync
point per frame, the Post-process drain, after the draw.

Evidence:

1. The mask is a set of thread bits, set and cleared atomically (1.1). [V]
2. `ShouldUseTaskQueue` is "frame jobs running and some other thread holds a bit" (1.1). [V]
3. Its callers are 3D/structural operations with a queued twin (1.1, SE xrefs). [V]
4. The main thread holds its bit from `Main::Update`'s start to the end of the world draw, the span in which vanilla walks, culls
   and draws the live graph (`Main::Update` +0xC4, `Main::Draw` +0xA0F). [V]
5. The jobs that touch 3D directly mark themselves; "Non render-safe AI" runs only in the post-first-person stage, when the main
   bit is clear, and does the player's 3D update there (AE 40522). [V]
6. The drain is `Job_Post_process` in play, `Main::Update` itself when the jobs are off (1.2). [V]

What it is **not**:

- Not a per-object flag. `kRenderUse` (bit 22) is the geometry's light-assignment validity (engine notes T7a), not a render-safety
  mark. [V]
- Not a lock on reads. Transforms, bounds, flags and fade fields are written in place by animation, controller and Havok jobs while
  the draw reads them, ordered only by the job stages (T7b0's table): the engine accepts torn or one-frame-old reads there. [V]
- Not a deletion rule. Last references delete at once on whatever thread drops them (1.3). [V]

What it means for CS: in native the renderer reads snapshots, so "render" in "render-safe" now means **DCLF's capture window**.
The mask still does its job for that window because CS clears the main bit after the window closes.

## 3. State table

"Rate coupling" says what breaks if the game thread iterated at a different rate from the reader. N = the current update.

| State | Writer (SE / AE, thread, phase) | Readers | Sync | Rate coupling |
|---|---|---|---|---|
| Render-unsafe mask SE 517486 / AE 404075 | `Main::Update` +0xC4 set (main); `Main::Draw` +0xA0F clear (vanilla), CS `AfterRenderHalf` (native); jobs AE 39054/39067/39068/39084/39089/39092 save-set-restore | `ShouldUseTaskQueue` (~100+ sites, any thread) | `lock or/and` | Per update. If the main thread iterated without the jobs, its bit would be set during their direct 3D work, so they would queue everything; harmless but it moves all 3D to the drain |
| BSTaskPool queue (TaskQueueInterface SE 517228 / AE 403759) | any thread that got `true` | drain AE 36588 (Post process job; Main::Update when paused) | queue spin lock AE 403767; drain token semaphore | Changes land once per update after the draw/close. A faster main thread would see them later in wall time, never torn |
| Children arrays `NiNode +0x110..+0x126`, `parent +0x30`, `parentIndex +0x38` | AttachChild AE 70289 / Detach AE 70292 / SetAt: grid controller (main, +0x825), BSTaskPool drain (serving), IO pump (job, unparented subtrees), LOD drain (job or main), particle manager (job, under its lock) | engine culls (vanilla), DCLF event detours, CS's walks in the window, game logic lookups (`GetObjectByName`), SKSE plugins | none (the mask keeps live-parent edits out of the draw/window) | Structural edits inside a CS window would race the leases; today the mask and stages keep them out |
| `world` `+0x7C`, `worldBound` `+0xE4`, `local` `+0x48` | `UpdateDownwardPass`/`UpdateWorldData` from every writer in 1.3's table | game logic (camera from the 3D root, AI, LOS, VATS, head tracking), Havok keyframed bodies, DCLF sampling (leased), SKSE plugins (HUD, IK mods) | none; job stages order them | Single version. A reader on another cadence sees whichever update last wrote, possibly mid-subtree |
| `previousWorld` `+0xB0`, `lastUpdatedFrameCounter` `+0x104` | `UpdateWorldData` AE 70539 at the first update of a new `gFrameCounter` | vanilla motion vectors (renderer), decals (`BGSDecalNode`, S2) | `gFrameCounter` step (CS: once per update) | Already per game update in native |
| `gFrameCounter` SE 525008 / AE 411489 | CS once per game update (native); `Renderer::End` (vanilla) | `UpdateWorldData`, animation rate (AE 38054), pass queue resets | plain | Tied to updates by CS's choice |
| `flags` `+0xF4`: `kAccumulated` 26, `kNotVisible` 20, app-cull 0 | CS on the game thread (S6, S7), LOD shows/hides (AE `FUN_1405103e0` etc.), culls (vanilla) | `UpdateAnimationJob`, managed nodes AE 19384, tree clock, light receivers, `ModifyAnimationUpdateData` | plain RMW (a write during a list cull can lose bits, T7b0) | CS writes once per update from last render's verdicts: one update stale by design |
| Fade/LOD fields `BSFadeNode +0x130..+0x153` | CS fade write-back (S8); AE 19384's own fade step on job threads | animated-reference test, `HighActorCuller`, tree LOD | plain | As above |
| Portal visibility map (process 0 `+0x30190`) | room walk AE 13408 (`Main::Update` +0x9BF, main) | `Main::IsRoomVisible` AE 36618 (detoured by CS: answered from `PortalViews`); shadow caster selection | RW lock AE 411193 | Per update; CS's portal walk is a ticket part |
| Culling processes' frustum (`*0x14338c8a0`, `0x14338c648`) | `Main::Update` +0x984/+0x9A2 (main) | the walk; vanilla culls | none | Per update |
| `BSMultiBoundShape +0x10`, `BSMultiBoundNode::lastAccumTime` | CS around the tree loop (S11); `BSMultiBoundNode::OnVisible` AE 76690 (vanilla culls) | tree manager loop AE 27094 (`Main::Update` +0x2D6) | none | Per update |
| LOD quadtree, block handles, terrain manager | AE 31802 under `BSSpinLock` AE 402330 (job "Main update cells" or main grid controller); swaps' `Func2`s | DCLF LOD gates, the render thread's flip of app-cull bits (gated) | recursive spin lock | Gated by DCLF so a swap shows in the render that draws it |
| Render passes (pools AE `0x14338cc70`, return queue AE 415154) | `MakeRenderPass` AE 107497 (any registering thread, lock-free per pool) | accumulators, batch renderer | per-pool spin lock only in the return AE 107502 | Return once per DrawFrame (vanilla) or CS's game frame (native) |
| Particle masters (manager AE `0x143284b88`, lock AE 411271) | `Job_Particles` updates, `Job_Post_reset` creates | engine cull list 0 (vanilla), DCLF | RW lock | Per update |
| CS engine-read window state | `Open` (game half), `Close` (end of game frame), `Suspend`/`Resume` (fenced writers) | every DCLF lease | one atomic word | Holds the main thread until the sampling job is done (decision 292) |

## 4. Call order relative to Main::Update (AE 36564 `0x140645ea0`, offsets of the calls) [V]

Ids for SE from the cited notes where known. "Jobs" = the serving thread's stage lists (`animation.md` F1, `render-effects.md` 2.1).

| Offset | Call | Scene graph effect | Thread |
|---|---|---|---|
| +0x3E | `BSThreadStagesManager` reset (AE `0x140cfd280`) | stage events reset | main |
| +0xC4 | `SetRenderUnsafe(true)` AE 39034 | **main owns the scene graph** | main |
| +0x29A/+0x29F | `FUN_1405fc260`, `JobListManager::StartFrameJobs` AE 35408 (play only) | "Main update cells": `UpdateAnimationJob`, partial terrain/LOD update | jobs |
| +0x2A7 | AE 36581 (player and camera, `PlayerCharacter::Update`, `PlayerCamera::Update`) | camera node, player root | main |
| +0x2D6 | `BSTreeManager` AE 27093 (tree LOD loop AE 27094, wind clock) | reads `BSMultiBoundShape +0x10`, `kAccumulated` | main, beside the jobs |
| +0x2E7 | `WaitForJobTask(0, 0x18)` | joins `UpdateAnimationJob` | main |
| +0x2F3 | projectile manager AE 44091 | projectile `Update3D` | main |
| +0x5C7 | IO pump AE 75705 (paused/menu path only) | 3D finishes | main |
| +0x741 | `ProcessLists` update AE 41391 | actor logic | main (+jobs) |
| +0x7F6 | AE 36567 round-robin housekeeping | | main |
| +0x825 | grid controller TES AE 13288 | **cell attach/detach, synchronous Load3D**, LOD drain | main |
| +0x82F..+0x859 | `SetJobTaskEvent(1..4)`, `BGSDecalManager` AE 15207 | releases "update player" and "prepare render" stages (actor animation job list 5) | main / jobs |
| +0x87A..+0x899 | AE 107121 (`State` +0x28 = world root), AE 107127 (camera FOV) | | main |
| +0x8B3 | `WaitForJobTask(0, 1)` (frame jobs only) | | main |
| +0x8E6..+0x8FE | `ProcessLists` AE 41390, projectiles AE 44094, TES AE 13292 | late actor/world node updates | main |
| +0x951..+0x9BF | AE 13409, AE 106380, two `SetFrustum`s, **room walk AE 13408** | portal visibility map | main |
| +0x9D0, +0x9DC | AE 19865, AE 93519 | | main |
| **+0xA97** | **`Main::DrawFrame` AE 36555** (CS thunk `MainUpdate_DrawFrame`) | vanilla: culls and draw, mask cleared after the world draw; native routed: capture, **window open** (game half), sampling, **window close**, `AfterRenderHalf` (mask clear, stages 5-9), publish, pace | main |
| (jobs) | "render scene": Cell animations (fenced), Ragdoll post physics, IO | controllers, ragdolls, 3D finishes (live-parent edits queued) | jobs |
| (jobs) | post-first-person: Non render-safe AI (player 3D), Animated cell object update (Havok node transforms, fenced), Post process (**BSTaskPool drain**), Poll controls | deferred structural changes land here | jobs |
| +0xAA8 | `UpdateTimeManager` | | main |
| +0xAAD | `WaitForFrameJobs` AE 35409 | joins every stage: **the update cannot end before all scene writers end** | main |
| +0xB7E..+0xBB2 | paused only: BSTaskPool drain inline | | main |

## 5. Decoupling options

The goal: the main thread iterates (input, camera, player, game logic) at its own rate, and NPC animation and the engine's other
scene updates stop stretching that rate. The render thread is already independent in native. What still ties the main thread to
NPC work is that every scene-graph writer runs inside the same `Main::Update` and is joined at `WaitForFrameJobs`, and that the
scene graph has one version that game logic, the jobs and CS's capture all read.

### 5.1 Remove what CS itself adds to the critical path (cheap, low risk)

- The window close waits for the sampling (0.3-1.2 ms mean at 4 CPUs, up to 6.7 ms, rel-playeranim). Start the sampling earlier or
  at a higher priority, or let the closer run unstarted chunks, as rel-playeranim's follow-up says. A lease on the main thread is a
  defect today; allowing the closer to run chunks needs that rule relaxed for the close only.
- The fenced writers (Cell animations, Animated cell object update) wait for the sampling. They are in the "render scene" and
  post-first-person stages; every millisecond they wait is a millisecond of `WaitForFrameJobs`.
- Blockers: none in the engine. Risk: priority inversion with Skyrim's job threads (sched round).

### 5.2 Signal the stage events and clear the mask at the capture, not after the game frame (moderate)

Decision 34 planned this for phase 7; it is still after the game frame (`Publication.cpp:488-489`). Doing it lets the
post-first-person stage (player 3D, Havok node transforms, the drain) overlap CS's game frame. It needs the capture to stop reading
the live scene graph after the signal, which means:

- the sampling has finished (or reads a CS copy), and
- every DCLF lease user is done, because the drain's attaches and detaches would then run beside them (the mask would no longer
  defer them).

So 5.2 depends on 5.3 or on the sampling finishing first. Gain: the post-draw stage overlaps CS's UI recording and publish. Risk:
the structural edits in the drain race any late DCLF reader; the release guard and `Touch` counters would show it.

### 5.3 Writers publish, the capture stops walking (the real decoupling of CS's reads)

- CS already hooks almost every writer (SceneWriterFramework events and moves, Havok node transform, animation graph place, the
  cell/LOD/decal/particle edits). Extend the hooks from "an event" to "the value": at the end of each writer's subtree update
  (actor animation job per actor, Havok node transform, controller update, projectile `Update3D`, camera), copy the transforms CS
  draws (placements, bone palettes) into a CS-owned buffer tagged with the update id. The capture then takes published buffers and
  never leases engine memory.
- Then the engine-read window shrinks to the structural part (the classification and cull reading children arrays), which already
  arrives as events and could be applied to CS's own mirror of the graph at the drain.
- Blockers: writers CS does not hook yet (inline local-transform stores, e.g. FlameProjectile's `UpdateImpl`; any SKSE plugin that
  writes `local` and calls `Update` itself, e.g. IK and physics mods; `NiAVObject::Update`'s ~240 callers). A catch-all is a
  per-update dirty walk of what changed, which is the cost the events were meant to avoid. SE/AE: the hook tables exist per
  runtime in SWF; each new site needs both.
- Risk: large; correctness rests on hook coverage. Parity can be checked against today's leased sampling (observe mode, as the sky
  and water ports did).

### 5.4 Let NPC scene writers span main-thread iterations (the user's goal; engine-side, high risk)

What has to change so the main thread can run update N+1's input, player and camera while NPC animation of update N is still
running:

- **Single-version transforms.** Game logic on the main thread reads NPC node transforms (detection, LOS raycasts against Havok
  bodies driven by bones, head tracking, VATS, dialogue camera). With the animation still running, those reads would see a
  half-updated skeleton. Options: double-buffer the bone and root transforms per actor (write into a back copy, swap at a sync
  point). The engine reads `world` at fixed offsets in hundreds of places, so the swap would have to copy, not flip pointers: a
  copy of every animated actor's bones per publish, comparable to CS's sampling cost.
- **Job stages and joins.** `WaitForFrameJobs` joins all stages every update. A main thread that skipped joining NPC animation
  would need the actor animation and Non render-safe AI lists moved to a separate cadence (every second update, or a budget), with
  their stage events signalled by CS at the matching points. The engine's own animation LOD (`ModifyAnimationUpdateData` AE 38054,
  `fMaxFrameCounterDifferenceToConsiderVisible`) already skips updates for some actors; it keys on `gFrameCounter`, which CS
  controls, so a "half rate for distant NPCs" policy is reachable without new engine hooks. [I]
- **The mask and the drain.** If the NPC jobs ran across a main-thread iteration, the main thread's bit would be set during their
  direct 3D work and the jobs would queue all of it to BSTaskPool; that is correct but moves load to the drain. Alternatively CS
  keeps the main bit clear outside the window and relies on its own fences, which breaks the vanilla guarantee for SKSE plugins
  that read the graph on the main thread.
- **Havok.** Animated cell objects and ragdolls write node transforms from rigid bodies (`FUN_140ea55a0`); Havok steps on its own
  jobs ("Havok sync", "Havok reset"); bodies follow bones for keyframed parts. Different cadences between the physics step and the
  bone update give foot sliding and ragdoll pops. See the physics map.
- **SKSE plugins.** Many read actor nodes on the main thread or in SKSE tasks (the drain): HUD markers, IK, look-at, physics
  (HDT-SMP hooks the bone update). They assume "after Main::Update's animation, before the next" consistency.
- CS's side is ready: snapshots, per-render previous transforms, skipped-update folding and `VisualDelta` interpolation already let
  the drawn pose advance at a different rate from the game's update; with 5.3 the render side could interpolate NPC poses between
  published updates.

### 5.5 CS owns culling fully

Already done for native (decisions 12, 13, 37): no engine cull runs; CS produces S6-S11. What is left: the room walk (+0x9BF) still
runs in `Main::Update` and feeds `PortalViews::Build`; the occluder reset before it. Both are main-thread, per update, cheap. Moving
them into CS's own capture would remove the last cull-shaped engine step from the update but gains little time. Blockers: the
shadow caster selection reads the walk's room arrays (`FUN_140e14300`), and game logic calls `IsRoomVisible` (answered by CS
already).

### 5.6 SE/AE differences seen

- Same structure on both: mask, setter, save-and-set, `ShouldUseTaskQueue`, the same jobs taking bits, the same paused-only inline
  drain in `Main::Update` (SE 35565 drains through SE 35914/35916/35912 under SE 38082). [V]
- Ghidra's AE program names some functions 0x20 bytes off their address-library entry (it decompiles the containing function);
  trust the ids (`ShouldUseTaskQueue` is AE 39033 at `0x1406d1ee0`). [V]
- Render-pass pool, return queue and scene graph upkeep checked on AE only; CS calls the SE twins (SE 100722, SE 74986). [V for CS's
  pairs, not decompiled on SE]

## 6. Open questions

1. Whether any IO-path or loader-thread attach into a live parent skips `ShouldUseTaskQueue` (e.g. `QueuedReference` finish ->
   `FUN_1402d1280` -> `AttachChild` into a category node). If one does, it runs inside CS's window from `Job_IO` ("render scene"
   stage). A hardware write watch on a category node's children array during a native run would answer it.
2. Measure how much of `WaitForFrameJobs` at 4 CPUs with 40 extra actors is actor animation (list 5), Non render-safe AI (list 9)
   and the drain, versus CS's sampling wait: the stall probe has per-job hops (`job_end`).
3. Who else takes the BSTaskPool token semaphore (`impl +0x28`)? No direct xref besides the drain.
4. Which CS native paths still call `GetRenderPasses`/`MakeRenderPass` (and so need the per-frame return)? CS calls the return in
   its game frame; a path on another thread (the render thread's Scaleform recorder) would use a different TLS pool index.
5. TLS `+0x9F4` (render-pass pool index): how threads are assigned to the two pools, and whether two threads can share one (the pop
   has no lock).
6. The 31-bit mask: how many threads ever take a bit in a long session with CS's threads (CS's threads do not call
   `ShouldUseTaskQueue` unless they run engine code).
7. SKSE `AddTask` placement in this build (believed: the BSTaskPool drain).

## Appendix A: raw notes

### A.1 Addresses and ids

| What | SE id | SE address | AE id | AE address |
|---|---|---|---|---|
| render-unsafe mask | 517486 | 0x142f3a2c0 | 404075 | 0x14319aec0 |
| bit counter | | 0x141df02b8 | | 0x142013ae0 |
| ShouldUseTaskQueue | 38079 | 0x14063f810 | 39033 | 0x1406d1ee0 |
| SetRenderUnsafe(bool) | 38080 | 0x14063f8d0 | 39034 | 0x1406d1f90 |
| SaveAndSetRenderUnsafe | 38082 | 0x14063f9a0 | 39036 | 0x1406d2060 |
| Restore | | | 39037 | 0x1406d2100 |
| JobsRunning(n) | | | | 0x1405fc020 |
| Job_Actor_animation | | | 39054 | 0x1406d2670 |
| Job_Cell_animations | 38111 | 0x140640300 | 39067 | 0x1406d29d0 |
| Job_Ragdoll_post_physics | | | 39068 | 0x1406d2aa0 |
| Job_IO | | 0x140640970 | 39084 | 0x1406d3060 |
| Job_Non_render_safe_AI | 38133 | 0x140640b20 | 39089 | 0x1406d3210 |
| Job_Post_process | 38136 | 0x140640db0 | 39092 | 0x1406d34b0 |
| Animated cell object update | | 0x140640fc0 | 39100 | 0x1406d3770 |
| BSTaskPool drain (Main) | | | 36588 | 0x1406479e0 |
| drain: take token / process / give | 35914 / 35916 / 35912 | 0x1405c1af0 / 0x1405c1be0 / 0x1405c1a90 | 36889 / 36891 / 36887 | 0x140654710 / 0x140654880 / 0x1406546b0 |
| BSTaskPool_HandleTask | | | 36991 | 0x140656f30 |
| BSTaskPool queue lock (owner tid) | | | 403767 | 0x1431993d8 |
| TaskQueueInterface singleton | 517228 | | 403759 | |
| Main::Update | 35565 | 0x1405b2ff0 | 36564 | 0x140645ea0 |
| Main::DrawFrame | 35556 | | 36555 | 0x140643c00 |
| Main::Draw | 35560 | | 36559 | 0x1406444b0 |
| WaitForFrameJobs | 34554 | | 35409 | 0x1405fc210 |
| StartFrameJobs | | | 35408 | 0x1405fc180 |
| NiNode vtable | 285992 | 0x141764d50 | 237098 | 0x1419ab150 |
| NiNode::AttachChild | | | 70289 | 0x140d1d100 |
| NiNode::DetachChild1 | | | 70292 | 0x140d1d360 |
| NiAVObject::Update | 68900 | 0x140c56b50 | 70251 | 0x140d1bf70 |
| NiNode::UpdateDownwardPass | | | 70301 | 0x140d1dad0 |
| NiNode::UpdateWorldBound | | | 70304 | 0x140d1df20 |
| NiAVObject::UpdateWorldData | | | 70539 | 0x140d27540 |
| gFrameCounter | 525008 | | 411489 | 0x14328cc6c |
| world scene graph upkeep | 74986 | 0x140d57ae0 | 76748 | 0x140e2f420 |
| BSShader::MakeRenderPass | | | 107497 | 0x1414e92a0 |
| BSRenderPass::ClearRenderPass | | | 107498 | 0x1414e93a0 |
| render-pass return | 100722 | | 107502 | 0x1414e9720 |
| render-pass pools / return queue | | | 415151+8 / 415154 | 0x14338cc70 / 0x14339ccb0 |
| scene-list processes | | | 415022 | 0x14338c8a0 |
| portal map RW lock | | | 411193 | 0x1432846c8 |
| particle manager lock | | | 411271 | 0x143284b90 |
| terrain manager spin lock | | | 402330 | 0x14315b8c8 |
| room walk / its setup | | | 13408 / 13409 | 0x1401a43c0 / 0x1401a4a00 |
| grid controller | 13148 | | 13288 | 0x14019b0b0 |
| Main::IsRoomVisible | 35608 | | 36618 | 0x140649f20 |
| BuildSceneLists | 35630 | | 36643 | 0x14064bc20 |
| CalculateAndDrawShadowCasterLights | 100414 | | 107132 | 0x1414cbb90 |
| BSCullingProcess::Process1 | 74804 | | 76553 | 0x140e28390 |
| BSMultiBoundNode::OnVisible | | | 76690 | 0x140e2d710 |
| animated-reference visibility test | 18972 | | 19384 | 0x1402cff60 |
| tree manager / its loop | | | 27093 / 27094 | 0x140437d40 / 0x140437e50 |
| terrain manager update | | | 31802 | 0x14050e430 |
| IO pump | | | 75705 | 0x140e014e0 |

### A.2 Main::Update call offsets (AE, disassembly)

`+0x3e 0x140cfd280`, `+0xc4 39034(1)`, `+0x29a 0x1405fc260`, `+0x29f 35408`, `+0x2a7 36581`, `+0x2d6 27093`, `+0x2e7 WaitForJobTask`,
`+0x2f3 44091`, `+0x50d 0x140647330`, `+0x533 SkyrimVM::ProcessRegisteredUpdates`, `+0x5c7 75705`, `+0x741 41391`, `+0x756/+0x75b
GarbageCollector (menu)`, `+0x7f6 36567`, `+0x825 13288`, `+0x82f/+0x839/+0x843 SetJobTaskEvent 1-3`, `+0x84f 15207`, `+0x859 event 4`,
`+0x87a 107121`, `+0x899 107127`, `+0x8b3 WaitForJobTask(0,1)`, `+0x8e6 41390`, `+0x8f2 44094`, `+0x8fe 13292`, `+0x951 13409`,
`+0x960 106380`, `+0x984/+0x9a2 SetFrustum`, `+0x9bf 13408`, `+0x9d0 19865`, `+0x9dc 93519`, `+0xa97 36555 DrawFrame`, `+0xaa8
UpdateTimeManager`, `+0xaad 35409 WaitForFrameJobs`, `+0xb7e 39036`, `+0xb84 0x14033fa30`, `+0xb90 36889`, `+0xb9c 36891`, `+0xba8
36887`, `+0xbb2 39037`.

### A.3 Decompile excerpts kept for reference

`Job_Non_render_safe_AI` (AE 39089), shape:

```c
saveA = SaveAndSet();            // outer
saveB = SaveAndSet();            // inner
list9 = GetJobListByIndex(9);
SetJobTaskEvent(0x13);
ProcessLists_SetFlag(1); ProcessLists_Queue(list9); Begin(list9); Finish(list9); Clear(list9);
FUN_140771a50(ProcessLists, delta);
FUN_1407394b0(Player);           // AE 40522: the player's third-person 3D
FUN_14070e250(Player->+0xF8);
ProcessLists_SetFlag(0);
SetJobTaskEvent(0x17);
SetRenderUnsafe(saveB);
Main_PostAIJobUpdate(Main);
SetJobTaskEvent(0x14);
SetRenderUnsafe(saveA);
```

`Job_Actor_animation` (AE 39054): save-and-set, job list 5 (`ProcessLists` AE `0x1407709c0` queues the actors), Begin/Finish/Clear,
`SetJobTaskEvent(7)`, restore.

`Job_Post_process` (AE 39092) tail: save-and-set, `Main_DrainTaskPool` (AE 36588), restore, `SkyrimVM` AE `0x1409c0bd0`, Papyrus job list
1, `SetJobTaskEvent(0x16)`.

### A.4 Method

- Ghidra endpoints used: `decompile_function`, `disassemble_function`, `get_xrefs_to`, `get_function_xrefs?name=`,
  `get_function_by_address`, `read_memory` (vtable slots). `MSYS_NO_PATHCONV=1` in Git Bash; pass `program=` every call.
- Ids from the address-library bins in `BethesdaGhidraScripts/addresslibrary/sse` (scratchpad helper `sg/sgids.py`).
- No measurements were run for this map.
