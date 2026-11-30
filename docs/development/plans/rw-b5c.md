# rw-b5c: the overlapped simulation lane (B5)

Lead `rw-b5c`, branch `rw/b5c` (org_integration 60f28b29f), worktree `org-port-worktrees/rw-b5c`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080, native
Vulkan. Follows [rw-b5b.md](rw-b5b.md) (the races measured, NPC rows once a lane step), [rw-b5.md](rw-b5.md) (the multiplexed
lane) and [rw-b4.md](rw-b4.md). Ids are Address Library ids, SE / AE. Marks: **[V]** verified (decompile, disassembly or a run,
cited), **[I]** inferred.

## Summary

- **Built: the overlapped lane** (`Simulation::Lane`, the `Tail` part of `src/Simulation/Lane.cpp`). A decoupled lane pass waits
  only for list 4: the Havok step and what follows it in that list. Lists 5-7 (the NPC world pass, particles, animated objects, the AI
  managers) run on the host threads beside the main-only passes that follow. The next lane pass joins them, or the first pass that
  finds them done does so at its start (99.6% of joins at 16 CPUs; 11-21 of 4,042 joins waited). The join is the sync point: the NPC
  generation steps there and `CSL1` is sent there.
- **Every race of rw-b5b section 3 is closed or kept by design, with evidence** (section 2):
  - **the capture beside the tail's writers**: a read window that the tail's writers wait for. Counted: 0 writers inside a window and
    0 NPC root world passes on other threads while CS reads;
  - **Papyrus, the task pool and SKSE tasks**: they and the other jobs with engine-wide effects (garbage collector, reference moves,
    Havok reset, face morphs, the particle reset) run on the main thread, at list 4's end or at the join;
  - **the input poll**: done on the main thread every pass;
  - **the stage reset**: kept while a tail waits on its events;
  - **the frame time**: the tail's reads of the frame-time globals are patched to the lane step's copies. The watch found no tail
    thread reading a frame-time global live;
  - **the Havok step** stays in the lane pass (race 3, by design): it holds the world's write lock for its length.
- **A new race, found and closed.** The tail's keyframed-body drive (SE 76268 / AE 78100) divides by the Havok world's step time,
  which every main-only pass rewrites in UpdateTimeManager. Unpatched, NPC bodies were driven with about 8 times their velocity, and
  the next Havok step took 5.7 ms instead of 1 ms at 0 bandits (section 2.5).
- **Also fixed (rw-b5b open item 3):**
  - DCLF's texture-transform frame start reads its entries once a lane step, not every pass.
  - The engine's TexcoordOffset buffer flips once a lane step. Flipping every pass was a defect of the decoupled lane: main-only
    passes alternated between the newest step's UV offsets and the step before's (section 3).
- **Numbers** (section 4; crowd-anim, /O2, quiet CPUs, back to back against 60f28b29f), 16 CPUs decoupled, main iterations a second
  at 0 / 40 / 80 bandits:

  | Build | n0 | n40 | n80 |
  |---|---|---|---|
  | branch | 546-580 | 422-445 | 380-383 |
  | base (60f28b29f) | 523-527 | 386-388 | 341-348 |

  - The branch is 10-12% faster at 80 bandits.
  - The lane pass at 80 bandits is 5.0-5.3 ms against the base's 6.5-6.6 ms.
  - **The goal is not reached.** The rate still falls 30-34% from 0 to 80 bandits (the base falls 33-35%), and the main-only pass
    median still grows 0.65-0.7 ms.
  - What is left of the fall (section 5): the Havok step in the lane pass (1.9 ms a step at 80 bandits), CS's capture and game frame
    per NPC, and the physics plugins on every pass.
- **4 CPUs**: the overlap lost (84-87 against 112 a second at 80 bandits) because the tail takes the CPUs the main, render and copy
  group threads need. The overlap now turns itself off below 8 CPUs (decision 4). With it off the branch is 318 / 174 / 116 against
  the base's 289 / 170 / 111.
- **Where the lanes still meet because CS reads live engine state** (the user's follow-up target): section 6. It lists each place,
  who waits and for how long, and which published snapshot would remove it.

## 1. Design

### 1.1 The shape

A decoupled lane pass's frame-job wait (W6; `MainTick` now lets the lane replace the engine's wait) returns once **list 4** is done.
The serving thread runs list 4's end function, which in an overlapped step waits until the main thread has run the head jobs (1.2).
Lists 5-7 (**the tail**) then run on the host threads beside the main passes that follow.

**The join** is the engine's own WaitForFrameJobs, then the deferred jobs (1.2), then the sync point. It runs at:
- the start of every pass whose tail is done (a non-blocking test of the serving thread's work-done event, ServingThread +0x60);
- the start of a pass that needs the engine to itself (1.4);
- the next lane pass's start, before it starts new frame jobs;
- a test command (`Testing::RunCommand`), a mounted player's 3D update (the mount is an NPC of the world pass), and a mode change to
  lockstep.

What runs where in an overlapped step (the job table is main-loop.md 1.3):

| Job (list) | Where it runs now | Why |
|---|---|---|
| Lists 1-4 | as before, inside the lane pass | the Havok step holds the world's write lock for its whole length (race 3) |
| Garbage, Ref movement, Havok reset (5) | **main thread, at list 4's end**, before list 5 starts | they keep their place in the lists. Their effects reach the whole engine: the garbage collector and deferred releases, reference moves, Havok's per-frame globals |
| Path update, Bounds, Avoidance, Sleep manager, Post swap, Pathing and nav-mesh (5) | tail | NPC AI and sound: nothing CS's capture reads |
| Particles (5) | tail, **a gated writer** (1.3) | DCLF samples particles every ticket |
| Non render-safe AI's actor list (6) | tail; **each actor's job is a gated writer** | the NPC world pass, keyframed bodies, faces, attached lights |
| Non render-safe AI's ProcessLists call (SE 40370 / AE 41384) and `Main::PostAIJobUpdate` (SE 35586 / AE 36592) | **main thread, at the join** | queued 3D attaches, the grass manager, the task queue, the player |
| Animated cell object update (6) | tail, **a gated writer** | Havok-driven clutter and animated objects (the `havok-node` writer) |
| Post process (6) | **main thread, at the join** | the task pool and SKSE tasks, Papyrus' post-render pump, the VM's job list 1 (race 2) |
| Poll controls (6) | **skipped**; the main thread polls every pass | its input poll would run beside the main iteration's own |
| Face morphing (7) | **main thread, at the join** | the housekeeping round robin steps the FaceGen manager on the main thread |
| Sky, Shared particles, Update grass (7) | main thread, at the join (they already ran on the main thread, rw-b2) | |
| Post reset (7) | **main thread, at the join** | the particle manager's reset |

How the deferral works:
- **Job stubs.** The jobs that leave the tail are detoured by id, and in an overlapped step they only count themselves. The ids are
  Garbage SE 38121 / AE 39077, Ref movement 38122 / 39078, Havok reset 38129 / 39085, Poll controls 38135 / 39091, Post process
  38136 / 39092, Face morphing 38139 / 39096 and Post reset 38142 / 39099.
- **Non render-safe AI's two calls** are call-site hooks at SE 38133 +0x177 / +0x1C5 and AE 39089 +0x18F / +0x1DD. The job still
  sets its own stage events.
- **"As a job thread".** When the main thread runs these jobs, its stage set index (Skyrim TLS +0x880) is 0, so the jobs' own
  `SetJobTaskEvent` calls signal set 0, as they would on a job thread.
- **Lane time.** The join's deferred jobs run with the lane step's time in the engine's timer globals.

Only native modes overlap. In native, `Snapshot::SideEffects` signals stages 5-9 at the copy group's end; in d3d11 and guest the
engine's own render in Main::DrawFrame reads what lists 5-7 write. Hosts with fewer than 8 CPUs don't overlap either (decision 4).

Switches:
- `CS_SIM_LANE_OVERLAP=0` keeps rw-b5's multiplexed lane; `force` overlaps below 8 CPUs.
- `CS_SIM_LANE_OVERLAP_DEBUG` is a diagnostic: 1 joins at the lane pass's own tick, 2 leaves the reads on the globals, 4 leaves the
  head jobs in list 5.

### 1.2 What a main-only pass beside a tail does differently

| Point | Change | Evidence |
|---|---|---|
| Main::Update +0x3E AE / +0x1E SE: the stage reset (AE 69510 / SE 68163) | skipped while the tail runs and the pass is not special; done at the join | `resetsSkipped` 8,600-8,900 a run, every lane pass after it resets before StartFrameJobs (0 hangs on stage events in 18 runs) |
| W2 (0:1), DrawFrame's and CS's UI waits (0:2) | unchanged: the events stay set | |
| The UI pump's "frame jobs running" test (AE +0xA7A / SE +0x5BA, AE 35406 / SE 34551 with 0) | answers "not running" beside a tail, so the main thread pumps UI messages every pass | `uiPumps` = passes beside a tail |
| WaitForFrameJobs (MainTick) | does not wait | |
| `ShouldUseTaskQueue` | unchanged: with tail jobs holding bits, the main thread's gated 3D edits go to the task queue, drained by Post process at the join (at most one lane period later) | |
| MainTick callbacks that change engine state or let engine objects go (`MainTick::AddIdle`: the retire queue's engine lane, the game-thread command queue, VRAM Budget, the CS Editor's game side, Bink's play request, DCLF family setup, PoseBack's sync) | skipped at a tick with a tail running; they run at the next tick without one | |
| Sky, Shared particles, Update grass (SideEffects) | wait for the join | |

### 1.3 The read window and the gated writers (race 1)

The tail's writers that CS's capture reads are:
- each actor's world pass job (Non render-safe AI's dynamic list entry, SE 40430 / AE 41446);
- the Particles job (SE 38132 / AE 39088);
- Animated cell object update (SE 38143 / AE 39100).

Each runs inside a `WriterScope`. The main thread opens a **read window** at three points:
- Main::Update's entry, for the plugins that detour it, until the stage reset;
- the housekeeping round robin (AE +0x7F6 / SE +0x44E): its FaceGen step, then the cull, HDT-SMP's +0x9DC hook, the capture, CS's
  game frame;
- the capture's start, as a fallback.

The window closes at the update's copy group's completion, when the last member that reads engine memory ends.

The rules:
- A writer waits while a window is open, and an open window waits for the writers in flight.
- Nested writer scopes on one thread don't wait.
- A writer on the main thread (the player's own world pass in Player3D) doesn't wait.
- A writer holds nothing the main thread needs at its start, so the window's wait ends. A 200 ms warning would name a hang; it never
  fired in 18 runs.

The cost at 16 CPUs, crowd-anim:
- the main thread waits in 6,000-6,600 of about 8,700 windows a run, 0.04 ms a window on average and at most 0.3-0.5 ms;
- the writers wait in 30,000 of about 400,000 scopes (47 s of host-thread time in all, so the tail's wall time stretches);
- the tail ran 3.2-3.5 ms a step after its release, beside main passes.

### 1.4 Special passes

At a pass's start (the stage reset hook), a tail that still runs is joined when any of these holds:
- the pass will be paused (`UI::numPausesGame`, Main's `freezeTime`), since the paused path runs Papyrus, the task queues and the
  garbage collector inline;
- the loading-screen flag is set (SE 514186 / AE 400336);
- the save/load manager's request queue is not empty (BGSSaveLoadManager +0x3B8 AE / +0x370 SE is the queue; its count is at +0x50,
  so +0x408 / +0x3C0). It pops requests only in its per-frame update, so an empty queue means no save or load this pass [V, the
  queue's pop and push functions];
- the player has a queued move or a go-to-jail flag (PlayerCharacter AE +0x68A / SE +0x682 `queuedTargetLoc.isValid`; AE +0xBE4 /
  SE +0xBDC bit 0x40), which ProcessQueuedMove acts on [V].

## 2. The races, with evidence

### 2.1 Race 1: CS's reads beside the tail's writers

- **Closed by the read window** (1.3). Counters in every overlapped run: `writers inside a window 0`. The window's close counts a
  breach when a writer is inside; that never happened.
- **The watch for writers outside the gate.** With the writer publish observe mode's hooks (`CS_WRITER_OBSERVE=1`: NiNode and
  BSFadeNode's downward passes and `NiAVObject::Update`), every world pass on a thread other than the main one is counted while a
  window reads. In pose-watch (`c1-dP`, `c3-dP`):
  - **0 NPC roots** while reading, against 88,539-91,651 NPC root passes beside the tail in all.
  - 90-222 other nodes while reading. Their callers are AE 0x1402e8f22 (49), 0x140d1db92 (21), 0x140d1bf85, 0x1401cc2e4,
    0x140e2dc04 and 0x1402a8fe2: Actor::InitNonNPCAnimation, TESModelDB's processor, TESObjectLAND::AttachQuadMeshes, and the child
    passes under them (NiNode, BSMultiBoundNode, NiAVObject::Update) [V, Ghidra names]. That is new 3D prepared off the main thread
    by the loaders, not tail jobs. Open item 2 keeps them for the snapshot work.
- **The physics plugins**:
  - **HDT-SMP** writes NPC bones at Main::Update +0x9DC, inside the window: never beside a tail writer.
  - **CBPC** writes its NPC physics bones (breasts, butt, belly, thighs, calves) at Main::Update's entry, which now opens a window
    too.
  - PoseBack's capture mode counts those bones as "world written after the pass" in stall-walk (1,389) and first-person-switch
    (62,879): CBPC writes them on the main passes between the tail's world pass and PoseBack's later check. With the join at the lane
    pass's own tick (`CS_SIM_LANE_OVERLAP_DEBUG=1`, `c3-dS1`) the same stall-walk has 0 mismatches. These are the check's timing
    against CBPC, not torn writes.

### 2.2 Race 2: the player's update beside Papyrus, the task pool and SKSE tasks

- **Removed.** Post process (the task pool with SKSE tasks and the queued reference enables, Papyrus' post-render pump, the VM's job
  list 1) and `Main::PostAIJobUpdate` (queued 3D attaches, the task queue's lock) run on the main thread at the join.
- VM update (list 3) and VM render-safe (list 4) still run inside the lane pass.
- Counters: every overlapped step deferred each job once (`jobs deferred or skipped`: 4,042 of 4,042 steps each).
- Cost: the join's work is 0.25-0.38 ms a step on the main thread.
- Latency: SKSE tasks and the task queue now drain at the join, up to one lane period (16.7 ms) later than inside the lane pass.

### 2.3 Race 3: the Havok world

- **Kept by design.** Cell animations and Ragdoll post physics stay in the lane pass. Overlapping the step with the player's update
  would only wait on the world's write lock (rw-b5b 3.3).
- Ragdoll post physics writes the actors' root locals, the player's included, so it must not run beside the main iteration either.
- The tail's keyframed-body setters still take the world lock per call beside the player's controller casts: contention only.
- Cost: 1.8-1.9 ms a lane step at 80 bandits (`list 4 wait`), at 60 a second.
- What overlapping it would need is in section 5.

### 2.4 Race 4: the stage reset

- **Removed.** It is skipped at a pass's start while the tail runs and the pass is not special, and done at the join before the
  next StartFrameJobs.
- Every main-thread `SetJobTaskEvent(1..4)` on a main-only pass sets events that are already set.

### 2.5 Race 5: the frame time

- **Closed by patching the tail's reads.** Each read, `movss` or `subss xmmN, [rip+global]`, jumps to a cave.
  - On any thread but the main one, while an overlapped step runs, the cave reads the lane step's copy, taken at `EnterLaneTime`.
  - Otherwise it reads the global as before. So the main thread's own calls (Player3D, PlayerCharacter::Update's call of SE 38459 /
    AE 39457) keep the main pass's delta.
  - The sites are found by scanning each function for the instruction form and the global's address. The counts must match both
    runtimes, or nothing is patched and the lane stays multiplexed.
- The 13 reads [V, Ghidra both runtimes]:

| Function SE / AE | Reads | Global | Runs in |
|---|---|---|---|
| UpdateParticleSystemManagerJob 18716 / 19206 | 1 | QFrameAnimTime | Particles (5) |
| the actor world pass job's body 40367 / 41381 | 1 | delta | Non render-safe AI (6), and the player's 3D update |
| BSFaceGenNiNode's update 26417 / 26998 | 2 | delta | the world pass (heads) |
| reference movement 18467 / 18898 | 1 | delta | Ref movement (5) |
| the ragdoll controller's sync 42527 / 43690 | 1 | delta | lists 4 and 6 |
| Actor::UpdateNonRenderSafe's movement helper 38459 / 39457 | 4 | delta | Non render-safe AI (6); PlayerCharacter::Update (main) |
| bhkBlendCollisionObject::Func43 77036 / 78910 | 1 | the Havok world's frame delta | the world pass |
| a keyframed body's move to its node 76268 / 78100 | 1 | **the Havok world's step time** | the world pass; PlayerCamera::Update (main) |
| the path manager's timer 29618 / 30450 | 1 (`subss`) | delta | Path update (5) |

- **The new reader.** `bhkWorld::SetFrameDelta` (SE 76017 / AE 77850) stores the frame delta and the step time (AE 0x14202c68c /
  0x14202c688, SE 0x141e083ac / 0x141e083a8). UpdateTimeManager calls it on every main-only pass.
  - The watch's fourth data breakpoint (`w2`) found SE 76268 / AE 78100 reading the step time 2.7 million times in the tail. It sets a
    keyframed body's velocity as its motion over the step time.
  - With the main pass's 2 ms instead of the lane's 16.7 ms the NPC bodies moved about 8 times too fast. The next Havok step took
    5.7 ms instead of 1.0 ms at 0 bandits (`s1`: Cell animations 351 ms a second against 62 in rw-b5b's run). Patched in `w3`.
- **The watch** (`CS_SIM_LANE_WATCH=1`) now covers the tail: from list 4's end to the join. Data breakpoints are on delta, the Havok
  step time (in place of realTimeDelta, which had no reader), QFrameAnimTime and the Havok frame delta.
  - `w3`: 4,456 windows. The one reader left is Non render-safe AI's own read of the delta for the ProcessLists call's argument
    (AE 0x1406d3398). That call now runs at the join, with the lane step's delta instead of the argument.
  - **No tail thread reads a frame-time global live.**

## 3. Texture transforms (rw-b5b open item 3) and the buffer flip

- **The flip.** Main::Update flips the TexcoordOffset buffer (BSShaderManager::State +0x120) on every unpaused pass (SE +0x210 /
  AE +0x227, `xor [rip], 1`). The controllers (BSLightingShaderPropertyFloatController and the effect one) write the other buffer
  (`cur ^ +0x124`) [V].
  - With the lane, controllers write only in a lane step, so main-only passes read the newest step and the one before in turn. That
    is a defect of rw-b5's lane: UV-animated surfaces (water, lava, waterfalls) stepped back and forth.
  - Now the flip stands only on the first pass after a lane step's list 4. Other passes flip it back at the lane's pass start
    (`texture transform flips undone`: every main-only pass).
  - Lockstep flips every pass, as the engine does.
- **The read.** `Simulation::Lane::TextureStep()` steps with each kept flip (decoupled) or at every call (lockstep). DCLF's
  texture-transform frame start keeps its last values while the list, Linear Lighting's working space, the buffer and the step all
  hold. The list is held, so a new list at a reused address is never mistaken for the old one.
  - Counted in `[DCLF] texture transforms' game half` (with DCLF stats on).
  - At 16 CPUs it took the main-only pass median at 0 bandits from 1.43-1.44 ms (base) to 1.22 ms with the overlap off (`s1-off`).

## 4. Numbers

/O2, native Vulkan, `crowd-anim` (stall probe on, uncapped, 40 and 80 melee bandits placed). Every timing run had quiet CPUs:
`cpu_load` reports no saturation, with other processes at 3.2 CPUs at most, and the other leads held their builds. Rates are main
iterations (Main::Update passes) a second over each segment, without 30 passes at each end (`b5c_summ.py`, scratchpad).
"main-only p50" is the median main-only pass and "lane" the mean lane pass. Stage `rw-b5c` is the branch; `rw-b5c-base` is
60f28b29f's /O2 build from the main checkout, built at 10:50 after the merge, with the same shaders and DLLs. Runs are back to back
in the order listed.

| 16 CPUs, decoupled | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| branch (`tA-br`) | 546/s (main-only p50 1.42 ms, lane 3.85) | 422/s (1.84, 4.78) | 380/s (2.12, 5.02) | -30% |
| base (`tA-base`) | 523/s (1.43, 4.80) | 386/s (1.75, 6.14) | 348/s (1.89, 6.51) | -33% |
| branch (`tA-br2`) | 580/s (1.34, 3.67) | 445/s (1.73, 4.64) | 383/s (1.99, 5.32) | -34% |
| base (`tA-base2`) | 527/s (1.44, 4.69) | 388/s (1.75, 6.10) | 341/s (1.90, 6.58) | -35% |
| branch, overlap off (`s1-off`, not in the quiet block) | 586/s (1.22, 4.69) | 418/s (1.52, 6.17) | 353/s (1.71, 7.00) | -40% |

| 4 CPUs (`run.affinity=4`), decoupled | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| branch, overlapped (`tA-br`) | 309/s (2.12, 6.84) | 173/s (3.15, 9.91) | 84/s (4.93, 13.57) | -73% |
| branch, overlapped, tail writers below normal (`tB-br`) | 299/s (2.10, 7.25) | 144/s (3.33, 11.14) | 87/s (4.36, 13.32) | -71% |
| base (`tA-base`) | 284/s (1.96, 8.36) | 161/s (3.00, 10.93) | 112/s (4.15, 11.83) | -61% |
| branch, final (overlap off below 8 CPUs) (`tC-br`) | 318/s (1.78, 8.06) | 174/s (2.84, 10.61) | 116/s (4.13, 11.73) | -64% |
| base (`tC-base`) | 289/s (1.97, 8.31) | 170/s (2.78, 10.75) | 111/s (4.17, 11.91) | -62% |

| Lockstep | n0 | n40 | n80 |
|---|---|---|---|
| branch, 16 CPUs (`tA-br-lock`) | 281/s (lane 3.56) | 199/s (5.01) | 166/s (6.01) |
| base, 16 CPUs | 288/s (3.47) | 204/s (4.90) | 169/s (5.91) |
| branch, 4 CPUs | 158/s (6.32) | 105/s (9.52) | 86/s (11.63) |
| base, 4 CPUs | 157/s (6.37) | 104/s (9.64) | 84/s (11.87) |

Reading:

- **How much overlaps.**
  - At 80 bandits, 16 CPUs, the lane pass's frame-job wait is 1.9 ms (list 4) against the base's 3.9 ms (lists 4-7).
  - The tail ran 3.2-3.5 ms a lane step after its release, wholly beside main passes: 99.6% of joins found it done at a pass's
    start.
  - The main thread pays the head jobs (0.016 ms), the join's deferred jobs (0.36 ms) and the read windows' waits (0.04 ms a window)
    each lane step.
- **What did not overlap.**
  - List 4 (1.9 ms: the Havok step and ragdolls, race 3).
  - The jobs moved to the main thread.
  - The main-only pass's own growth, about 0.6 ms from 0 to 80 bandits in branch and base alike. Per zone (`mo.py`, `tA-br2` against
    `tA-base2`, mean main-only pass at n0 and n80): Main::DrawFrame +267 against +339 us (the capture +129 / +145, CS's game frame
    +126 / +176); the main tick +94 / +51 (the join and Player3D); un-zoned time +190 (HDT-SMP and CBPC at Main::Update's entry,
    rw-b5b section 2).
- **The Havok step is slower with the overlap at 80 bandits**: Cell animations 1.8 against 1.2 ms a step (`tA-br2` / `tA-base2`).
  At 0 bandits it is within 10%. Not explained (open item 3).
- **At 4 CPUs the overlap loses.**
  - The tail competes with the main, render and copy group threads on 4 CPUs, and is gated off during the windows, so it often has
    not ended at the next lane pass: 1,396-2,085 of 4,246-4,295 joins waited, 0.5-1.1 ms each.
  - Main-only passes got slower: p50 4.93 against 4.15 ms at 80 bandits.
  - Lowering the tail writers' priority (`tB`) did not help, because windows then waited longer for preempted writers. So the overlap
    is off below 8 CPUs (decision 4).
- **Lockstep** matches the base within run noise.

## 5. What is left of the fall, and what it would take

At 16 CPUs from 0 to 80 bandits the main iteration rate still falls about a third:

1. **The Havok step in the lane pass**: about 1.9 ms × 60 a second at 80 bandits, so 11% of the main thread's time, and 0.6 ms of
   it is the step's slowdown under the overlap (open item 3).
   - Overlapping it would need the player's controller off the shared Havok world while the step runs. Either the player steps in
     its own world island or the step takes per-island locks (a Havok world split per actor or region), or the player's movement
     on main-only passes becomes kinematic against the last step's bodies and is fed into the next step.
   - Ragdoll post physics' write of the player's root local would also need suppressing (Player3D writes it).
   - Out of reach this round; it is the next lever.
2. **CS's per-NPC capture and game frame on main-only passes** (+270 us from 0 to 80 bandits): the first capture after a sync point
   reads the NPC rows (rw-b5b decision 1), and DCLF's game half sets up the NPC draws. Section 6 lists the reads.
3. **HDT-SMP and CBPC on every pass** (+150-190 us): they hook Main::Update and read every actor. `CSL1` is there for them to step
   NPCs at the lane rate.

## 6. Where the lanes still meet because CS reads live engine state

The overlapped lane keeps the main and lane threads apart except where CS reads engine memory that the tail writes, and where
plugins write NPC bones on the main thread. Each meeting point below is a read window or wait, measured at 80 bandits, 16 CPUs
(`tA-br2`), with the published snapshot that would remove it. None is built this round.

| # | Where CS reads live | What the tail writes there | Who waits, how long | Remove with |
|---|---|---|---|---|
| M1 | The engine's cull (Main::Update +0x951..+0x9BF; CS's portal walk runs in it): world bounds of every object | NPC bone worlds (world pass), animated objects, particles' bounds | tail writers wait (part of the window) | CS-owned visibility from published bounds: **B3 records** carry the bound beside the world; the portal walk reads CS's cell/room mirror. The engine's own cull becomes unnecessary in native (S6/S7 already replace its outputs) |
| M2 | `Snapshot::Build` features: Light Limit Fix's point lights and the shadow light selection (NPC torches, magic lights), Grass Collision's player bodies, face tint and face snapshots, the stealth light sums | attached lights' worlds, keyframed bodies, face morph vertices | tail writers wait | a **light record** published at the world pass's end per attached light (new; world + radius + colour); Grass Collision's NPC rows already once a step, the player's are main-thread; **face records** from the morph job (new, Face morphing already runs at the join, so a copy there is cheap) |
| M3 | DCLF's game half: frame requests, primary cull plans, coordinator walks (structure: children, properties, fade nodes) | structure only through queued edits (drained at the join) | tail writers wait | a **scene-structure snapshot** at the join (the join already owns every structural edit of the step: task pool, queued attaches); DCLF's mirror updated from it |
| M4 | The copy group's sampling job: placements (NiAVObject worlds of due movers), skin palettes (the engine's palette update over bone worlds), shading rows, fade roots' bounds, camera-facing particles | NPC worlds and palettes (world pass), particle arrays (Particles), havok-node and animated objects | tail writers wait from the window's open to the group's completion; the window waits for writers in flight: 0.04 ms a window (at most 0.5) | **B3 records** for placements (published at each writer's end; rw-b3's collect mode, removed by cleanup-core, would come back for the actor-update, havok-node and animated writers) and **B4 back copies** for poses: palettes computed by CS from the back locals at the join (rw-b4 2.4), never from live worlds; a **particle record** (new: the particle job's per-system end publishes positions and sizes) |
| M5 | Main::Update's entry: CBPC's bone writes (plugin, main thread) | the same NPC bones' worlds in the world pass | tail writers wait (entry window), short | CBPC steps NPCs at `CSL1` (a plugin change), or CS skips CBPC bones in its back copy (rw-b4 2.3: they stay front-owned) |
| M6 | HDT-SMP at +0x9DC (plugin, main thread) | NPC bones | inside M1's window | SMP steps NPC systems at `CSL1` |
| M7 | Player3D (main tick): the player's world pass beside NPC world passes | a mount's world (riders) | the main thread joins when mounted | the mount's pose from its **B4 back copy** (or the rider updated at the join) |

Writers' side: about 30,000 of 400,000 writer scopes waited a run, 47 s of host-thread time, which stretches the tail but costs
the main thread nothing until it has not ended at the next lane pass (at 4 CPUs it often had not, section 4).

With M1-M4 published (B3 records for placements and bounds, B4 back copies for poses and palettes, new particle, light, face and
structure records), the window shrinks to nothing and the tail's writers never wait. M5-M6 need the plugins to step at `CSL1`.

## 7. Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`, AE unless marked, native Vulkan unless marked. Stages `rw-b5c` (restaged per build),
`rw-b5c-base` (60f28b29f), `rw-b5c-se` (SE), deleted at the end. "Uncapped" is `game.uncapped` with "Update Rate Cap" 0.

| Config | Label | Result |
|---|---|---|
| crowd-anim | `s1` | passed; the first overlap: list 4 wait 6.45 ms a step (the Havok step 5.7 ms) |
| crowd-anim, overlap off | `s1-off` | passed; list 4 normal: the overlap's own effect |
| crowd-anim, watch | `w1`, `w2`, `w3` | passed; `w2` found the step-time reader (78100), `w3` after the patch: only Non render-safe AI's argument read (unused) |
| crowd-anim, `CS_SIM_LANE_OVERLAP_DEBUG=1` | `d1` | passed; list 4 normal when joined at the lane tick (CPUs busy with another lead's build) |
| crowd-anim timing | `tA-*`, `tB-*`, `tC-*` | section 4 |
| pose-watch, capture, writer observe, uncapped | `c1-dP`, `c3-dP` | passed; worlds 35.6-35.9M / 0 mismatches, locals 1.78M / 0; 0 NPC roots written while reading |
| lane-tour, lane-tour2, uncapped | `c1-dT`, `c1-dT2` | passed (fast travel, loads, journal, Dragonsreach; joins 1 special in lane-tour2) |
| ragdolls, capture, uncapped | `c1-dR` | passed; 15 world mismatches (equipment after the pass, as rw-b4/rw-b5b) |
| stall-walk, capture, uncapped | `c1-dS`, `c2-dS`, `c3-dS1` | passed; 850-1,389 world mismatches, all CBPC bones (section 2.1); 0 with the join at the lane tick (`c3-dS1`) |
| first-person-switch, capture, uncapped | `c1-dF`, `c2-dF` | failed only `interior-shadow` lightness (the base and rw-b5b fail the same); CBPC bones as stall-walk |
| lane-combat, probe, uncapped | `c3-dC`, `c4-dC`, `c4-dC2` | `c3-dC` **hung** (open item 1); `c4-dC` and `c4-dC2` passed: hits 16-26 on the player, 43-76 on others, 11-15 by projectiles |

| pose-watch, capture, **lockstep** | `f1-L-pose-watch` | passed: worlds 37.5M / 0 mismatches, locals 1.91M / 0 |
| ragdolls, capture, **lockstep** | `f1-L-ragdolls` | passed: 14 of 19.3M worlds (equipment after the pass, as rw-b4), 0 locals |
| quick: d3d11, native Vulkan, native D3D12, guest (capped) | `f1-Q-*` | passed, all four |
| lane-combat, uncapped | `f1-dC3`, `f1-dC4` | passed: hits 24-29 on the player, 44-47 on others, 1-7 by projectiles |
| SE 1.5.97 quick, d3d11 and native Vulkan, uncapped (`*TerrainHelper.esp` added to the SE profile for the runs, restored after) | `se-d3d11`, `se-native-vulkan` | d3d11 passed; native ran the overlap (13 reads patched on SE, 154 overlapped steps, 153 joins at a pass start) and failed only its AE shot reference: SE's own scene behind CS's first-start dialog, as in rw-b5 and rw-b5b |
| `-DSC_UNITY_BUILD=OFF` | `build/NoUnity` | every changed file compiled alone, no warning (objects only, no link) |

## 8. Decisions made by the agent (to confirm)

1. **The tail is lists 5-7, not 4-7.** The Havok step and Ragdoll post physics stay in the lane pass (race 3); list 4's end
   waits for the main thread's head jobs, so lists 5-7's order is kept.
2. **Engine-wide jobs leave the tail for the main thread**, at their place in the lists (Garbage, Ref movement, Havok reset) or at
   the join (Post process, Face morphing, Post reset, Non render-safe AI's ProcessLists call and PostAIJobUpdate), run "as a job
   thread" with the lane step's time. SKSE tasks and the task queue drain up to one lane period later.
3. **CS's capture is protected by a read window that the tail's writers wait for**, not by snapshots (the user's later target,
   section 6). Gated per actor job, per Particles job and per Animated cell object update; the window opens at Main::Update's entry
   (for plugins) and at the housekeeping round robin, and closes at the copy group's completion.
4. **No overlap below 8 CPUs** (`CS_SIM_LANE_OVERLAP=force` overrides): measured worse at 4 CPUs (section 4).
5. **No overlap outside native** (d3d11 and guest render with the engine's own Main::DrawFrame, which reads what lists 5-7 write).
6. **The tail's frame-time reads are patched by instruction** (13 sites, both runtimes, found by scanning with counts), thread-aware
   (the main thread keeps the globals).
7. **The join is the sync point**: NPC generation and `CSL1` step there, not at the lane pass's frame-job wait.
8. **The TexcoordOffset buffer flips once a lane step** when decoupled (a defect fix of rw-b5's lane); DCLF's texture transform
   frame start keeps its values between steps.
9. **MainTick callbacks that change engine state wait for a tick without a tail** (`AddIdle`), rather than joining the tail.
10. **A mounted player joins the tail** before its 3D update (the mount is in the world pass).
11. **The base is 60f28b29f's /O2 build from the main checkout** (stage `rw-b5c-base`).

## 9. Open items and risks

1. **One hang in seven lane-combat runs** (`c3-dC`, under 16 of 16 CPUs busy with another lead's build): the main thread waited in
   the projectile update's job list (AE 1407e3290, Main::Update +0x2F3, a lane pass after its join) with every host thread idle and
   the serving thread at list 1's end (normal). No tail code was on any stack. Four reruns passed. Unexplained; the dump is in the
   run folder (`CommunityShaders-Hang-20261130-133722.dmp`). A lost dispatch in `Scheduling::EngineJobs` beside more concurrent
   lists is the first suspect.
2. **Node world passes on other threads while CS reads**: 90-222 a run, not NPC roots, callers listed in 2.1; to name per caller
   before the snapshot work.
3. **The Havok step is 1.5x longer at 80 bandits with the overlap** (1.8 against 1.2 ms a step). The step-time race was one cause
   (5.7 ms before the patch); something else may still feed the step (keyframed bodies set at another time relative to the step, the
   join's PostAIJobUpdate after Animated cell object update instead of before it).
4. **The remaining fall** (section 5): the Havok step, CS's per-NPC capture, the physics plugins.
5. **Plugins**: CBPC and HDT-SMP write NPC bones on main passes beside the tail; the windows keep them apart from the tail's writers,
   but their order against the NPC world pass changed within a step. `CSL1` is the fix on their side.
6. **SKSE tasks and Papyrus post-render calls** drain at the join, up to one lane period later.
7. **4 CPUs**: no overlap; the lane there is rw-b5's multiplexed one.

## Proposed decision-log line

305 (or next). **rw-b5c: the overlapped lane** ([rw-b5c.md](rw-b5c.md)). In native with 8 or more CPUs, a decoupled lane pass waits
only for list 4 (the Havok step, kept for the world lock); lists 5-7 run beside the main passes and are joined at the next lane pass
or at a pass start that finds them done, which is the sync point. Engine-wide jobs leave the tail for the main thread (Garbage, Ref
movement and Havok reset at list 4's end; Post process, PostAIJobUpdate, Face morphing and Post reset at the join; Poll controls on
the main thread every pass); CS's capture is protected by a read window that the tail's writers (actor world pass jobs, Particles,
Animated cell object update) wait for; the stage reset is kept while a tail runs; 13 frame-time reads in the tail are patched to the
lane step's copies, among them a new one (the keyframed-body drive's Havok step time, AE 78100) that had made the Havok step 6x
slower. The TexcoordOffset buffer flips once a lane step and DCLF reads texture transforms once a step. crowd-anim 16 CPUs: 380-383
against 341-348 main iterations a second at 80 bandits; the fall from 0 to 80 is still about a third (the Havok step in the lane
pass, CS's per-NPC capture, physics plugins). Section 6 lists where CS's live reads still join the lanes, for the snapshot round.
