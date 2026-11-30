# Eliminating the engine-read window

Lead `re-readwindow`, 2026-11-29, branch `re/readwindow` (org_integration d1c48b7c6), worktree
`org-port-worktrees/re-readwindow`. Research and planning; no code change.

Status (2026-11-30): A1 done (rel-windowlease.md, decision 294); A2-A4 done (rw-stagea.md, decision 295); A5 measured and not
built, the group shortened instead (rw-a5.md, 296); B2 (rw-b2.md, 297), B3 observe mode (rw-b3.md, 298; its collect mode was
removed in the cleanup round, cleanup-core.md), B4's design and lockstep slice (rw-b4.md, 300) and B5's multiplexed lane
(rw-b5.md, 303) are in. The plan text below is as written; the notes named here record where the build departed from it. Skyrim SE 1.5.97 and AE 1.6.1170. Ids are Address
Library ids, written SE / AE.

Evidence lives in the engine threading maps ([../engine-threading/README.md](../engine-threading/README.md)). Stage A's
inventory and measurements are in [cs-engine-reads.md](../engine-threading/cs-engine-reads.md); Stage B's per-subsystem maps
were written by five mappers beside it. Marks: **[V]** verified (code, Ghidra or measurement, cited), **[I]** inferred.

The user's request: fix the read-lock issue more deterministically, first for CS's own tasks (Stage A), then for the rest of
the engine (Stage B). Stage B's goal, from the user: remove the engine's "non-render-safe" restriction completely, so the main
thread's update rate (and so input) no longer depends on the engine's other updates. For example, today many animating NPCs
lower the main thread's update rate.

## Summary

- **The window is a race by design.** Leases are refused when a chunk starts after Close; decision 292 fixed that for the
  sampling job by making Close wait (0.3-1.2 ms an update on the main thread), and eleven other takers still drop work. The window
  also opens too early: the engine's list 3 (movement, animation) and the head of list 4 (UI, Process lists) are still running
  at Open in 2-14% of updates at 4 CPUs (measured). Poses are safe (the animation job writes bone locals; world transforms come
  later), but the animation job's equipment attaches run beside DCLF's structure walks. One taker ignores its lease (D1).
- **Stage A** (about 3-4 weeks): read engine state only in a **copy group** that starts at a render-safe barrier CS's
  scheduler can see (list 3 and list 4's pre-shadow jobs done) and whose end releases the engine's later writers (stage
  events 5-9, the frame counter, the mask clear, S7). Nothing is refused, so leases, refusals, owed items, Close's wait,
  `WindowWriters` and `Suspend` all go. The main thread stops waiting for CS's copy.
- **Stage B**: in native the engine's render-safety rule is already off the render side; what ties the main thread to NPC work
  is the one-step contract (the joins W3 and W6). The path to the user's goal: measure the crowd (B1), shrink the joins (B2),
  writers publish their values (B3), versioned NPC poses for main-thread readers (B4), then a **simulation lane**: a fixed-rate
  NPC tick (animation, movement, Havok, world pass) with a sync point for the task pool, SKSE tasks and Papyrus, and the
  player's update in a main iteration at its own rate (B5). Mods that hook actor update, animation or physics are the main
  blocker; a lockstep compatibility mode, a published sync-point message and per-NPC lockstep for interacting NPCs mitigate it.
- **First step:** A1 (the D1 fix, hours) with A2 (the barrier, 2-3 days). A2 is a measurement as much as a fix: once the
  barrier exists, the overlap script shows the window no longer opens beside the engine's writers.

## 1. The problem

### 1.1 What the window is

DCLF reads engine memory on worker threads: placements, skin palettes, shading rows, fade state, scene structure. It may only
do that while the engine is not writing. `EngineReadWindow` marks that time: it opens at DCLF's game half and closes before the
engine's next writers start. A worker takes a **lease** per item or chunk. If the window has closed, the lease is **refused**
and the item is owed to the next window. Two engine jobs that write inside the window **suspend** it. **Close** waits for the
window's sampling job (decision 292), then for leases in flight. Details: cs-engine-reads.md section 1 [V].

### 1.2 Why it is nondeterministic

1. **Refusal is a race.** Whether an item is sampled in this update depends on whether its chunk started before the main
   thread reached Close. Decision 292 removed the race for the sampling job by making Close wait; the other eleven lease takers
   still skip work when they lose (cs-engine-reads.md table L1-L12).
2. **The window opens too early.** The window's premise is "the engine only reads from here". It does not hold at Open: the
   engine's list 3 (actor movement and animation) and the first part of list 4 (UI, Process lists) are still running when CS's
   capture runs in about 99% of updates. At 4 CPUs the sampling job starts before actor animation ends in 2-3% of updates, and
   before Process lists ends in 8-9% [V, measured from the rpa-fix runs' stall-hops.csv; cs-engine-reads.md 4.2]. The poses are
   safe (the animation job writes bone locals; the world pass that palettes read runs after Close, animation.md F6), but the
   animation job's equipment attaches run beside DCLF's structure walks.
3. **Close's wait is on the main thread.** It costs 0.3-1.2 ms per update on average at 4 CPUs, and 10-15% of the uncapped
   update rate standing still (rel-playeranim.md section 6) [V].
4. **The engine relies on timing too.** Vanilla Main::DrawFrame starts rendering before actor animation ends in 99% of updates
   (d3d11 run, cs-engine-reads.md 4.2) [V]. The engine's "render-safe" split is a pipeline of job lists gated by stage events,
   not a lock; lists 3 and 4 overlap the render by design.
5. **A taker ignores its lease.** `Coordinator::ResolveSunEntry` and `LightEntryOf` walk live memory even when refused (defect
   D1) [V].

### 1.3 The engine's order, in one paragraph

Main::Update starts the serving thread's seven lists, runs the player update, sets main stage events 1-4, waits only for list 1,
runs the scene cull, then calls Main::DrawFrame (CS's capture, game frame, window, publish and pacing), then joins all seven lists
at `WaitForFrameJobs`. Lists 1-4 run beside the main thread and the render; list 4 stops at "Wait For Shadow Culling" (main
event 5). Lists 5-7 hold the writers the engine thinks unsafe beside the render (Havok's swap, particles, the player's
third-person 3D update in "Non render-safe AI", the animated objects' node transforms, face morphing, sky, grass) and start
only after the render's stage events 6-9. In native CS signals 5-9 right after Close. Full table with SE/AE ids:
cs-engine-reads.md section 5 [V].

## 2. Stage A: no read window for CS's tasks

### 2.1 The target

One defined copy point per update. Every CS read of engine state happens inside one **copy group** of jobs that starts when the
engine's writers that run beside the render are done, and ends before the engine's next writers start. Nothing in the group can
be refused, so nothing is owed to a later update. The main thread does not wait for the group: the engine's later writers do,
because the group's completion is what releases them. Then:

- the lease API, refusals and owed items are deleted;
- `Close`'s wait (decision 292) is deleted;
- `WindowWriters` (three engine call patches) and `Suspend` are deleted;
- the window's start is a join, not "whenever the game half runs".

### 2.2 Options considered

| Option | What | Verdict |
|---|---|---|
| O1. Keep the window, tune the race (start the sampling sooner, priorities) | rel-windowlease's direction | Reduces refusals; cannot make them impossible. Keeps D2. Good interim, not the end state. |
| O2. Copy on the main thread inside the window | the main thread runs every read itself | Deterministic, but moves 1-3 ms of parallel work onto the main thread's critical path. Rejected. |
| O3. **A copy group between two engine joins** | start at "list 3 and list 4's pre-shadow jobs done" (CS's scheduler runs those lists and can tell), release stage events 5-9 at the group's end | Deterministic by construction. No main-thread wait. Recommended. |
| O4. Copy after `WaitForFrameJobs`, when every list is done | the only point where no engine job writes | Gives a later state than the engine draws: the player's root and Havok-driven nodes move in list 6, after the camera is built, so the body would lead its camera by one update unless the camera moves too (decision 280). Keep as the Stage B end point, not Stage A's. |
| O5. Push at the producers (hook each actor's pose write, Havok's node write) | copies taken where the engine writes | Exact per writer, but every producer needs a hook, and plugins that write bones later (physics plugins) would be missed. Use only where a producer is cheap and alone (Stage A step 5, optional). |
| O6. Copy-on-write or double-buffered engine transforms | the engine writes into a back copy | That is Stage B; it needs every engine writer redirected. |

### 2.3 Steps

Each step says what it removes, its cost, the test that proves it, and its effort and risk.

**A1. Fix D1: the refused live walks.** In `Classification.cpp` skip the live walk when the lease is refused and leave the entry
unresolved, as the mirror path does; count it. Removes one silent unleased read. Cost: none. Test: a new count in the window line
stays the only change; `native-vulkan+quick`, `native-tour`. Effort: hours. Risk: low (an unresolved entry is retried today on
the next walk). Owner: whoever owns the lease code now (rel-windowlease or a small fix).

**A2. The render-safe barrier.** `Scheduling::EngineJobs` already runs every entry of Skyrim's lists on CS's host threads and
checks each round against the engine's bookkeeping (decision 290). Add one event per update: "list 3 done, and every entry of
list 4 before the Shadow Culling sync done, except Wait For Shadow Culling itself". The entries are UI (SE 38088 / AE 39042),
Quest for events (SE 38104 / AE 39060), Process lists (SE 38113 / AE 39069), the three low list helpers (SE 38114 / AE 39070)
and Script clear (SE 38126 / AE 39082). Menu-mode frames, where list 4 ends at event 8, need the same rule. The event fires on
the host thread that finishes the last of them.

- Removes: D2, the window opening while the engine writes.
- Cost: an atomic count per entry; the entries are already hooked. Measured timing: the barrier would fire 1.05 ms (p50) /
  1.86 ms (p90) after the capture at 4 CPUs uncapped, 0.50 / 0.64 ms at 16 CPUs; today's sampling starts at 1.47 / 2.00 and
  1.11 / 1.43 ms. So a sampling job kicked from the barrier on the finishing thread would usually start no later than today, as long as the
  game half's inputs are ready by then [V for the timings, `barrier.py` over the rpa-fix runs' hops; I for the start, which also
  needs the inputs].
- Test: the overlap script (cs-engine-reads.md 4.2) reports 0 updates in which a list 3 or pre-shadow list 4 job ends after
  the copy group starts, in `sched-census` at 4 and 16 CPUs, capped and uncapped.
- Effort: 2-3 days (EngineJobs, a stall-probe hop for the barrier). Risk: low; a missed entry shows as a barrier that never
  fires, which is fatal and caught at once. SE and AE share the table layout (verified, both programs).

**A3. The copy group.** At the barrier, kick the window's jobs as one group: the frame values sampling (placements, palettes,
shading, roots, keys, the fade pools), the frame-start captures, the primary cull plans and the light cull filter. The main
thread's game half still builds their inputs and kicks nothing that reads the engine; it hands the inputs to the group, which
starts when both the inputs and the barrier are there. The game half's own engine reads that touch actor 3D move into the group:
first-person root views (`TakeRootViews`), and any capture-point read of actor or scene graph state (audit the detector's
CapturePoint table by category first).

- Removes: leases and refusals (every item runs in its update), owed items and their retries, the "unleased" counters.
- Cost: no new copies: the group writes the same rows the sampling writes today. CPU is the same work. The main thread does not
  wait for the group (A4).
- Test: `CS_POSE_WATCH=1` with the stall probe: the player's and the nearest NPC's palettes sampled in every update of
  `pose-watch` and `sched-census` at 4 and 16 CPUs (already 100% after decision 292; it must stay there with no main-thread wait);
  the window line's refusals at 0 through the suite before the lease code is deleted; frame audit and reference shots unchanged.
- Effort: 1-2 weeks (each taker becomes a group member; FrameRequests and PrimaryCull already dispatch to the Preparation arena).
  Risk: medium. Ordering: the group must keep the frame values chain's order (sampling before the render's upload).

**A4. The group releases the engine.** Stage events 5-9 of the main thread's set are signalled when the group completes,
instead of by `SideEffects::AfterRenderHalf` on the main thread after Close. The main thread goes on to publish and pace. The
engine's list 4 tail and lists 5-7 start when the group is done, which is when they start today (Close waits for it), but now
nobody else waits. Guest uses the same rule: CS's detour of `SetJobTaskEvent` (`SideEffects.cpp:145`) holds the engine's own
stage 5 until the group is done, which replaces `WindowWriters`.

- Removes: Close's main-thread wait, `WindowWriters` and `Suspend`.
- Cost: none on the main thread. The update's end (`WaitForFrameJobs`) may wait longer when the group is the long pole, which at
  a 60 cap sits inside the pace wait's slack. Expected to give back decision 292's uncapped loss (10-15% standing).
- Care: `SetJobTaskEvent` sets the calling thread's stage set (TLS index), so the group must set the main set's event handle
  directly (`BSThreadStagesManager +8`, set 1) [V, AE 0x140cfd370 decompiled]. Unrouted updates and the cadence's dropped updates
  follow the same rule. The parks and the loading screen path signal nothing new.
- Test: census runs uncapped at 4 and 16 CPUs: updates per second back to `dir-p6m` levels (206 / 183 / 231 at 4 CPUs) with the
  pose watch still at 100%; job counting matches every round (decision 286); `stall-walk`, `cadence-drop-cells`,
  `first-person-switch`, menu configs (menu frames end list 4 at event 8).
- Effort: 3-5 days. Risk: medium; a stage set twice is harmless (manual-reset events), a stage never set hangs the update at
  `WaitForFrameJobs`, so the group must signal on every path, including failure (like the upload's timeline signal).
- **The other side effects move with the stages.** `SideEffects::AfterRenderHalf` (`Snapshot/SideEffects.cpp:603`) does more
  than signal [V-code]. Each item must come after the group, so each moves into the group's completion, in today's order:
  - S7 `WriteAnimatedVisibility`: sets `kAccumulated` on animated roots and steps their fades (`StepFade`). The group's fade
    seeds read those fade nodes, so this write after the group is required. It uses atomic flag writes and may run on the
    finishing thread.
  - S4, the main thread's render-unsafe bit: the engine's helper (SE 38080 / AE 39034) clears the calling thread's bit, so the
    group clears the main thread's bit by value (read once from the main thread's TLS +0x688, animation.md F3) with the same
    atomic AND. Until then job threads keep queueing structural edits, which is the safe direction.
  - S2, the frame counter: the palette update's frame stamp compares against it, so an increment inside the group would let a
    second palette update of a shared skin run again and copy current to previous (broken motion vectors) [I from the update's
    logic, skyrim-engine-notes "Skinning"]. It moves after the group.
  - S1, stage events 5-9.
  - The current camera write (SE 527667 / AE 414580) stays on the main thread; nothing in the group reads it [I].
  The main thread's later engine work in the update must not run beside the group either: DCLF's `UpdateEnd`
  (`LatePoses::CheckAtPresent`) and the test steps (`Testing::OnGamePresent`, which can run console commands such as `coc`).
  They move to the update's end after `WaitForFrameJobs` (the MainTick hook), which the group always precedes.

**A5 (optional). Producer-side palettes.** Compute an actor's palettes at the end of its animation job (`RunOneActorAnimationUpdateJob`,
animation.md F4) on the job's own thread, into a per-update buffer the group then only collects. Removes the palette part of
the group's critical path (the largest part). Depends on where bone world transforms are written (animation.md) and on
physics plugins that move bones after the animation job (Stage B blockers). Effort: 1 week; risk medium-high. Do only if
A3's group is measured as the long pole.

**End state after A1-A4:** no CS worker reads live engine memory outside a join-bounded group; nothing is refused; the main
thread never waits for CS's copy. The engine's own pipeline (lists gated by stage events) is unchanged, so the draw keeps
vanilla's pairing of camera and poses.

### 2.4 What Stage A does not fix

- Third-party SKSE plugins that write the scene graph from their own threads at any time (physics plugins on their own
  threads, for example). The barrier only covers the engine's lists [I; Stage B].
- Loader threads: they build parentless subtrees, and the in-world attach is in list 4's IO job, after the group [V-ghidra for
  the job's place; I for every attach path].
- The engine's own reads of game state from its render-side or worker threads (Stage B).

## 3. Stage B: the engine's own split

Synthesis of the five maps: [main-loop.md](../engine-threading/main-loop.md), [animation.md](../engine-threading/animation.md),
[scenegraph-culling.md](../engine-threading/scenegraph-culling.md), [physics-movement.md](../engine-threading/physics-movement.md)
, [render-effects.md](../engine-threading/render-effects.md). Section numbers below
point into them.

### 3.1 What "non-render-safe" is

The maps agree on two mechanisms and one contract [V, all five maps]:

1. **Stage events.** The serving thread's lists wait for the main thread's events. 1:1-1:4 are game-logic progress; 1:5-1:9 are
   the render's progress (shadow casters, world, first person, interface, unlock). Each list after 1:5 changes only what that
   render stage has finished reading. The Havok world step is in "Cell animations" (list 4, after 1:5) (physics 2); NPC bone world
   transforms are propagated in the same job (animation F6); the player's 3D in "Non render-safe AI" after 1:7.
2. **The render-unsafe mask** (SE 517486 / AE 404075). One bit per thread that currently owns the scene graph.
   `ShouldUseTaskQueue` (SE 38079 / AE 39033, about 100-130 call sites) sends a structural edit (attach, detach, model swap,
   Havok add or remove) to `BSTaskPool` when any other thread holds a bit. The pool drains once, in "Post process" (list 6)
   (scenegraph 1.1-1.2, main-loop 1.4, 1.6). The scene graph itself has no locks; only reference counts are atomic
   (scenegraph 1.3).
3. **The one-step contract.** One Main::Update is one simulation step: StartFrameJobs to `WaitForFrameJobs`. Papyrus runs in
   three jobs of it, every SKSE `AddTask` delegate and the task pool drain in Post process, UI messages and `AddUITask` in the UI
   job, IO completions in the IO job (main-loop 1.5-1.8). Mods assume one of each per update.

In native the render side is already free of all three: the render thread reads only snapshots, and CS raises 1:5-1:9 and clears
the main thread's bit right after its capture window (decisions 9, 14, 34). What still ties the main thread's rate to NPC work is
the contract: the main thread waits for lists 2-3 at W3 (the UI job) and for lists 4-7 at W6 (`WaitForFrameJobs`), and both grow
with the NPC count (main-loop 2). In native, lists 4-7 (the Havok step, NPC world transforms, Non render-safe AI, face morphs)
cannot even start until CS's game frame has closed its window, so CS's own game frame sits on that path too.

### 3.2 The goal, stated against the maps

The user's goal: the main thread iterates (input, player, camera, UI, CS's publish) at its own rate, while NPC animation, AI and
Havok run at theirs. main-loop.md 4.5 recommends keeping the step whole because of mod compatibility. This plan takes that risk
as a blocker to mitigate, not a stop. The path has to provide four things:

- **N1. Readers never see a half-written world.** Game logic on the main thread reads NPC transforms (detection, line of sight,
  head tracking, VATS, dialogue camera) (scenegraph 5.4). While NPC work runs beside it, they need a complete earlier version.
- **N2. Writers have a home that is not the main iteration.** NPC AI, movement, animation, the world pass, ragdolls and the
  Havok step run on a **simulation lane** at their own rate.
- **N3. Structural edits and plugin callbacks have one defined point.** The task pool drain, SKSE tasks, Papyrus' pumps and IO
  completions run at a **sync point** where the lane and the main thread meet, once per lane step.
- **N4. The coupling inputs keep one clock.** The animation's visibility stamp compares `gFrameCounter` with a per-skin stamp
  (animation F8, `Actor::ModifyAnimationUpdateData` AE 38054 / 0x1406a3750); timers and fades step by it (render-effects
  table). The counter must step once per lane step, not per main iteration or per render.

### 3.3 The staged plan

Each stage is useful on its own, and each is a prerequisite of the next unless marked.

**B0. Stage A** (section 2). CS reads no live engine memory outside the copy group, and the group releases the engine's later
writers. Required by everything below: while CS's copy depends on when the engine writes, nothing can move the writers.

**B1. Measure the crowd.** Split W3 and W6 per list and per job with about 40 placed actors and `CS_STALL_PROBE=1`
(main-loop Q1, scenegraph Q2). map-animation has a crowd run in progress (`map-animation-crowd-nv`, 2026-11-29 14:12). This
sizes everything below: if Havok and AI are small and animation dominates, the lane can start with animation alone. Effort: a
day. Risk: none.

**B2. Shrink the joins, inside the current contract** (low risk, moderate gain).

- Release 1:5-1:9 and the mask clear at the copy group's end (Stage A's A4, which is scenegraph 5.2 and decision 34's plan).
  Lists 4-7 then overlap CS's UI record and publish.
- Feed the engine's own rate reductions: CS's pre-cull (S6) and shadow stamps (S9) mark NPCs out of CS's views as hidden, so
  their graphs update at the 0.25 s interval (animation F4: anim interp 4-12 Hz by distance, FLT_MAX distance when hidden).
- Split per-iteration side effects from per-capture ones (render-effects 5.1), so the later stages can run a main iteration
  without a capture and a capture without a full step. Run `Sky::Update`, grass fade and shared particles on the main thread per
  iteration (render-effects 5.4: `Sky::Update` already has nine main-thread callers).
- Host thread count for crowds (sched-p3b's K) after B1 shows the lists' width.
- Effort: 1-2 weeks after Stage A. Removes: CS's game frame from W6's path; part of the crowd cost.

**B3. Writers publish** (scenegraph 5.3, render-effects 5.2). At each writer's end, copy what CS draws into a CS-owned
buffer tagged with the lane step: per actor at the end of its subtree's world pass (Cell animations' Dynamic node pass, the
player's in Non render-safe AI), Havok node transforms (CS already hooks `FUN_140ea55a0`), controller outputs of Cell animations,
actor-attached lights, master particle removal. CS's copy group then only collects. Removes: the last CS read of live engine
memory; CS no longer cares when the engine writes, so the lane may run at any time relative to CS's capture. Blockers: inline
writers CS does not hook (FlameProjectile's local store, plugins that write `local` and call `Update`); mitigation: a dirty
check of hooked roots against their published copy in observe mode before switching (the sky and water ports' method).
Effort: 3-5 weeks. Risk: medium-high (hook coverage).

**B4. Versioned NPC state for game logic** (N1). The engine reads `world` at fixed offsets in hundreds of places, so readers
cannot be redirected. Invert it: the live skeleton stays the **front** copy that the main thread reads; the lane writes a
**back** copy. Two choke points carry almost all pose writes (animation F4, F6):

- the generate's write of bone locals (`FUN_140bc2fe0`), and
- the world pass over actor subtrees (`UpdateSelectedDownwardPass` on the Dynamic category node from AE 18889 / SE 18458, and
  the exterior grid-cell path through `FUN_140221e60`, not traced yet).

Redirect both into a per-actor back buffer (locals and worlds of the skeleton's bones, about 80 x 0x80 bytes per actor, so
under 0.5 MB for 40 actors). At the sync point, copy back to front for every actor the lane stepped (a memcpy per actor, about
50-100 us for 40 actors [I]). Main iterations between sync points read a complete, older pose. Structural edits on the lane
(the animation job's equipment attaches, `FUN_1402f75f0`; model swaps in Non render-safe AI) already go through
`ShouldUseTaskQueue` when another thread holds a bit; the lane holds its bit for its whole step, so they queue to the sync
point. Blockers: Havok bodies keyframed from bones (does hit detection read a body that follows the front or the back copy?),
physics plugins that hook the bone update (HDT-SMP) or read bones after animation (CBPC), IK mods on the graph. Effort: 1-2
months. Risk: high.

**B5. The simulation lane** (N2, N3). Split Main::Update in two, using the paused update as the template (main-loop 4.4):

- **Main iteration**, at the main thread's rate: the input poll, `PlayerCharacter::Update` and the camera, the UI job's work for
  the player's menus, CS's capture and publish, `GameThread::Post` tasks. It reads NPC state only from the front copy.
- **Lane step**, at a fixed rate on the host threads (see Havok below): lists 2-7 for NPCs (actor update, movement,
  animation, ragdolls, Cell animations with the Havok step and the NPC world pass, Non render-safe AI's NPC part, face
  morphing), ending at the sync point.
- **Sync point**, once per lane step, on the main thread between two iterations: the back-to-front copy (B4), the `BSTaskPool`
  drain, SKSE tasks, Papyrus' pumps and IO completions, `gFrameCounter` +1 (N4), the stage reset for the lane's next step, and
  a new SKSE message, "simulation step published", so plugins can do their NPC work there.
- The stage events become the lane's internal phase markers. CS's scheduler already runs every list on its host threads and
  checks every round (decision 290), so CS can raise 1:5-1:9 for the lane from the lane's own progress. With no render on the
  main thread they no longer mean "the render has read this". They stay as ordering inside the lane.
- The mask stays as the deferral mechanism: it is what makes cross-thread structural edits safe without locks. Its meaning
  changes from "the renderer is reading" to "another thread is in its scene-graph phase". The main iteration holds its bit while
  it runs the player's 3D update; the lane holds its bit for its step.

Blockers and mitigations:

- **Havok, and the lane's rate.** The world is stepped in Cell animations on a JobThread under the world write lock
  (`bUseWorldLock:HAVOK`, default 1), already in fixed psi steps (`fMaxTime` 1/60, at most 3 an update, the rest carried)
  (physics 2, 2.1). Behaviour graphs re-register their step listeners at every step, so NPC animation and the physics step are
  in lockstep by design (physics summary). That decides the lane's shape, with physics 8.1 and animation F4 together:
  - The lane is a **fixed-rate simulation tick** (60 Hz first, the psi step's rate): NPC movement, the ragdoll drive, NPC
    animation (graph update and generate), the Havok step, the NPC world pass, ragdoll post physics and managed nodes. The
    engine's anim interp (4-12 Hz for far NPCs, animation F4) already runs inside it.
  - The main iteration keeps the **player's** controller and 3D update every iteration (input latency), split from the NPC
    movement list. The player's controller integrates against the world between lane steps under the read side of the same
    lock; the step holds the write side (physics 4.5).
  - The display interpolates NPC transforms between the last two lane ticks. CS's render side already interpolates by render
    delta (`VisualDelta`, rule 8) and keeps per-render previous transforms (rule 9); with B3's tagged copies it has both ticks.
  - Blockers: `fMaxTime` set by users or SSE Display Tweaks (`1/fps` makes every update a psi step; the lane must own its own
    rate); readers of physics-driven transforms between ticks (scripts, `GetPosition`, AI picking) see the last tick, which is
    what B4's front copy gives them; cell attach's warm start steps on the attaching thread (AE 77921, physics 2.3) and must move
    to the sync point; HDT-SMP reads bones at a fixed point before DrawFrame and solves on TBB between updates (physics 5.1, hook
    offsets SE +0x56D / AE +0x9DC), so it binds to the lane's sync point or runs in lockstep mode; CBPC most likely runs in the
    task-queue job (physics 5.2, inferred).
  - Physics 8.2 (step off the critical path, apply at the next update) is the larger split; it adds an update of physics
    latency and every node write would need staging. Not needed once the lane exists.
- **AI reads the player.** "Wait Player Update 1" orders NPC AI after the player's movement (main-loop 3). The lane takes a
  player snapshot (position, actor values, combat target) at its sync point and AI reads that. NPC reactions are then up to one
  lane step late; at a 60 Hz lane and a 120-240 Hz main iteration, that is what the engine already does for far NPCs.
- **Animation events into game logic** (attack hit frames, footsteps, `SendAnimationEvent` replies) are produced by the lane's
  graph update and consumed by game logic. They queue and dispatch at the sync point, where mods already see them once per
  update.
- **Papyrus** stays at the sync point (budgeted by `fUpdateBudgetMS`), never beside the main iteration's game logic.
- **SKSE plugins**, three groups. (a) `AddTask` and `AddUITask` already run at a 3D-safe point once per update; they move to
  the sync point unchanged. (b) Hooks on the player's or the main thread's functions: unchanged. (c) Hooks inside actor update,
  animation or physics (HDT-SMP, CBPC, IK and look-at mods) already run on job threads today, but would now also run beside the
  main iteration. Mitigations: a **lockstep compatibility mode** (the lane joined every main iteration, which is today's
  behaviour), on by default when a known-incompatible DLL is loaded (detected at kPostLoad, as Improved Camera is today, decision
  200); the published sync-point message for plugin authors; and a per-NPC rule: NPCs in combat, in dialogue, in a scripted scene
  or within the player's interaction radius stay in lockstep, and only the rest run on the lane.
- **The mask's thread limit.** Bits are never returned and the mask has 31 (main-loop Q6). Count bits in a long run before
  adding lane threads.

Effort: 2-4 months, staged by actor class (far NPCs first). Risk: high. SE and AE share the tables, events and order (verified
by every mapper); every hook site needs both ids.

**B6. A fast main loop for CS-owned work only** (optional, independent of B3-B5; main-loop 4.4's safe subset): input
accumulation and the render handoff inside W3, W5 and W6. Little gain over late look (decision 281), which already moves the
camera at the render rate. Do only if B5 is not taken.

### 3.4 Order and dependencies

```
Stage A (A1-A4) -> B2 (B2's release at the group's end is A4)
B1 (measure)    -> sizes B2's thread work and the lane's first rate
B3 (publish)    -> B4 (back buffers reuse the same choke points) -> B5 (lane)
B2's per-iteration split (render-effects 5.1) -> B5 (a main iteration without a step)
```

### 3.5 What not to do

- Pipeline whole updates (main-loop 4.2: start N+1 while N's lists run). It overlaps all game state, not only NPCs', with no
  versioning. B5's lane versions only what it owns.
- Run the engine's UI pump, input events, Papyrus or task queues in a fast loop (main-loop 4.4's unsafe part).
- Remove the mask. It is the only thing that makes cross-thread structural edits safe. It changes meaning; it stays.

## 4. Open questions

| # | Question | Recommended answer |
|---|---|---|
| Q1 | Which copy point should Stage A use: the render-safe barrier (vanilla's pairing) or after `WaitForFrameJobs` (complete update)? | The barrier. It keeps vanilla's camera-to-body pairing, and it is where the engine's own draw reads. After `WaitForFrameJobs` belongs to Stage B, with the camera moved too. |
| Q2 | Should the main thread wait for the copy group at all? | No. Release the engine's later writers from the group's end (A4); the main thread already waits for those writers at `WaitForFrameJobs`. |
| Q3 | Guest too? | Yes for A2-A4 through the same stage-5 hold. Guest's sampling starts before actor animation ends in 97.6% of updates today (cs-engine-reads.md 4.2), a larger race than native's. |
| Q4 | Keep the lease API as a debug assertion? | Keep `Touch` as an always-on check that a worker reads engine memory only inside the group; delete leases and refusals. |
| Q5 | Does A3's copy of first-person rows on a worker change what first person draws? | It should not, if nothing writes the first-person skeleton between the barrier and the group's start. The engine updates the first-person 3D in "Non render-safe AI" after main event 7 [V, AE 0x1407394b0], which the group holds back. FrameDriver's note that Main::Draw moves the skeleton into its root's space applies to guest [I]. Check with `first-person-switch` and the frame audit. |
| Q6 | Is B5 the end state, or B2 plus late look (main-loop 4.5)? | B5, because the user asked for the main iteration rate to be untied, not only look input. B2 is worth doing first either way, and B1 says how much B5 buys. |
| Q7 | The lane's rate: fixed 60 Hz, or follow `fMaxTime`? | Fixed and CS-owned (a setting), because users and SSE Display Tweaks change `fMaxTime`. Default 60. |
| Q8 | Which NPCs stay in lockstep with the main iteration? | Those in combat, in dialogue, in a scripted scene, or within an interaction radius of the player; the rest ride the lane. Start with "everything in lockstep" plus far NPCs on the lane, and widen. |
| Q9 | Compatibility default when a hooking plugin (HDT-SMP, CBPC, IK mods) is loaded? | Lockstep mode on, with a log line naming the plugin; a plugin that handles the sync-point message opts out. |
| Q10 | Does hit detection read keyframed bodies that follow the front or the back pose under B4? | Front (the last published tick), since hits are game logic on the main side. To confirm in B4's design with a probe on the keyframed body update. |

## 5. Effort and risk

| Step | Effort | Risk | Removes |
|---|---|---|---|
| A1 | hours | low | an uncounted unleased read (D1) |
| A2 | 2-3 days | low | the window opening while the engine writes (D2) |
| A3 | 1-2 weeks | medium | leases, refusals, owed items |
| A4 | 3-5 days | medium | Close's wait, WindowWriters, Suspend; the uncapped update loss |
| A5 | 1 week | medium-high | the palette part of the group's length (optional) |
| B1 | a day | none | guesswork about what scales with NPCs |
| B2 | 1-2 weeks | low | CS's game frame on W6's path; part of the crowd cost |
| B3 | 3-5 weeks | medium-high | CS's last live engine read |
| B4 | 1-2 months | high | half-written NPC poses for main-thread readers once writers move |
| B5 | 2-4 months | high | the main thread's wait for NPC animation, AI and face morphs (W3, W6) |
| B6 | 1 week | low | nothing B5 does not; optional |

## 6. Decisions needed from the director

1. **Adopt the copy-group design (O3) as Stage A's end state**, superseding decision 292's wait (the wait stays until A4
   lands). rel-windowlease's tuning of the current window is then an interim measure.
2. **Who fixes D1** (the ignored lease in `Classification.cpp`): rel-windowlease, which owns the lease code now, or a one-commit
   fix on this branch.
3. **Moving the test steps and DCLF's `UpdateEnd` to after `WaitForFrameJobs`** (A4): it changes when `coc` and other console
   steps run inside an update.
4. **Guest in Stage A** (Q3): the same stage-5 hold replaces `WindowWriters` there.
5. **Stage B's end state** (Q6): B5 as the target, staged behind B1-B4; and whether a crowd measurement (B1) is assigned now.
   map-animation had a crowd run going at 14:12 (`map-animation-crowd-nv`); if that does not split W3 and W6 per list, B1 needs
   its own lead.
6. **The compatibility policy** for B5 (Q9): lockstep by default with known hooking plugins, and a new SKSE message.
