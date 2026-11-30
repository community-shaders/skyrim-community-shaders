# CS's reads of live engine state: the inventory (Stage A)

Lead `re-readwindow`, 2026-11-29, branch `re/readwindow` (org_integration d1c48b7c6). Skyrim SE 1.5.97 and AE 1.6.1170.
Ids are Address Library ids, written SE / AE. Addresses are AE unless marked SE. Marks: **[V-code]** read in CS's code,
**[V-ghidra]** read in Ghidra this round, **[V-meas]** measured from run data, **[V-doc]** verified by an earlier lead (cited),
**[I]** inferred.

> **CS's side has changed since this map.** It describes CS at org_integration d1c48b7c6. Stage A replaced the engine-read
> window, its leases, `WindowWriters` and the close's wait with one copy group per update that starts at the render-safe
> barrier and whose end signals stages 5-9 (`Snapshot::CopyGroup`, [../plans/rw-stagea.md](../plans/rw-stagea.md), decision
> 295). The post-render list's Sky, Shared particles and Update grass jobs run on the main thread at the frame-job wait
> ([../plans/rw-b2.md](../plans/rw-b2.md)), and the simulation lane splits Main::Update into passes
> ([../plans/rw-b5.md](../plans/rw-b5.md)). The engine's side is unchanged.

The plan that uses this inventory is [../plans/read-window-elimination.md](../plans/read-window-elimination.md). The engine's
side of each subsystem is in the maps beside this file ([README.md](README.md)).

## 1. The window as it is today

`DCLF::EngineReadWindow` (`src/Features/DrawcallLimitFix/Core/Engine/EngineReadWindow.{h,cpp}`) [V-code]:

- One atomic word: an open bit, a writer-suspension count and the leases in flight.
- **Open**: `FrameDriver::GameFrameStart` (`Core/Render/FrameDriver.cpp:445`), on the main thread, inside Main::Update's call of
  Main::DrawFrame (SE 35565 +0x5D2 / AE 36564 +0xA97), after the snapshot capture.
- **Close** (main thread): routed updates right after `RenderThread::GameFrame` (`Snapshot/Publication.cpp:488`), unrouted
  updates after the DrawFrame calls (`:459`), and again in `EndUpdate` (`:530`). Guest closes at its Present
  (`FrameDriver::EndFrame`, `CloseAtPresent`). Close first waits for the window's frame values sampling job
  (`WaitWindowSampling`, decision 292), then clears the open bit, then spins until the leases in flight are released.
- **Lease**: a worker takes one per item or chunk. A refused lease means "the window closed": the item is skipped and owed to
  the next window.
- **Suspend / Resume**: an engine writer that runs inside the window refuses new leases and drains those in flight.
  `WindowWriters` (`Core/Engine/WindowWriters.cpp`) does this around two engine jobs, after first waiting for the sampling.
- **Counters**: the `[DCLF] engine-read window:` line (`Diagnostics/Reports/EngineLines.cpp`). In `rpa-fix-u4` (4 CPUs,
  uncapped, /O2) 93-100% of closes waited for the sampling, about 0.8-0.9 ms each on average (for example 630 waits,
  521 ms in all, max 10.5 ms), and 1-4 leases a second were still refused [V-meas, `CommunityShaders.log` of
  `1129-132209-...-rpa-fix-u4`]. The refusal rates per taker are rel-windowlease's measurement (per-user lease counters, commit 2666b23f8 on `rel/windowlease`); see `plans/rel-windowlease.md` in its worktree when it lands.

What the window promises: between Open and Close the engine only reads its scene graph, so workers may read it too. Section 4
shows the promise does not hold at Open.

## 2. Inventory: worker reads under leases

Every lease taker, from `grep EngineReadWindow::Lease` [V-code]. "Why live" says why the reader uses engine memory rather
than a copy CS already has.

| # | Taker (file) | Engine data read | Thread, kicked from | On refusal | Why live today |
|---|---|---|---|---|---|
| L1 | FrameValues sampling: placements (`Core/Gpu/FrameValues.cpp` `SampleChunk`, :1845) | `NiAVObject::world` of every due mover, the root row inputs | scheduler workers (`ParallelFor`), kicked by `KickSample` (`FrameDriver.cpp:572`) on the game half | the chunk is refused whole and owed to the next window | the rows are sampled only when an object moved, and the engine's world transforms are the only copy |
| L2 | FrameValues sampling: skin palettes (`SamplePalette`, :2075; `Core/Engine/SkinPalettes.h`) | runs the **engine's palette update** (`kUpdateSkinInstance`, AE 0x140e4ff90) under the skin's critical section, then reads `boneMatrices` / `prevBoneMatrices`; the update reads every bone's `world` | same job | same | the palette exists only after the engine's update runs; native draws no engine draw, so CS runs it. This is a write into engine memory (frameID, the two palettes), not only a read |
| L3 | FrameValues sampling: shading rows (`SampleShadingRows`, :2181) | shader property fields per pass (material, emittance, alpha, texture transforms) | same job | the item is owed | properties change in place (controllers, Papyrus) |
| L4 | FrameValues sampling: root rows (`SampleRoots`, :2075 area) | root node world transforms for dependents | same job | root refused, owed | as L1 |
| L5 | FrameValues keys (`KeyMover`, `KeyRoot`, `MarkDue`, :1100-1404) | walks a geometry's parents to find its move keys (owner reference, Havok nodes) | same job | the mover stays unkeyed, retried next window | parent chains change on attach/detach |
| L6 | Fade seeds (`Features/Fades/FadeSeeds.cpp:129`) | `FadeState::StaticOf` of a fade root (fade node fields) | a frame values pool, same job | the rest wait in order | fade node fields are engine state |
| L7 | Fade root bounds (`Features/Fades/FadeRootBounds.cpp:78`) | `worldBound` of every fade root | a frame values pool, `ParallelFor` | the chunk keeps last frame's rows | bounds follow world transforms |
| L8 | Frame-start captures (`Core/Scene/FrameView/FrameRequests.cpp:219`) | category node children, subtree pins (geometry, shader, alpha, layer properties), fade node answers | Preparation arena, dispatched by `ServeFrameRequests` on the game half | stops; the rest wait for the next window | the coordinator's mirror is built from these walks |
| L9 | Primary cull plans (`Core/Handoff/PrimaryCull.cpp:639`) | an entry's subtree walk (`PlanEntry`) | Preparation arena, `KickPlans` | the entry is re-queued | the cut's members come from the live subtree |
| L10 | Coordinator sun and light entries (`Core/Scene/Coordinator/Classification.cpp:314`, `:602`) | a geometry's parent chain to its sun entry and light root | DCLF's scene lane (`ScenePump`, `sceneWork`) | **ignored**: the lease is taken, but the walk runs whether or not it was granted (defect D1) | a "live walk" for geometry the mirror does not cover yet |
| L11 | Local light cull filter (`Features/Shadows/Local/LocalLightCull.cpp:353`, `:367`) | children of the category nodes that hold excluded entries | a pool task from `UpdateFilter` | the build is dropped and redone | the filter is the live category content |
| L12 | Cull counters, diagnostic (`Diagnostics/Draws/CullCounters.cpp:55`) | `worldBound` of tested geometry | its pass | counted as a miss | diagnostic only |

Scene-lane reads without their own lease call `EngineReadWindow::Touch` (`SceneCapture.cpp` captures, `LodSegments.h`); a
scene-work thread that holds no lease counts a defect ("scene work engine accesses without a lease", 0 in the runs read)
[V-code, V-meas].

## 3. Inventory: game-thread reads at the capture and the game half

These take no lease: the main thread is the engine's own thread. They still read state that engine jobs write at the same
moment (section 4) [V-code].

| # | Reader | Where | Engine data | Notes |
|---|---|---|---|---|
| G1 | Snapshot capture (`Snapshot::Build`, every `RegisterCapture`) | `MainUpdate_DrawFrame`, before routing | cameras, menus, sky, weather, feature blocks | `CS_ENGINE_READ(..., CapturePoint, ...)` sites; the detector counts them |
| G2 | `SideEffects::AfterCapture` | same | decal queue, actor pre-cull, CS's own engine writes | writes too (decision 215) |
| G3 | DCLF game half (`FrameDriver::GameFrameStart`) | `RenderThread::GameFrame` -> `PrepareRouted` | scene tables (`view.BeginFrame`), claims, frame requests, material requests, `FrameGlobals` (`SamplePipelineFrame`, `SampleVanillaFrame`), shading field captures, first-person root views (`TakeRootViews`: "before Main::Draw moves the skeleton into its root's space") | the window opens at the start of it |
| G4 | Shadow caster selection, `LightSet::CaptureSet`, Light Limit Fix's `CaptureLights` | `PrepareRouted` | shadow lights, portals, point lights | decisions 204, 211, 227 |
| G5 | `ProduceUi`, the save screenshot request, scene graph upkeep (SE 74986 / AE 76748) | after the UI job wait in `GameFrame` | Scaleform movies, the world root | upkeep is an engine call |

## 4. Engine writers inside the window

### 4.1 Known and handled

- **Cell animations** (SE 38111 / AE 39067) and **Animated cell object update** (SE 38143 / AE 39100): `WindowWriters` makes
  them wait for the sampling and suspends the window around them [V-code]. In native both start only after CS signals stage
  events 5 and 7 in `AfterRenderHalf`, after Close, so their suspension costs nothing there [V-ghidra: their lists' gates,
  section 5; V-meas: "0 waited" in `rpa-fix-u4`'s window lines]. In guest they run inside the window (stage 5 is set by the
  engine's shadow pass inside Main::Draw).
- **Loader attaches**: `SceneTracker` counts in-world attaches and detaches inside the window (`windowEditsRender`,
  `windowEditsOther`, `Core/Engine/Capture/SceneTracker.cpp:405`) [V-code]. Loader threads load parentless subtrees; the
  in-world attach runs in the IO job (SE 38128 / AE 39084), which is in list 4 after the shadow-culling wait, so after Close in
  native [V-ghidra, I for "every attach"].

### 4.2 Not handled: the engine's lists 3 and 4 still run when the window opens

The main thread reaches Main::DrawFrame before the engine's "Main prepare render" list (actor movement and animation) has
finished. Main::Update joins only list 1 before the draw (section 5). CS's routed game frame waits for the UI job (job
event 2, which list 4 sets) only after `PrepareRouted`, that is after the window opened and the sampling job was kicked
(`RenderGraph/Engine/Native/RenderThread.cpp:280-297`) [V-code, V-ghidra].

Measured from the stall probe's hop logs (`stall-hops.csv`: `capture`, `sample_in`, and `job_end` per timed frame job; script
in the scratchpad, `overlap.py`). Per update, the share of updates in which a job ended after CS's capture, and after the
window's sampling job had started [V-meas]:

| Job (list) | 4 CPUs uncapped (`rpa-fix-u4`, 7,515 updates): after capture / after sample start | 4 CPUs cap 60 (`rpa-fix-c4`, 7,517) | 16 CPUs uncapped (`rpa-fix-u16`, 7,513) |
|---|---|---|---|
| Player animation (3) | 99.0% / 0.6% | 98.7% / 1.5% | 98.4% / 0.0% |
| Actor animation (3) | 99.4% / 2.2% | 99.3% / 2.5% | 99.2% / 0.0% |
| Ragdoll animation (3) | 99.4% / 2.5% | 99.4% / 2.6% | 99.3% / 0.0% |
| Actor movement (3) | 97.8% / 0.5% | 88.9% / 1.4% | 95.7% / 0.0% |
| Combat and magic (3) | 99.4% / 4.0% | 99.4% / 4.0% | 99.4% / 0.0% |
| UI (4) | 99.4% / 13.9% | 99.4% / 11.7% | 99.5% / 0.1% |
| Process lists (4) | 99.4% / 8.8% | 99.4% / 8.0% | 99.5% / 0.0% |

So:

- CS's snapshot capture runs before the engine's animation jobs end in about 99% of updates, in every set. The capture reads
  the previous update's poses for whatever it reads of actors' 3D, and anything list 3 or 4 writes races it.
- At 4 CPUs, the window's sampling job starts before actor animation has finished in 2-3% of updates. The palettes are not
  torn by it: the animation job writes bone **local** transforms only, and NPC bone **world** transforms are propagated later,
  in list 4's Cell animations (the Dynamic category node's selective downward pass), the player's in list 6's Non render-safe AI
  (animation.md F6) [V-doc, map-animation]. Both run after Close in native, so the sampling reads the previous update's world
  pose, consistently. What the animation job does write beside the window is structural: per actor it runs pending biped and
  armour 3D attaches with an `Update` (`FUN_1402f75f0`, animation.md F4) [V-doc]. Those race the window's structure walks
  (L5, L8-L11), not the palettes. Process lists (8-9%) and UI (12-14%) run beside the sampling too; what they write of the scene
  graph is not mapped [I]. At 16 CPUs the overlap is 0%.
- The pose watch's "game pose changed" count at the capture (rel-playeranim section 3) is consistent with this: it counts the
  previous update's pose changing every update.

Vanilla has the same overlap. In d3d11 (`rpa-d3d11-a4`, 970 updates) Main::DrawFrame starts before actor animation ends in 99%
of updates (p50 0.2 ms before its end); in guest (`rpa-guest-a4`, 4,354) DCLF's sampling starts before actor animation ends
in 97.6% [V-meas]. Main::DrawFrame renders the world (`FUN_140644360`) before its own `WaitForJobTask(0, 2)` (AE 0x140643f43)
[V-ghidra]. Whether vanilla's draw reads a bone before its writer is done depends on how long Renderer::Begin, decals and the
shadow pass take before the first skinned draw. The engine relies on timing here, not on a sync point [I].

### 4.3 Defects found while taking the inventory

- **D1.** `Coordinator::ResolveSunEntry` and `LightEntryOf` take a lease but walk the live parent chain whether or not it was
  granted (`Classification.cpp:314-315`, `:602-604`) [V-code]. A refused lease there reads engine memory beside the engine's
  writers, uncounted. Fix: skip the walk and leave the entry unresolved on refusal (as the mirror path does), or move the walk
  under the frame-start captures.
- **D2.** The window opens before the engine's list 3 has finished (4.2). The window's own premise ("the engine only reads its
  scene graph from here") is false at Open in 2-14% of updates at 4 CPUs, depending on the job. The exposed reads are the
  structure walks beside the animation job's equipment attaches; the poses themselves are safe (4.2).

## 5. The engine's update order: who writes what, when

### 5.1 Main::Update's waits and signals (SE 35565 / AE 36564)

[V-ghidra, both runtimes; offsets are from the function's start.]

| SE | AE | What |
|---|---|---|
| +0x286 | +0x29F | `StartFrameJobs` (SE 34553 / AE 35408; SE 34555 at +0x281 is the list clear): the serving thread starts the seven lists |
| | +0x2A7 | Main::UpdatePlayer (SE 35578 / AE 36581): `PlayerCharacter::Update`, the camera; sets main event 2 (AE 0x140733d99) |
| +0x2CC | +0x2E7 | `WaitForJobTask(0, 0x18)`: job event 0x18, set by "TES animation" (list 1) |
| +0x485..+0x4AF | +0x82F..+0x859 | `SetJobTaskEvent(1..4)` on the main thread's stage set: lists 1-3 may end |
| +0x509 | +0x8B3 | `WaitForJobTask(0, 1)`: job event 1, set by list 1's end (`Job_JobListEnd`, SE 38091 / AE 39046) |
| | +0x8E6..+0x9BF | late updates, the scene cull with the world camera (CS's portal walk runs here) |
| +0x5D2 | +0xA97 | Main::DrawFrame (SE 35556 / AE 36555): CS's capture, game frame, window, publish, pace |
| +0x5E8 | +0xAAD | `WaitForFrameJobs` (SE 34554 / AE 35409): joins all seven lists |

`SetJobTaskEvent(n)` (SE 68165 / AE 69514) sets event n of the calling thread's stage set (the main thread's set is "1", job
threads' is "0"); `WaitForJobTask(set, n)` (SE 68167 / AE 69516) waits on it. The events are manual reset and reset at the
update's start [V-ghidra; V-doc snap1-sidefx].

### 5.2 The seven serving lists and their gates

The serving thread runs the lists in order: each list's jobs, then the next list. A list's last entry waits for a main-thread
event, so the main thread paces the lists [V-ghidra: `JobListEnd` bodies; V-doc sched-plan 1.2]. Full job-by-job SE/AE ids
are in [main-loop.md](main-loop.md) and [animation.md](animation.md).

| List | Starts after | Ends at (waits for) | Writers of scene state in it |
|---|---|---|---|
| 1 Main update cells | StartFrameJobs | main event 1 (+0x82F) | TES animation (SE 38090 / AE 39045), Partial Terrain Manager Update (SE 38145 / AE 39102: LOD attaches) |
| 2 Main update player | list 1 | main event 3; "Wait Player Update 1" waits job 3 and main 2 | Actor update (SE 38094 / AE 39050) |
| 3 Main prepare render | list 2 | main event 4 (+0x859) | Actor movement (SE 38097 / AE 39053), **Player animation** (SE 38099 / AE 39055), **Actor animation** (SE 38098 / AE 39054, sets job 7), **Ragdoll animation** (SE 38108 / AE 39064, sets job 9), VM update, Combat and magic |
| 4 Main render scene | list 3 | main event 6 (8 in menu mode) | UI (SE 38088 / AE 39042, sets job 2), **Process lists** (SE 38113 / AE 39069) and low list helpers; then "Wait For Shadow Culling" (main 5); then **Cell animations**, **Ragdoll post physics**, IO (attaches) |
| 5 Main render 1st person | main 6 | main event 7 | Ref movement, Havok reset (SE 38129 / AE 39085), Post swap, Particles |
| 6 Main render end | main 7 | main events 8, 9 | **Non render-safe AI** (SE 38133 / AE 39089: the player's third-person 3D update, AE 40522, which waits main 7 before the first-person update), **Animated cell object update** (Havok to node transforms), Post process (Papyrus), Poll controls |
| 7 Main post render | list 6 | the end | **Face morphing**, Sky, Shared particles, Update grass |

Main events 5-9 come from the engine's render half: 5 after the shadow cull (`NiCamera::CalculateAndDrawShadowCasterLights`),
6 after RenderWorld, 7 after the first-person view, 8 after DrawInterface, 9 after Renderer::Unlock [V-ghidra; V-doc
render-side-effects S1]. In native CS signals 5-9 itself in `AfterRenderHalf`, right after Close.

### 5.3 What that means for a copy point

- The engine's "render-safe" design is a pipeline. Lists 1-4 run beside the main thread's update and the render; lists 5-7
  hold every writer the engine considers unsafe beside the render (Havok's swap, the player's 3D update, the animated objects'
  node transforms, face morphing) until the render's stage events. The cooperative "3D-work mask" that defers structural edits
  is mapped in [animation.md](animation.md) F3.
- So a draw of update N reads: list 3's poses of update N if the job finished in time (else part of N-1), list 6's node
  transforms of update N-1 (the player's root, Havok-driven objects), and list 7's face morphs of N-1.
- **The only point in an update where no engine job writes scene state** is after `WaitForFrameJobs` (+0xAAD) and before the
  next update's `StartFrameJobs` (+0x29F), minus the main thread's own work there (Papyrus task queues, BSTaskPool drain,
  `PlayerCharacter` vfunc 0x5D0) [V-ghidra for the order; I for "no writer": other threads (loaders, Havok's own workers,
  SKSE plugins) are not bound by the lists].
- The point where "this update's" state is complete is the same point: after list 7. A copy taken there pairs exactly with
  the update's camera only if the camera is also taken there; today the camera is taken at the capture (+0xA97), and the
  engine's own draw pairs this update's camera with last update's list 6 transforms (rel-judder, decision 280).
