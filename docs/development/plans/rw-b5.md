# rw-b5: the simulation lane (B5)

Lead `rw-b5`, branch `rw/b5` (org_integration 6ce57542e), worktree `org-port-worktrees/rw-b5`. /O2 builds (`build/Opt`: the
Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080. Spec:
[read-window-elimination.md](read-window-elimination.md) 3.3, B5 and Q6-Q10. Follows [rw-b4.md](rw-b4.md). Ids are Address
Library ids, SE / AE. Marks: **[V]** verified (decompile, disassembly or a run, cited), **[I]** inferred.

## Summary

- **Done: the lane, decoupled by default** (`Simulation::Lane`, `src/Simulation/Lane.{h,cpp}`). Every Main::Update is a pass. Every
  unpaused pass runs the **main iteration**: the input poll, `PlayerCharacter::Update` and the camera, the player's movement,
  animation and 3D update on the main thread, the cull, the UI pump, CS's capture and publish. **Lane passes**, at a fixed rate (a
  setting, 60 Hz), also start the frame jobs (NPC AI, movement, animation, ragdolls, Havok, the world pass, Papyrus, the task pool,
  SKSE tasks, face morphs) and run Main::Update's NPC and world calls, with the time since the last lane step in the engine's timer
  for their span. The sync point is the frame-job wait of a lane pass; it sends the SKSE message 'CSL1' "simulation step published".
- **The shape is multiplexed, not overlapped** (section 1.1): the lane step runs on the main thread's time, once a lane period,
  instead of every iteration, so nothing runs beside anything it did not run beside before and every engine and plugin contract
  holds. The overlapped lane is the handoff (section 8).
- **Lockstep** (the menu's opt-out, Settings > Simulation) passes every hook through: B4's identity checks hold (0 world and local
  mismatches outside rw-b4's known equipment writes) and the crowd rates match 6ce57542e.
- **Numbers** (crowd-anim, /O2, no build running): main iterations 471 / 364 / 293 a second at 0 / 40 / 80 bandits against the
  base's 291 / 210 / 161 at 16 CPUs, and 306 / 189 / 109 against 180 / 117 / 80 at 4 CPUs; the median time between main iterations
  at 80 bandits 2.6 ms against 6.1. NPC poses change 60 times a second, the player's every pass (pose-watch). The main rate still
  falls with the crowd (-38% at 16 CPUs against the base's -45%): the lane pass grows, and so does CS's own per-NPC capture on
  main-only passes (open item 1).
- **Correctness**: combat (hits on the player, projectiles, ragdolls), a save and its load, cocs, the journal, first and third
  person, pose-watch, stall-walk passed decoupled. The tour found one fatal (an unrouted publish adopted by the render thread when
  a pausing menu opened on a main-only pass), fixed for every mode (`bfea6f1a5`).
- **CBPC and HDT-SMP** run unchanged in decoupled mode, no fallback (section 4, decision 5).

## 1. Design

### 1.1 What the user asked for, and the shape chosen

The goal: the main thread (input, player, camera, UI, CS's capture) iterates at its own rate; NPC simulation (animation, AI,
movement, Havok, the world pass, face morphs) runs on a lane at a fixed rate, 60 Hz by default, configurable; decoupled by
default with a lockstep opt-out; a "simulation step published" SKSE message at the sync point.

Main::Update stays the one entry the engine and the plugins know. Each call of it is now a **pass**. Every unpaused pass runs the
**main iteration**; a pass runs the **lane step** too when the lane is due (the lane's accumulated real time reaches its period,
less half a pass). A pass without the lane step is **main-only**: it starts no frame jobs, so the serving thread's seven lists do
not run, and Main::Update's own lane call sites are skipped.

| Part | Runs | Delta | What |
|---|---|---|---|
| Main iteration | every unpaused pass | the pass's own (`BSTimer.delta`) | input poll; `PlayerCharacter::Update` and the camera (Main::UpdatePlayer); the player's movement (SE 36359 / AE 37350) and animation (SE 40358 / AE 41371) inline after it; the cull; the UI pump (the engine's own main-thread pump when no frame jobs run); CS's capture, game frame and publish; the player's 3D update (SE 39446 / AE 40522) and equip queue (SE 38789 / AE 39814) after the frame-job wait; UpdateTimeManager; the save/load manager, the calendar, the view distance, impacts, the AI clock (before the frame jobs start) |
| Lane step | lane passes | the time since the last lane step (clamped to 1/6 s, the engine's own clamp) | the serving thread's lists without the player's parts (NPC AI, movement, animation, ragdolls, the Havok step, Cell animations, the NPC world pass in Non render-safe AI, Papyrus, the task pool and SKSE tasks, IO completions, face morphs); Main::Update's NPC and world calls: projectiles and their finalize, hazards, magic casters, the process-list group (level checks and queues), the grid, temp effects and temp nodes, interface effects, screen splatter, the ImageSpace block, BSTreeManager |
| Sync point | lane passes, at the frame-job wait's return (MainTick, first) | | the lane's jobs, task pool and SKSE tasks are done; CS sends `kSimulationStepPublished` |

Why this shape and not the overlapped lane of the plan (the lane's jobs on the host threads beside main iterations, with B4's
back copy at the sync point): the overlap puts engine game logic beside engine game logic for the first time (the player update
beside NPC AI, Papyrus and the task pool; the capture beside the lane's writers; the grid beside actor updates). Each of those is
a race to remove first, and the capture would need splitting into main and lane parts. The multiplexed lane keeps every engine
and plugin contract (one chain per lane step, the stage events, the mask, the task pool's drain, Papyrus' pumps, SKSE tasks) and
needs no versioning: nothing runs beside anything it did not run beside before. It is the base the overlap builds on: the
classification of Main::Update's calls, the two clocks, the player's parts on the main thread, the sync point and the message.
Its limit: the lane step still runs on the main thread's time (its joins W3 and W6), so the main rate still falls with the NPC
count, by about the lane rate over the main rate of today's slope. Section 7 is the handoff for the overlap.

### 1.2 Two clocks

The engine has one frame delta (BSTimer at SE 523657 / AE 410196: `delta` +0x18, `realTimeDelta` +0x1C), read live by the
frame jobs and by most of Main::Update. UpdateTimeManager (SE 35574 / AE 36577) computes it from the clock at the end of a pass,
for the next. The lane:

- adds each pass's delta to the lane's accumulator at the pass's start (the dynamic lists' clear, Main::Update's first unpaused
  call, SE 35565 +0x281 / AE 36564 +0x29A);
- on a lane pass, runs the player's main iteration there first (Main::UpdatePlayer, movement, animation, with the pass's delta),
  then writes the lane step's time into `delta`, `realTimeDelta`, `Main::QFrameAnimTime` (SE 516940 / AE 403447) and the Havok
  world (`bhkWorld::SetFrameDelta`, SE 76017 / AE 77850, as UpdateTimeManager calls it), then lets the frame jobs start;
- skips UpdateTimeManager at its call (SE +0x5E3 / AE +0xAA8) in decoupled passes and runs it after the frame-job wait, so the
  lane's late lists never read the next pass's delta; before it, the pass's own delta is put back for the player's 3D update.

Every system steps by exactly one of the clocks, so no time is counted twice: main-class calls before the frame jobs start see
the pass's delta (the calendar, the AI clock at +0x282, the UV flip, the view distance); lane-class calls see the lane's.
Main-class readers after that point: the shader timers' callback (SE 527658 / AE 414570, `Main::GetShaderTimerValue`) is
wrapped so its deltas (timers 1 and 3) are the pass's on lane passes (the wind timer accumulates timer 1 every pass); CS's own
readers (the snapshot's `gameDelta`, Sky Sync's fade, Light Limit Fix's local shadows, ORG volumetric lighting's noise scroll)
read `Simulation::Lane::FrameSeconds()`. The rest after that point are lane-class and skipped on main-only passes.

### 1.3 The player's parts of the frame jobs

From the player map (b5-re-player, [V] on both runtimes, the same offsets):

| Part | In the lists | Suppressed in decoupled passes | Run on the main thread |
|---|---|---|---|
| Animation | "Player animation" (SE 38099 / AE 39055): foot IK DB reset, then a tail jump to SE 40358 / AE 41371 at +0x1B | the tail jump (the reset is global, kept on the lane) | after Main::UpdatePlayer, `41371(ProcessLists)` (its own gate +0x1E6, delta x player multiplier) |
| Movement | the movement queue (SE 40296 / AE 41306) queues UpdatePlayerMovementJob (SE 40429 / AE 41445) | the QueueJob call (SE +0x185 / AE +0x189) | `37350(player, delta x VATS::GetPlayerTimeMultiplier)` when `currentProcess` and ProcessLists +0x1E5 |
| 3D update | Non render-safe AI (SE 38133 / AE 39089): SE 39446 / AE 40522 at SE +0x183 / AE +0x19B, the equip queue at SE +0x196 / AE +0x1AE | both calls | after the frame-job wait: the world-pass counter up (SE 40365 / AE 41379), 40522 with its stage-7 wait (+0xA1) skipped, the equip queue, the counter down |
| Pick reference, auto aim | list 3 | not suppressed: they stay lane-class | |

The 3D update runs after the capture, as Non render-safe AI does after the engine's draw, so the capture keeps vanilla's pairing
of the camera with the body (rel-judder, decision 280). The player's root local (`UpdateActor3DPosition`, SE 39664 / AE 40751)
is written inside 40522. The behaviour graph's step listener deduplicates (SE 76090 / AE 77924), so several player animation
updates between two Havok steps register the graph once.

### 1.4 What a main-only pass does not do, and the call sites it skips

The engine already runs Main::Update with no frame jobs (paused updates); a main-only pass is that state unpaused. W2, the
DrawFrame UI wait and CS's game-frame UI wait test the serving state and skip themselves; WaitForFrameJobs returns at once;
`ShouldUseTaskQueue` returns false, so a 3D edit from the main thread is applied at once (nothing else runs); the UI pump runs on
the main thread (+0xA8A). W1 (`WaitForJobTask(0,0x18)`, SE +0x2CC / AE +0x2E7) is gated only by the unpaused flag and would hang:
it is skipped. The input poll: Camera Latency Fix's early poll polls on every main-only pass (whatever its setting, and without
its job-skip token); without Camera Latency Fix the lane polls before Main::UpdatePlayer.

Main::Update call sites (from b5-re-mainupdate, every call checked as `E8 rel32` at install; a site that is not is logged and the
lane stays in lockstep):

| Site | SE 35565 + | AE 36564 + | Class |
|---|---|---|---|
| the dynamic lists' clear (SE 34555 / AE 35410) | 0x281 | 0x29A | lane; the pass's decision point |
| StartFrameJobs (SE 34553 / AE 35408) | 0x286 | 0x29F | lane |
| Main::UpdatePlayer (SE 35578 / AE 36581) | 0x28E | 0x2A7 | main (moved before the frame jobs on lane passes) |
| BSTreeManager::Update (SE 26497 / AE 27093) | 0x2BB | 0x2D6 | lane |
| W1 `WaitForJobTask(0, 0x18)` | 0x2CC | 0x2E7 | lane (would hang) |
| projectiles, hazards, magic casters (SE 42911, 42778, 33909 / AE 44091, 43946, 34706) | 0x2D8, 0x2E4, 0x2F0 | 0x2F3, 0x2FF, 0x30B | lane |
| the ImageSpace block | 0x31A (SE 35581, whole) | 0x325 (the menu test, made "open") | lane |
| screen splatter (SE 16173 / AE 16405) | 0x3EF | 0x72D | lane |
| interface effects (SE 40377 / AE 41391) | 0x403 | 0x741 | lane |
| the process-list group | 0x446 (SE 35569) | 0x7B2, 0x7BE, 0x7CA, 0x7D6, 0x7E2, 0x7EE | lane |
| the grid (SE 13148 / AE 13288) | 0x47B | 0x825 | lane |
| temp effects, pending projectiles, temp nodes (SE 40376, 42914, 13152 / AE 41390, 44094, 13292) | 0x53C, 0x548, 0x554 | 0x8E6, 0x8F2, 0x8FE | lane |
| UpdateTimeManager | 0x5E3 | 0xAA8 | main, deferred to the frame-job wait in decoupled passes |

Everything else is main or harmless on every pass (the stage reset, the save/load manager, the cull, the decal manager, the
housekeeping round robin, the queued re-parenting, the console queue, DrawFrame).

### 1.5 Lockstep

`Simulation::Lane::Mode::Lockstep` (the menu's "Decouple NPC Simulation" off, or `CS_SIM_LANE=lockstep`): every pass is a lane
pass and every hook passes through; the message is sent at every frame-job pass. The same holds on runtimes other than AE
1.6.1170 and SE 1.5.97, in VR, and when a site's bytes are not the engine's.

## 2. Settings, the message and the switches

- Menu: Settings, General, "Simulation": "Decouple NPC Simulation" (default on) and "NPC Simulation Rate" (20-240 Hz, default
  60), keys `menu.advanced.simulation*` and `menu.settings.nav_simulation` / `desc_simulation`. Saved in the core settings as
  `Advanced."Simulation Lane" = { Mode = "Decoupled" | "Lockstep", Rate = 60 }`.
- Switches: `CS_SIM_LANE=lockstep|decoupled` and `CS_SIM_LANE_RATE` override the settings (tests); `CS_SIM_LANE_PROBE=1` counts
  hit events (on the player, on others, by the player, by projectiles) for the correctness tour.
- The message: SKSE messaging, sender "CommunityShaders", type `0x43534C31` ('CSL1'), data `Simulation::Lane::SimulationStepPublished`
  (`src/Simulation/Lane.h`): version 1, decoupled, the step's index, its game and real seconds. Main thread, at the sync point.
- Lines: `[Lane] installed`, `[Lane] window:` every 10 s (passes, lane steps and main-only passes a second, the lane step's
  length, the pass's length), `[Lane] totals` at the exit step.

## 3. Slices

1. **The split, in lockstep** (`00f37b4f0`): `Simulation::Lane` with every hook passing through, the settings, the switches, the
   message at every frame-job pass. Identity: the B4 checks with `CS_POSE_BACK=capture` in lockstep (section 5).
2. **Decoupled** (same commit, the default): main-only passes, the two clocks, the player's parts on the main thread, the deferred
   time manager (with the engine's frame-time smoothing off for it: it drops the longest of its last samples, and decoupled passes
   alternate short and long, so the smoothed deltas summed to about 87% of the wall clock in the first crowd run, `b5c1`).
3. **Menu** (`67ebfcec4`), **configs** (`3d587024b`, `a30b8f44a`), and a **fix found by the tour** (`bfea6f1a5`): a pausing menu
   opened by the main thread's UI pump on a main-only pass made the render thread adopt an unrouted snapshot (fatal "the adopted
   snapshot has no routed frame payload"). The unrouted publish now parks the render thread first; the race existed before (the
   unrouted publish came before Main::DrawFrame's own park) but needed a pause to start between the capture and the publish.

## 4. rw-b4's blockers, resolved for this shape

| # | Blocker (rw-b4 section 8) | Resolution in the multiplexed lane | Left for the overlapped lane |
|---|---|---|---|
| 1 | Main::Update's own NPC work (projectiles +0x2F3/+0x8F2, effects) | lane-class call sites, skipped on main-only passes; they run on lane passes with the lane's delta. Projectiles fired by the player on a main-only pass are created there (no frame jobs: their 3D attaches at once) and fly on the lane (the tour's and the combat run's Firebolts and arrows hit) | the projectile update beside the main iteration |
| 2 | The shared Havok world and its lock | the step runs only inside a lane pass; the player's controller integrates on the main thread before the frame jobs start or on a main-only pass, so never beside the step. The behaviour graph listener deduplicates, so the player's several animation updates between two steps register once (b5-re-player 7) | the step beside the main iteration takes the write lock for its length |
| 3 | CBPC and HDT-SMP on the main loop | both run on every pass, as they do today at the same main rate: CBPC at Main::Update's entry writes NPC locals that the NPCs' next world pass (a lane pass) picks up; SMP's frame event reads bones after every pass, its delta is the next pass's own (the deferred time manager). Both loaded in every test run (`hdtsmp64.log`, `CBPC-Collision.log`), no fault. No per-plugin fallback was needed. Open: an NPC with an SMP system reads its anchors moving once a lane step, so its kinematic velocities are zero, then two to six passes' worth (rw-b4's jitter, inferred); no test NPC wears SMP physics | SMP could step NPC systems at the `CSL1` message |
| 4 | The world pass's cost at the sync point | it stays in Non render-safe AI, on the lane pass, as today; nothing moves to the main thread | the fan-out at the sync point (B4 2.4) |
| 5 | Lane-created projectiles (arrow release, spell fire) | the animation events run in the lane's frame jobs, as today (one step) | queue to the sync point |
| 6 | Direct state writes (equips, get-up, shader refresh) | in the lane's frame jobs, as today; the player's equip queue runs on the main thread after the frame-job wait | |
| 7 | Rare world-pass callers | unchanged: they run where they run today, with nothing beside them | |
| 8 | The clocks | `gFrameCounter` and CS's stamps step per pass (CS's copy group end), so the visibility stamp compares a capture's stamp with the next pass's counter, as before. `NiUpdateData.time` (the animation clock) steps in list 4, so per lane step; the player's 3D update reads it, so its controllers (enchantment shaders, effect controllers) step at the lane rate | per-pass counter versus per-step counter, once the capture splits |
| 9 | The mask's 31 bits | no new thread takes a bit: the lane uses the existing host threads and the main thread | lane threads |

What still runs at the lane rate only, by design or as a known cost: the HUD's menu advance (UI::AdvanceMenus runs in the UI job;
the main-only pass only pumps messages), the sky, grass and shared particles (B2's per-iteration jobs run at the frame-job wait of a
lane pass), Papyrus, SKSE tasks and the task pool, face morphs (the player's head too), the pick reference and auto aim,
interface effects, screen splatter and the ImageSpace block. NPC poses change once a lane step (no display interpolation yet).

## 5. Identity in lockstep

`CS_SIM_LANE=lockstep`, B4's `CS_POSE_BACK=capture`, native Vulkan, capped at 60 (the configs' default):

| Run | Label | B4's checks | Lane |
|---|---|---|---|
| pose-watch | `b5L-pose-watch` | worlds 37.7M / 0 mismatched, locals 1.91M / 0 | 1,747 passes, all lane steps, 0 sites skipped, 0 player parts skipped |
| ragdolls | `b5L-ragdolls` | worlds 19.5M / 16 (equipment attached after the pass, as rw-b4's 15), locals 1.71M / 0 | 0 skipped |
| first-person-switch | `b5L-first-person-switch` | worlds 66.2M / 0, locals 2.92M / 0 | 0 skipped |
| stall-walk | `b5L-stall-walk` | passed | 0 skipped |

first-person-switch fails its shot references in lockstep and on the base alike (`b5B-fps`, 6ce57542e: first-shadow and an
interior shot 40-50 brighter than the references, the first-person weapon drawn black): the sync 18 default packs and the black far
field fog-vl fixes. Not the lane's. Lockstep's crowd rates match the base within run noise (section 6).

## 6. Measurements

/O2, native Vulkan, `crowd-anim` (stall probe on, uncapped, 40 and 80 melee bandits placed), back to back, no build running (the
other leads held their builds), stages `rw-b5` (a30b8f44a) and `rw-b5-base` (6ce57542e's build from the main checkout, with the
same shaders and DLLs). Rates are Main::Update passes a second (main iterations) over the 10 s after each mark; the interval is
the time between two passes' ends; WFJ is the mean frame-job wait per pass. `seg.py` (scratchpad) reads `stall-updates.csv`.

| 16 CPUs | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| base 6ce57542e (`t-base-16`) | 291/s, p50 3.40 ms, p99 4.33 | 210/s, 4.67, 6.32 | 161/s, 6.08, 8.31 | -45% |
| lockstep (`t-lock-16`) | 310/s, 3.12, 4.21 | 216/s, 4.50, 6.33 | 156/s, 6.26, 8.65 | -50% |
| decoupled (`t-dec-16`) | 471/s, 1.72, 5.67 | 364/s, 2.19, 6.47 | 293/s, 2.60, 7.97 | -38% |
| ... lane passes / main-only passes | 60/s at 4.82 ms / 1.72 ms | 60/s, 5.70 / 2.16 | 60/s, 6.91 / 2.51 | |

| 4 CPUs (`run.affinity=4`) | n0 | n40 | n80 | n0 -> n80 |
|---|---|---|---|---|
| base (`t-base-4`) | 180/s, p50 5.52 ms, p99 7.54 | 117/s, 8.40, 11.65 | 80/s, 12.44, 18.32 | -56% |
| lockstep (`t-lock-4`) | 176/s, 5.66, 7.80 | 119/s, 8.21, 12.50 | 90/s, 11.05, 14.86 | -49% |
| decoupled (`t-dec-4`) | 306/s, 2.27, 8.83 | 189/s, 3.69, 12.28 | 109/s, 10.69, 16.91 | -64% |
| ... lane passes / main-only passes | 60/s at 7.54 ms / 2.22 ms | 61/s, 9.60 / 3.22 | 67/s, 12.29 / 4.21 | |

Reading:

- **The main rate is 1.6-1.8x the base's at 16 CPUs at every crowd size, and the median interval between two main iterations is
  2.6 ms at 80 bandits against 6.1 ms.** The main rate still falls with the crowd, less than the base's at 16 CPUs (-38% against
  -45%), more at 4 CPUs (the lane pass is 12.3 ms of every 15 ms there).
- What is left of the fall, at 16 CPUs from n0 to n80: the lane pass grows by 2.1 ms (60 a second: 12.6% of the main thread's
  time), and the **main-only pass grows by 0.8 ms**: CS's own capture and game frame (Main::DrawFrame's thunk 0.94 -> 1.45 ms;
  `cs.capture` 0.19 -> 0.50, `cs.game_frame` 0.64 -> 0.83) and the copy group's sampling at the frame-job wait. They read every
  NPC on every pass although NPCs change only on lane passes. At 4 CPUs the main-only pass grows 2.2 -> 4.2 ms. This is the next
  lever (open item 1), then the overlapped lane (section 8).
- The p99 interval is the lane pass (5.7-8 ms at 16 CPUs): a main iteration waits for a lane step at most once a lane period,
  instead of every iteration.
- NPC animation at the lane rate (`b5D-pose-watch`, decoupled, uncapped): the player's local and world changed in all 375 passes a
  second, the NPC's in 60 a second, the NPC's longest unchanged time 19.5-19.8 ms: smooth at 60 Hz, no gaps.
- Look latency (`latency-look`, uncapped, `stall.py`): poll to Present p50 19.7 ms decoupled against 19.0 lockstep, p99 70 both.
  The renders were at 60 Hz in these background runs, and late look already moves the camera at the render rate, so the look path
  does not change. The input that decoupling speeds up is the player's movement and actions (PlayerCharacter::Update and movement
  every pass).
- Lockstep against base: within run noise (16 CPUs 310/216/156 against 291/210/161; 4 CPUs 176/119/90 against 180/117/80).

## 7. Correctness tour

Decoupled unless marked, uncapped (`game.uncapped`, "Update Rate Cap" 0: at the default cap of 60 every pass is a lane pass),
native Vulkan, `CS_TEST_BACKGROUND=1`. Shots looked at.

| Run | Label | Result |
|---|---|---|
| combat (`lane-combat`: the save's guard fight, 10 placed bandits with combat AI, three Firebolt casts, `killall`) | `b5D-combat` | passed; hits 17 on the player, 64 on others, 1 by a projectile; the shot shows the bandits attacking and arrows in the player; ragdolls after `killall`. Lockstep (`b5L-combat`): 27 / 34 / 1, the same kind of fight |
| tour (`lane-tour`: first-person walk, third-person walk, the journal, save, load, coc Dragonsreach, coc Whiterun) | `b5D-tour` | the first config shot the loads inside their loading screens (fixed: shots by elapsed time) |
| tour | `b5-tour-decoupled` | **fatal**: "the adopted snapshot has no routed frame payload" at the journal (fixed, `bfea6f1a5`, section 3) |
| tour, after the fix | `b5-tour-d1`, `b5-tour-d2` | passed twice; the load restores the scene, the guard follows the player into Dragonsreach, Whiterun after the coc |
| tour, lockstep | `b5-tour-lockstep` | passed |
| pose-watch, ragdolls, stall-walk with `CS_POSE_BACK=capture` | `b5D-*` | passed; pose-watch 0 / 36.3M world and 0 / 1.93M local mismatches (13,321 passes: 1,680 lane steps, 11,641 main-only) |
| first-person-switch | `b5D-first-person-switch` | fails the same shot references as the base (section 5); the first-person body, weapon and camera agree with the base's shots |
| crowd-anim at 16 and 4 CPUs | `b5c1`, `t-dec-*` | passed (section 6) |

Dialogue was not driven (the harness has no dialogue step); its menu pauses like the journal, which the tour covers, and the
dialogue camera reads the NPC's head (the front, as today). Fast travel was approximated by `coc` (the same loading screen and grid
reset).

## 8. Handoff: the overlapped lane

The multiplexed lane decouples the rates but still runs each lane step on the main thread's time. The next stage overlaps the lane
step's frame jobs with the main-only passes that follow it, joining them at the next lane pass's start. The races it has to remove:

1. **CS's capture beside the lane's writers.** A main-only pass captures (DCLF's sampling reads NPC palettes and placements) while
   Non render-safe AI writes NPC worlds. It needs B3's published records for NPCs (collect, not read) or B4's redirect with the
   world pass moved to the sync point (rw-b4 2.4), so main-only passes read a front that only the sync point changes. The same
   change removes the main-only pass's per-NPC cost (open item 1).
2. **The player's update beside NPC AI, Papyrus and the task pool.** Papyrus' pumps and the task pool (with SKSE tasks) run in lists
   3, 4 and 6; they must move to the sync point (main-loop 1.5-1.8), or the player's update must not run beside them.
3. **The Havok step beside the player's controller.** The step holds the world's write lock for its length; the player's
   controller casts take the read side and would wait (about 1 ms at 4 CPUs).
4. **Main::Update's main-class calls beside the lists**: the cull and the scene graph's upkeep beside the NPC world pass; the stage
   reset at +0x3E (it must not reset events the lane still waits on: version them, or skip the reset while the lane runs).
5. **The delta global**: the lane's jobs read `BSTimer.delta` live; with overlap, main-only passes need theirs elsewhere (the
   player's parts take it as an argument or read it once at their start, so they can be given it explicitly).

## Runs

/O2 (`build/Opt`), `CS_TEST_BACKGROUND=1`, AE unless marked. Stages `rw-b5` (the branch), `rw-b5-base` (6ce57542e) and `rw-b5-se`
(SE), deleted at the end. The SE profile's `*TerrainHelper.esp` line was added for the SE runs and the file restored after.

| Config | Mode | Label | Result |
|---|---|---|---|
| native-vulkan quick | decoupled, capped | `b5q1` | passed functionally; every pass a lane pass at the cap of 60 |
| native-vulkan crowd-anim | decoupled | `b5c1` | passed (CPUs shared with builds); showed the smoothed deltas' 13% shortfall (fixed) |
| pose-watch, ragdolls, first-person-switch, stall-walk, `CS_POSE_BACK=capture` | lockstep | `b5L-*` | section 5 |
| first-person-switch, `CS_POSE_BACK=capture` | base 6ce57542e | `b5B-fps` (twice) | fails the same shots as the branch |
| pose-watch, ragdolls, first-person-switch, stall-walk, capture, uncapped | decoupled | `b5D-*` | section 7 |
| lane-combat, uncapped | decoupled / lockstep | `b5D-combat` / `b5L-combat` | passed both |
| lane-tour, uncapped | decoupled | `b5D-tour`, `b5-tour-decoupled`, `b5-tour-d1`, `b5-tour-d2` | config fix, fatal (fixed), passed, passed |
| lane-tour, uncapped | lockstep | `b5-tour-lockstep` | passed |
| crowd-anim, 16 and 4 CPUs | decoupled / lockstep / base | `t-dec-*`, `t-lock-*`, `t-base-*` | section 6; no build running, `cpu_load` clean |
| latency-look, uncapped, stall probe | decoupled / lockstep | `t-lat-decoupled`, `t-lat-lockstep` | section 6 |
| SE d3d11 boot (shader compile), d3d11, native-vulkan, guest quick, uncapped updates | decoupled | `se-warm`, `se-d3d11`, `se-native-vulkan`, `se-guest` | d3d11 passed; native and guest failed only their AE shot references (SE's own scene behind CS's first-start dialog); native ran 1,765 main-only passes of 1,943. The first SE attempts timed out compiling SE's shaders |
| SE native-vulkan quick, uncapped | decoupled | `se-native-vulkan-u` | the lane ran 60 s at 403-439 passes and 59-60 lane steps a second, no fault; the harness's shot was not saved within 60 s (open item 8) |

## Decisions made by the agent (to confirm)

1. **A multiplexed lane first, not the overlapped one.** Every pass runs the main iteration; lane passes also run the lane step,
   serially. It keeps every engine and plugin contract, needs no versioned state, and gives the user's split of rates now; the
   overlap is section 8. Q8 (which NPCs stay in lockstep): none, since nothing runs beside anything new; per-NPC lockstep becomes a
   question with the overlap.
2. **The player is the main iteration**: Main::UpdatePlayer, movement, animation and the 3D update run every pass on the main
   thread; their parts in the frame jobs are skipped in decoupled passes. The 3D update runs after the capture, as Non render-safe
   AI did, to keep the camera-to-body pairing.
3. **Two clocks through the engine's own globals**: the lane's delta is written into `BSTimer.delta`, `realTimeDelta`,
   `QFrameAnimTime` and the Havok world for the lane's span; UpdateTimeManager runs after the frame-job wait in decoupled passes,
   without frame-time smoothing. Each system steps by exactly one clock (section 1.2).
4. **Visual systems in Main::Update that integrate the delta after the frame jobs start are lane-class** (BSTreeManager, the
   ImageSpace block, screen splatter, interface effects): they step at the lane rate with the lane's delta rather than twice.
5. **CBPC and HDT-SMP: no fallback.** Both run every pass as today and need nothing from CS; the step message is there for SMP to
   step NPC systems at the lane rate. This follows the user's decision over rw-b4's lockstep suggestion.
6. **A failed site check leaves the lane in lockstep** (logged) rather than a fatal: decoupling is an optimisation.
7. **The message type is 'CSL1'** (`0x43534C31`), version 1, also sent in lockstep (every frame-job pass is a step there).
8. **The base is 6ce57542e's build from the main checkout** (built at 01:39 after the merge; the checkout had moved on to
   bd5a83190, which changed only shaders and docs, so the base stage carries the branch's shaders).
9. **The non-unity build**: no file this round touched is in a unity batch (only `src/Features/DrawcallLimitFix` and
   `src/RenderGraph` are batched), so the /O2 build already compiled each of them alone; no separate `-DSC_UNITY_BUILD=OFF` build was
   made.

## Open items

1. **CS's per-NPC work on main-only passes** (capture, game frame, the copy group's sampling): it is the 0.8 ms growth of a
   main-only pass from 0 to 80 bandits at 16 CPUs, 2 ms at 4 CPUs. NPCs change only on lane passes, so their rows can be repeated.
   It is the biggest lever left for "the main rate no longer falls with NPC count" short of the overlap.
2. **The overlapped lane** (section 8).
3. **NPC display interpolation** between the last two lane steps (plan 3.3), so NPCs move at the render rate.
4. **SMP on NPCs** with physics systems: not seen in a run (no such NPC in the test scenes); their kinematic anchors move once a
   lane step.
5. **What steps at the lane rate**: the HUD's menu advance, sky, grass, shared particles, interface effects, screen splatter,
   ImageSpace modifiers, the player's face morph and the player's controllers on the animation clock. Each can move to the main
   iteration with its own delta if a test shows it matters.
6. **Dialogue** is not driven by a test.
7. **The lane rate near the main rate**: with passes longer than half the period every pass is a lane pass (lockstep in effect);
   at 4 CPUs and 80 bandits 67 of 109 passes a second were lane passes.
8. **SE uncapped shot**: `se-native-vulkan-u`'s first shot was not saved within 60 s while the lane ran normally; the capped SE
   runs saved theirs. Not investigated (SE's first-start dialog was up in every SE run).

## Proposed decision-log line

302 (or next). **rw-b5: the simulation lane, multiplexed, decoupled by default** ([rw-b5.md](rw-b5.md)). `Simulation::Lane`
splits Main::Update into passes: every unpaused pass runs the main iteration (input, the player's update, movement, animation and
3D on the main thread, camera, cull, UI pump, CS's capture and publish), and lane passes at a fixed rate (a setting, 60 Hz) also run
the frame jobs and Main::Update's NPC and world calls with the lane's own delta written into the engine's timer for their span; the
sync point (the frame-job wait of a lane pass) sends the SKSE message 'CSL1' "simulation step published". Lockstep (the menu's
opt-out) passes every hook through: B4's identity checks hold (0 mismatches) and the rates match 6ce57542e. Decoupled, crowd-anim:
main iterations 471 / 364 / 293 a second at 0 / 40 / 80 bandits against the base's 291 / 210 / 161 (16 CPUs), 306 / 189 / 109
against 180 / 117 / 80 (4 CPUs); NPC poses change 60 times a second, the player's every pass. CBPC and HDT-SMP run unchanged, no
fallback. What is left of the fall with the NPC count is CS's per-NPC capture on main-only passes and the lane pass itself; the
overlapped lane is the next stage.
