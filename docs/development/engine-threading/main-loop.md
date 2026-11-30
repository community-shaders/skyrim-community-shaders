# Engine threading map: the main loop and the task systems

Mapper `map-mainloop`, 2026-11-29, for lead `re-readwindow`. Runtimes: SE 1.5.97 and AE 1.6.1170. Ids are Address Library ids,
written `SE id / AE id`. Addresses are AE unless marked SE. Each claim is marked **[V-ghidra]** (read in Ghidra this round),
**[V-doc]** (verified by an earlier lead, cited), **[V-code]** (read in CS's code), **[V-meas]** (measured), or **[I]** (inferred).

> **CS's side has changed since this map.** It describes CS at org_integration d1c48b7c6. Stage A replaced the engine-read
> window, its leases, `WindowWriters` and the close's wait with one copy group per update that starts at the render-safe
> barrier and whose end signals stages 5-9 (`Snapshot::CopyGroup`, [../plans/rw-stagea.md](../plans/rw-stagea.md), decision
> 295). The post-render list's Sky, Shared particles and Update grass jobs run on the main thread at the frame-job wait
> ([../plans/rw-b2.md](../plans/rw-b2.md)), and the simulation lane splits Main::Update into passes
> ([../plans/rw-b5.md](../plans/rw-b5.md)). The engine's side is unchanged.

Status: complete for this round (2026-11-29). Static reading only; no game runs were made. Open items in section 5.

## Summary

- One Main::Update (SE 35565 / AE 36564) is one indivisible simulation step. It starts the serving thread's chain of seven job
  lists at StartFrameJobs (SE 34553 / AE 35408) and joins it at WaitForFrameJobs (SE 34554 / AE 35409). Inside, the main thread
  and the chain hand off through two arrays of manual-reset stage events, reset at every update's entry (AE 69510): set 1 is
  "the main thread reached i" (1:1-1:4 game logic, 1:5-1:9 the render's progress), set 0 is "a job reached i".
- The main thread waits six times per unpaused native update: W1 TES animation (0:18), W2 list 1 "Main update cells" (0:1),
  W3 the UI job (0:2), which is also the end of lists 2-3 (actor AI, movement, all animation, ragdolls, Papyrus' VM update),
  W4 CS's engine-read window close (its pose sampling job), W5 the update-rate cap, W6 WaitForFrameJobs (lists 4-7: cell
  animations, Havok, IO completions, Non render-safe AI's actor 3D updates, Papyrus, task queues, SKSE tasks, the input poll).
  W3 and W6 are the joins that grow with NPC count.
- The engine's "non-render-safe" rule has two parts, both mapped: the stage events 1:5-1:9, which keep scene-graph writers behind
  the render's reads, and the render-unsafe thread mask (SE 517486 / AE 404075), which makes 3D changes from game logic (131
  call sites of ShouldUseTaskQueue, SE 38079 / AE 39033) queue to the task queue while a mask holder is in a scene-graph phase. In
  native both are already detached from rendering: CS raises 1:5-1:9 and clears the main thread's bit right after its capture
  window, and the render thread reads only snapshots.
- What remains is the simulation's own one-step contract, not a render rule: Papyrus runs in three jobs of the chain, the task
  queue and every SKSE `AddTask` delegate drain once per update inside the "Post process" job on a job thread (not the main
  thread; the SKSE hook offset +0x1C matches AE 36588), UI messages and `AddUITask` run in the "UI" job, IO completions in the "IO"
  job. All of them assume one step per Main::Update.
- Recommendation: keep the step whole. Input to screen is already at render rate (Camera Latency Fix's late look); speed up W3
  and W6 for crowds (host threads, engine rate reductions for hidden actors); do not pipeline the engine's updates. A "fast main
  loop" is safe only for CS-owned work (input accumulation, the render handoff) inside the existing waits; engine input events,
  UI pumps, Papyrus and task queues must stay in the step. SE 1.5.97 has the same tables, events and order.

## 1. Findings log (appended as verified)

### 1.1 CS's reshaping of the loop (from CS code)

- **The snapshot hook** [V-code]: `MainUpdate_DrawFrame` (`src/Snapshot/Publication.cpp`) replaces Main::Update's call of
  Main::DrawFrame at SE 35565 +0x5D2 / AE 36564 +0xA97. Order inside it: `Build()` (capture, under a `PublishClaim` and
  `EngineReads::CaptureScope`), `Testing::OnGameUpdate`, `SideEffects::AfterCapture`, then routed or unrouted.
  - Routed (`RoutedUpdate`): `RenderThread::GameFrame` (CS's game frame: menus' PreDisplay, DCLF `GameFrameStart`, shadow/light
    capture, frame jobs and UI jobs' wait, `ProduceUi`), `DCLF::EngineReadWindow::Close()`, `SideEffects::AfterRenderHalf`,
    update-end callbacks, `Testing::OnGamePresent`, `Publish` (latest-wins slot; an unadopted snapshot is superseded and
    retired), `OnPublished` (wakes the render thread). Then `EndUpdate(true)`: `PaceGameUpdate()` (the update-rate cap's
    wait) and a second `EngineReadWindow::Close()`.
  - Unrouted: `Publish`, then Main::DrawFrame 0..N times (cadence) under `RenderHalfScope`, `EngineReadWindow::Close`,
    `AfterRenderHalf`, park when nothing rendered, update ends, `EndUpdate(false)` (no pacing).
- **Retire engine lane** [V-code]: drains at `MainTick` (the frame-job wait right after Main::DrawFrame), not at the capture,
  because the capture runs beside the update's frame jobs (cell animations, Havok) and a release there corrupted the cell
  animation list (decision 139).
- **Camera Latency Fix's chain** [V-code]: `UpdateChain.cpp` hooks PlayerCharacter::Update (vtable slot 0xAD) to poll input
  early (`PollInputDevices`, SE 67315 / AE 68617, delta SE 523661 / AE 410200) when `numPausesGame == 0 && !freezeTime`, and
  the serving thread's "Poll controls" job (SE 35575 / AE 36578, tail jump at +0x23, checked 0xE9) skips its poll for that
  update via an atomic `polledEarly`. Correctness relies on Main::Update joining the frame jobs before the next update.

### 1.2 Stage events: the main thread / job handshake [V-ghidra]

- `BSThreadStagesManager` holds two sets of **manual-reset** Win32 events. Main::Update's first call, AE 69510 (0x140cfd280;
  SE 68163, 0x140c37fa0), `ResetEvent`s every event of every set.
- `SetJobTaskEvent(i)` (SE 68165 / AE 69514, AE 0x140cfd370) sets event `i` **of the caller's own set**: the set index is the
  caller thread's TLS dword at +0x880. SetupJobLists writes 1 there for the main thread (sched-plan section 3, AE 0x140cfd450);
  every other thread has 0. So the main thread always signals set 1 and job threads always signal set 0.
  ```c
  // AE 0x140cfd370
  set = stages->sets[TLS(+0x880)];  SetEvent(set->events[i]);
  ```
- `WaitForJobTask(set, i)` (SE 68167 / AE 69516, AE 0x140cfd410) is `WaitForSingleObject(stages->sets[set]->events[i], INFINITE)`.
  A pure kernel block, no timeout, no helping.
- So **set 1 = "the main thread reached point i" (jobs wait on it); set 0 = "a job reached point i" (the main thread or other
  jobs wait on it).** Every ordering between the main thread and the frame jobs inside one update goes through these two
  arrays, the serving thread's `newWork`/`workDone` events and the job lists' own done and sign-off events.
- **Consequence for decoupling** [I, from the reset at entry and the waits below]: the events are reset once per Main::Update
  and are not counted. A second update cannot start while a job still waits on a set-1 event of the first (the reset would
  strand it, or a late set would release the wrong update's waiter). The main thread's update and the serving thread's seven
  lists are one lock-stepped unit per update today.

Call sites with their arguments (capstone over `read_memory` at every xref of the two functions; AE):

| Event | Set by (thread) | Waited by |
|---|---|---|
| 1:0 | StartFrameJobs' prelude AE 0x1406d2110 (`SetJobTaskEvent(0)`, main) | no direct waiter found |
| 1:1 | Main::Update +0x82F (main), after the TES grid update; also AE 0x140647780 +0x3A | list 1's end function AE 0x1406d24a0 (SE 38091 / AE 39046): `SetJobTaskEvent(1)` then `WaitForJobTask(1,1)` |
| 1:2 | Main::Update +0x839; and the player camera helper AE 0x140733d10 (SE 39377 / AE 40449) +0x89, at the end of `PlayerCharacter::Update` | "Wait Player Update 1" AE 0x1406d2510: `WaitForJobTask(0,3)` then `WaitForJobTask(1,2)` |
| 1:3 | Main::Update +0x843 | list 2's end AE 0x1406d25e0: `WaitForJobTask(1,3)` |
| 1:4 | Main::Update +0x859, after the `BGSDecalManager` update (SE 15033 / AE 15220) | list 3's end AE 0x1406d29b0: `WaitForJobTask(1,4)` |
| 1:5 | `NiCamera::CalculateAndDrawShadowCasterLights` AE 0x1414cbb90 +0x144 (render, main) | "Wait For Shadow Culling" AE 0x1406d2800: `WaitForJobTask(1,5)` |
| 1:6 | Main::Draw (SE 35560 / AE 36559) +0x8A7, after RenderWorld; Main::DrawFrame +0x2E0 when no world is drawn | list 4's end AE 0x1406d2e80: `WaitForJobTask(1, freezeMenu ? 8 : 6)` (the freeze test is AE 82076) |
| 1:7 | Main::Draw +0x2A2, +0x9CC, +0xA1E (first-person view done, or at once); DrawFrame +0x2EA | list 5's end AE 0x1406d3640: `WaitForJobTask(1,7)`; the player part of "Non render-safe AI", AE 0x1407394b0 +0xA1 |
| 1:8 | Main::DrawFrame +0x5E4, after DrawInterface | list 6's end AE 0x1406d3660: `WaitForJobTask(1,8)` then `WaitForJobTask(1,9)` |
| 1:9 | Main::DrawFrame +0x659, after `Renderer::End` (Present) and `Renderer::Unlock` | list 6's end (above) |
| 0:1 | list 1's end function (cells done) | **Main::Update +0x8B3**: `if (serving state == 1) WaitForJobTask(0,1)` |
| 0:2 | "UI" job AE 0x1406d2380 (list 4), after the UI message pump | **Main::DrawFrame +0x343**: `if (serving state == 1) WaitForJobTask(0,2)`, before DrawInterface |
| 0:3 | "Combat manager" (list 1) | "Wait Player Update 1" |
| 0:4 | "Actor update" (list 2), after its nested actor list | no direct waiter found |
| 0:7, 0:9, 0:A, 0:B, 0:E, 0:F, 0:10, 0:12 | Actor animation, Ragdoll animation, Combat and magic (A, B), Cell animations, Ragdoll post physics, Garbage, Havok reset | 0:D is waited by Ragdoll post physics (its setter is not a direct call) |
| 0:13, 0:17, 0:14 | "Non render-safe AI" (list 6) at +0x128, +0x1C6, +0x1E7 | 0:14 by "Post process" (its first call); 0:17 by `BSTaskPool_HandleTask` AE 0x140656f30 +0xBCE |
| 0:16 | "Post process" at its end | none found |
| 0:18 | "TES animation" (list 1) | **Main::Update +0x2E7**: `if (unpaused) WaitForJobTask(0,0x18)`, right after Main::UpdatePlayer and BSTreeManager |

SE has the same calls in Main::Update (SE 0x1405b2ff0): `WaitForJobTask(0,0x18)` after UpdatePlayer (SE 35578), set 1..4
around the decal manager, `WaitForJobTask(0,1)` when the serving state is 1 (SE 34551). The per-job SE addresses were not mapped.

### 1.3 The serving thread's seven lists [V-ghidra]

`JobListManager::ServingThread` ThreadProc (SE 34567 / AE 35423, AE 0x1405fc870). Below normal in vanilla; CS's sched phase 1
raised it to above normal. One loop per update:

```c
for (;;) {
  WaitForSingleObjectEx(this->newWork /*+0x58*/, INFINITE); ResetEvent(this->workDone /*+0x60*/);
  if (this->state /*+0x6C*/ == 1) {                        // frame jobs
    this->running /*+0x71*/ = 1;
    for (list : servingLists /*BSTArray, AE 0x1431771b8, SE 0x142f26648*/) {
      JobList::Begin(list, 0);
      WaitForSingleObjectEx(list->jobsDone /*ManagerJL+8*/, INFINITE);
      if (list->endEntry /*+0x10*/) list->endEntry->fn(0);  // the table's "JobListEnd" row: a stage wait
    }
    this->running = 0;
    for (list : servingLists) if (needsFinish(list)) JobList::Finish(list);
  } else if (this->state == 2) RunLoadingScreen();           // AE 39039
  SetEvent(this->workDone);
}
```

- `StartFrameJobs` (SE 34553 / AE 35408; AE 0x1405fc180, SE 0x140576540): `SetJobTaskEvent(0)`, `CallClear` on the 13 dynamic
  lists, then if state == 0: `+0x68 = 1`, state = 1, `SetEvent(newWork)`. The clear-only twin is SE 34555 / AE 35410; Main::Update
  calls it first. **Correction** to decoupled-input-streaming.md 2.1: StartFrameJobs is SE 34553; SE 34555 is the clear.
- `WaitForFrameJobs` (SE 34554 / AE 35409, AE 0x1405fc210): if state == 1: `+0x68 = 0`, block on `workDone`, state = 0.
- AE 35406 / SE 34551 (0x1405fc020) answers "state == n" (n = 0 means "state != 0").

The lists are built at init by AE 35419 (0x1405fc5c0) from static `(fn, name)` tables. Markers: 0x1405fadb0 signal+sync,
0x1405fad90 signal, 0x1405fada0 sync (AddSync AE 69350). A row named "JobListEnd" ends the list and becomes its end function.
Tables dumped with `read_memory` (AE):

| # | Table (AE), name | Jobs in order (`|` = signal+sync) | End function (serving thread, after the list's jobs) |
|---|---|---|---|
| 1 | 0x142011920 "Main update cells" | TES animation (sets 0:18), Water audio, Texture update, Combat manager (sets 0:3), Partial Terrain Manager Update | 0x1406d24a0: set 0:1, wait 1:1 |
| 2 | 0x142011980 "Main update player" | Actor update (nested list 3, sets 0:4), Wait Player Update 1 (waits 0:3, 1:2) | 0x1406d25e0: wait 1:3 |
| 3 | 0x1420119b0 "Main prepare render" | Actor update end, Actor movement, `|`, Player animation, signal, Animation files, Movement avoid box, Detection, Pick reference, Auto aim, sync, Actor animation, `|`, Ragdoll animation, **VM update**, `|`, ClonePools Update, Combat and magic, Destructible | 0x1406d29b0: wait 1:4 |
| 4 | 0x142011af0 "Main render scene" | Quest for events, sync, **UI** (sets 0:2), Process lists, Update low list helper 1-3, Script clear, **Wait For Shadow Culling** (waits 1:5), sync, **Cell animations**, Ragdoll post physics, sync, Reset Low list helper, Low messages, **VM render-safe**, **IO** | 0x1406d2e80: wait 1:6 (1:8 in freeze menus) |
| 5 | 0x142011c10 "Main render 1st person" | Garbage, sync, Ref movement, Path update, Bounds manager, Avoidance manager, Sleep manager, sync, Havok reset, sync, Post swap, Particles, Pathing and nav-mesh | 0x1406d3640: wait 1:7 |
| 6 | 0x142011cf0 "Main render end" | **Non render-safe AI**, sync, Animated cell object update, sync, **Post process** (waits 0:14), **Poll controls** | 0x1406d3660: wait 1:8, wait 1:9 |
| 7 | 0x142011d60 "Main post render" | Face morphing, Sky, Shared particles, Update grass, sync, Post reset | none (the table ends with a null row) |

Read with the stage events: lists 1-3 run beside the main thread's own game logic (player, ProcessLists, grid), and their
ends wait for events 1:1-1:4, which the main thread raises before its scene cull. Lists 4-6 run beside **Main::DrawFrame**:
their scene-graph writers wait for the render's progress (1:5 shadow casters chosen, 1:6 world drawn, 1:7 first person
drawn, 1:8 interface drawn, 1:9 presented). List 7 runs after the present. So in vanilla the next state's mutation (cell
animations, ragdolls, Havok, IO completions, Papyrus, task queues, input) overlaps the current frame's draw. The stage events
are the "render-safe" points that keep each writer behind the reader of what it writes. "Wait Player Update 1" (list 2) is the
only job that waits for the main thread's game logic itself (the player update), not for rendering.

Small job bodies (AE, disassembly):

- "Wait For Shadow Culling" 0x1406d2800: `WaitForJobTask(1,5)` (tail jump).
- "Process lists" 0x1406d2bd0: tail jump to AE 0x140647470 (Main's ProcessLists step).
- "VM render-safe" 0x1406d2c90: tail jump to AE 0x1409c0af0 with 0.0 (SkyrimVM).
- "Low messages" 0x1406d2c30: unless a flag, `Main+0x16` (freezeTime) or a counter is set, AE 0x140768cc0 (ProcessLists).
- "Poll controls" 0x1406d3490: tail jump to AE 0x140647410 (SE 35575 / AE 36578), the input poll.
- "Post swap" 0x1406d3160: tail jump to AE 0x140644270.
- "Havok reset" 0x1406d3130: clears two globals, `SetJobTaskEvent(0x12)`.
- "Actor update end" 0x1406d25c0: AE 0x140770670 when ProcessLists+0x1E4 is set.
- "UI" 0x1406d2380: unless AE 0x1420f6a46, AE 82082 (0x140fa3fa0) and AE 82083 (0x140fa4c90) on the UI singleton, then
  AE 52950 -> AE 52952; `SetJobTaskEvent(2)`.
- "VM update" 0x1406d2cd0: `SkyrimVM::ProcessRegisteredUpdates` (SE 53115 / AE 53926), then the VM's object at +0x200 fills
  dynamic list 0 (vfunc +0x90), Begin, Finish, Clear.
- "Quest for events" 0x1406d2820: BGSStoryTeller (AE 0x140532610) fills dynamic list 0, Begin, Finish, Clear.
- "Actor update" 0x1406d2540: ProcessLists (AE 0x140770410) fills dynamic list 3, Begin, Finish, Clear, `SetJobTaskEvent(4)`.
- "Garbage" 0x1406d2ec0: GarbageCollector (AE 0x14063bf10), AE 0x140d27bf0, `SetJobTaskEvent(0x10)`.
- "Animated cell object update" 0x1406d3770: fills dynamic list 6, Begin/Finish/Clear, then TES AE 0x14019c490.
- "Post reset" 0x1406d3750: AE 0x1402c74e0, ProcessLists AE 0x1407711e0.

### 1.4 The render-unsafe thread mask: the engine's "non-render-safe" rule [V-ghidra]

This is the mechanism behind the job name "Non render-safe AI".

- Mask: a 32-bit global, SE 517486 / AE 404075 (AE 0x14319aec0, SE 0x142f3a2c0). Each thread gets one bit on first use: TLS
  dword +0x688 = `1 << ((counter + 1) & 31)`, counter AE 0x142013ae0 / SE 0x141df02b8, incremented and **never given back**.
  Bits go 1, 2, .. 31, then 0 for the 32nd thread; the 33rd thread that touches the mask reuses bit 1 and aliases the first thread. sched-p3b already met
  the same counter as "Job_IO hands each thread one bit of a 32-bit mask". The threads that ever run such code (main, serving, JobThreads, host
  workers, any CS thread calling a 3D function) must stay at 32 or fewer.
- Set or clear the caller's bit: SE 38080 / AE 39034 (AE 0x1406d1f90), `fn(bool set)`, atomic or/and-not.
- Scoped claim: SE 38082 / AE 39036 (ctor: remembers whether the bit was already set, sets it) and SE 38083 / AE 39037 (dtor:
  restores). The jobs inline the same pattern: Actor animation, Cell animations, Ragdoll post physics, IO, Non render-safe AI,
  Post process; also Main::Update's paused branch and the TaskQueueInterface pump.
- The test, `TaskQueueInterface::ShouldUseTaskQueue` (SE 38079 / AE 39033, AE 0x1406d1ee0):
  ```c
  bool ShouldUseTaskQueue() {
    if (!ServingStateIs(1)) return false;                  // AE 35406: frame jobs not running -> do it now
    return (mask & ~myBit) != 0;                           // another thread holds the mask -> defer to the task queue
  }
  ```
- Who holds it in vanilla: the **main thread from Main::Update's start** (AE 39034(1) at AE Main::Update +0xC4, 0x140645f64; SE 38080 in SE Main::Update) **until Main::Draw has drawn the world** (AE 39034(0), RenderPlayerView, SE 35560 +0xA01 / AE 36559 +0xA0F per
  `EngineZones.cpp:139`); and each of the jobs above while it runs.
- Callers of the test: **131 call sites** in AE (xrefs of 0x1406d1ee0). Scene-graph and 3D changes: `TESObjectCELL` attach
  reference 3D and attach to multibound/portal graph, `TESObjectREFR::MoveRefToNewSpace` (6), `BipedAnim` (3),
  `Explosion::Set3D`, `AIProcess::Update3DModel_Impl`, `Actor::SetLifeState`, `Actor::RemoveWeapon`, `PlayerCharacter::PickUpObject`,
  the ragdoll and flight animation-event handlers (`RagdollStartHandler`, `GetUpStartHandler`, `Flight*Handler`), magic effects
  (`SummonCreatureEffect::Finish`, `SpawnHazardEffect::Start`, `ParalysisEffect::Start`, `ShaderReferenceEffect::DetachImpl`),
  and Papyrus natives (`papyrus::WEAPON::Fire`, `papyrus::ObjectReference::Delete`, `SkyrimScript::DamageObjectFunctor`).
  Each one, when the test says so, posts its work to the TaskQueueInterface instead of doing it.
- Meaning: the mask is the set of threads that are "inside a render-unsafe phase" (reading or writing the live scene graph
  under the engine's own ordering). Code on any other thread that wants to change 3D while the mask is held queues the change.
  The queue is drained by a mask holder later in the same update (the "Post process" job, below). So in vanilla a 3D change
  made by game logic during the frame lands **within the same update, after the world draw**.
- CS today [V-code]: native skips Main::Draw's clear (`SkipRenderUnsafeClear`, `SideEffects.cpp:161`) and clears the main
  thread's bit in `SideEffects::AfterRenderHalf` (`SideEffects.cpp:610-615`), after CS's game frame (routed) or after
  Main::DrawFrame (unrouted). Decision 14: once every render input comes from snapshots the mask only guards the capture.

### 1.5 Papyrus in the update [V-ghidra]

Papyrus is not on the main thread in unpaused play. It runs in three places inside the serving thread's lists:

1. **"VM update"** (list 3, AE 0x1406d2cd0): `SkyrimVM::ProcessRegisteredUpdates` (SE 53115 / AE 53926; RegisterForUpdate
   timers, budget `fUpdateBudgetMS:Papyrus`, Setting AE 0x142019478, value 0x142019480, default 1.2), then the VM's
   `IVirtualMachine` (SkyrimVM +0x200) fills **dynamic job list 0** through vfunc +0x90, and the job runs Begin/Finish/Clear on it.
   So script stacks run as parallel jobs [I: vfunc +0x90 named from its use, not from a symbol].
2. **"VM render-safe"** (list 4, AE 0x1406d2c90 -> AE 53928, 0x1409c0af0, budget argument 0.0): swaps and pumps the VM's
   double-buffered queue at SkyrimVM +0x88C8 (lock) / +0x88D0 / +0x88D8 under a `BSSpinLock`, through AE 0x1409d0180. A budget of
   0 or less becomes `fUpdateBudgetMS * 0.05` (AE 0x1417743ec).
3. **"Post process"** (list 6): AE 53929 (0x1409c0bd0) pumps the second queue at +0x88E0 / +0x88E8 / +0x88F0 with budget 0.5
   (AE 0x141ad285c), then the VM fills **dynamic job list 1** (vfunc +0x90) and runs it.

Paused or frozen updates run the same pieces inline on the main thread (AE Main::Update +0x533: `BGSStoryTeller`,
`ProcessRegisteredUpdates`, `SkyrimVM::ProcessExtraTasklet`; +0xB75: AE 53929 with 0, then the task queues at +0xB90..+0xBA8). SE: SE 53118 (0x140922ba0) with 0, SE 53115 / 53116 in the paused branch.

What Papyrus needs: a game state that does not move under it while a stack runs (it reads and writes forms, references and 3D
through natives). The natives that touch 3D use ShouldUseTaskQueue (1.4). Latent natives (Wait, animation events, OnUpdate)
are timed by game time and the registered-update timers, which step once per Main::Update.

### 1.6 Task queues: TaskQueueInterface and BSTaskPool [V-ghidra]

- Singleton AE 0x1431993a0 (`TaskQueueInterface`, CommonLib's `BSTaskPool`). Its +8 object has a semaphore at +0x28 and a
  count at +0x30, used as an owner lock:
  - AE 36889 (0x140654710; SE 35914): `WaitForSingleObject(sem, INFINITE)`, count -1. Take.
  - AE 36891 (0x140654880; SE 35916): the pump. Claims the render-unsafe mask (AE 39036 scope), then a spin lock with owner
    thread id (AE 0x1431993d8 / 0x1431993dc, `Sleep(0)` then `Sleep(1)` after 10,000 tries), then runs the queued tasks.
  - AE 36887 (0x1406546b0; SE 35912): `ReleaseSemaphore(sem, 1)`, count +1. Give back.
  - `BSTaskPool_HandleTask` (SE 36016 / AE 36991, AE 0x140656f30) is the per-task switch; at +0xBCE it waits
    `WaitForJobTask(0,0x17)` (an event "Non render-safe AI" raises) for one task kind.
- Only two places run the pump in AE (xrefs of 36889, 36891, 36887): **AE 36588 (0x1406479e0), called only from the "Post
  process" job**, and Main::Update's paused branch (+0xB90..+0xBA8). AE 36588 also runs AE 21919 (0x14033fa30; SE 21434):
  queued reference enables and 3D completions under a critical section.
- So in unpaused play **every queued 3D task and every task posted by SKSE's `AddTask` runs on a job thread** (whichever
  thread runs "Post process": a JobThread in vanilla, a CS host worker after sched phase 3), while that thread holds the mask,
  between event 0:14 (Non render-safe AI's signal) and 0:16. Not on the main thread. [V-ghidra for the engine side; SKSE below]
- SKSE64 (`external_refs/skse64/skse64/Hooks_Threads.cpp`, a 1.7.x checkout, offsets not valid for 1.6.1170): `AddTask` pushes
  into SKSE's own `std::queue` under a critical section; SKSE replaces two calls of `ProcessTaskQueue_HookTarget` inside BSTaskPool's
  processing with `BSTaskPool::ProcessTasks`, which calls the original and then drains SKSE's queue. So SKSE tasks run where the
  engine pumps its task queue (above). [V-code for SKSE's mechanism; the hooked call inside AE 36891 is I]
- `AddUITask` (`Hooks_UI.cpp`): queued into `UIManager`'s command queue, drained by a hook in the UI's message processing
  (`ProcessEventQueue_HookTarget`). That is AE 82082 (below), which runs in the "UI" job in unpaused play and on the main thread
  otherwise. [V-code for SKSE; the hook site's AE address I]

### 1.7 The UI message queue [V-ghidra]

- AE 82082 (0x140fa3fa0; SE 79945, 0x140ebe630) is the UI's message pump (menu open/close messages, Scaleform callbacks; SKSE's UI
  tasks follow it). AE 82083 (0x140fa4c90; SE 79946) follows it, then AE 52950 -> 52952 (SE 52063 -> 52065).
- Unpaused: the "UI" job (list 4) runs 82082, 82083, 52950/52952, then raises 0:2. **Main::DrawFrame waits for 0:2** before
  DrawInterface (AE 82084, 0x140fa4f00) when the serving state is 1.
- Main::Update also calls 82082 directly at +0xA8A (0x14064692a), right before Main::DrawFrame, when the serving thread is
  idle (state 0: paused, frozen or no frame jobs), and 82083 + 52950/52952 in its paused branch.
- So menu state changes reach the frame through a job that runs beside the render, and the interface draw is the one render-side
  wait on game logic in vanilla. CS's routed game frame keeps that wait ("the frame jobs and the UI jobs' wait",
  render-thread-handoff.md section 3 step 4).

### 1.8 Where SKSE's AddTask runs: the hook sites match [V-ghidra + V-code]

SKSE64 replaces two calls of the engine's task-queue processor (`ProcessTaskQueue_HookTarget`). In the 1.7.x checkout they are
"function +0xBAE" and "function +0x1C". AE 1.6.1170 has exactly two callers of the processor AE 36891: **Main::Update +0xB9C**
(0x140646a3c, the paused branch; that SKSE's first site is Main::Update is inferred from the shape, the offset differs by 0x12) and **AE 36588 +0x1C** (0x1406479fc, the "Post
process" job's body). The second offset is identical. So:

- **Unpaused play: `AddTask` delegates run inside the "Post process" job**, on whichever thread runs that job (a JobThread in
  vanilla, a `CS host worker` with CS's sched phase 3), holding the render-unsafe mask, after "Non render-safe AI" (0:14).
- **Paused or frozen updates: they run on the main thread** at Main::Update's end.
- Plugins that treat `AddTask` as "run on the main thread" are already wrong in vanilla during play; what they actually get is
  "run once per update at the engine's 3D-safe point". That point is the contract a decoupled loop must keep.
- Remaining check [open]: a runtime thread-id log inside an `AddTask` delegate with SKSE loaded (static reading cannot see
  SKSE's patch).

### 1.9 SE 1.5.97 parity [V-ghidra]

- SE's serving tables are byte-for-byte the same order (SE 0x141dee210 .. 0x141dee6a0, 76 rows; dumped with `read_memory`).
  SE job addresses: TES animation 0x14063fd50, Actor update 0x14063fe70, Wait Player Update 1 0x14063fe40, UI 0x14063fcb0,
  Wait For Shadow Culling 0x140640130, Cell animations 0x140640300, VM update 0x140640600, VM render-safe 0x1406405c0,
  IO 0x140640970, Non render-safe AI 0x140640b20, Animated cell object update 0x140640fc0, Post process 0x140640db0,
  Poll controls 0x140640d90. Markers SE 0x140575190 (signal+sync), 0x140575170 (signal), 0x140575180 (sync).
- SE end functions wait for the same events: list 1 0x14063fdd0 (set 0:1, wait 1:1), list 2 0x14063ff10 (1:3), list 3
  0x1406402e0 (1:4), list 4 0x1406407a0 (1:6 or 1:8 by SE's freeze test 0x140ebe310), list 5 0x140640e90 (1:7), list 6
  0x140640eb0 (1:8, 1:9). "Wait Player Update 1" waits 0:3 then 1:2; "UI" sets 0:2; "Post process" waits 0:14 and sets 0:16.
- SE Main::Update (SE 35565, 0x1405b2ff0) has the same order. It factors parts into helpers the AE build inlines: SE 35569 /
  35568 (the ProcessLists group and the housekeeping), SE 35571 (the cull, AE 13409/13408 inline), SE 35572, SE 35566 (paused
  IO step). UpdatePlayer is SE 35578, DrawFrame SE 35556, UpdateTimeManager SE 35574, the UI pump SE 79945 / 79946.
- SE differences that matter here: 16 JobThreads on 16 logical CPUs (AE: physical cores), not relevant once CS's host threads run
  the lists; the mask and its bit counter are SE 0x142f3a2c0 / 0x141df02b8.

### 1.10 "Non render-safe AI" and the IO completions [V-ghidra]

- "Non render-safe AI" (list 6; AE 0x1406d3210, SE 0x140640b20) is where **actors' 3D is moved and their scene graphs are
  updated**: it claims the mask, raises 0:13, runs ProcessLists AE 0x140771200(1) and fills **dynamic list 9**
  (UpdateNonRenderSafeAI) through AE 0x140771220, Begin/Finish/Clear, then AE 0x140771a50, then the player part AE 40522
  (0x1407394b0): `NiAVObject::Update` on the third-person 3D, `WaitForJobTask(1,7)`, `NiAVObject::Update` on the first-person
  3D; then 0:17, restores the mask bit, `Main::PostAIJobUpdate`, 0:14.
- It is in list 6, which starts only after list 5's end has seen 1:7 (first person drawn). So in vanilla the world transforms the
  renderer reads are rewritten only after the frame has drawn them: the render of update N draws the scene graph as update N-1's
  "Non render-safe AI" left it, with update N's animation locals (list 3) not yet propagated. rel-judder (decision 280) saw the
  same from the player's side.
- "IO" (list 4; AE 0x1406d3060, SE 0x140640970) claims the mask and runs AE 36565 (0x140646b10): the IOManager's completion pump
  AE 75705 (0x140e014e0) with a time budget from `iPostProcessMilliseconds:BackgroundLoad` (AE value 0x14202a5a8, 2) or
  `iPostProcessMillisecondsLoadingQueuedPriority:BackgroundLoad` (0x14202a5c0, 20) by the IO manager's state (+0xE8), then
  `AnimationObjects` AE 43576. These completions attach loaded 3D (the reason it holds the mask). The IO thread itself
  (BSTaskManagerThread, one, above normal, sched-plan 1.4) only reads files; its results reach the game here.
- Paused or frozen updates run the same IO step inline on the main thread (AE Main::Update's paused branch, SE 35566).

### 1.11 The simulation lane's split (rw-b5) [V-ghidra + V-code]

CS's `Simulation::Lane` (`src/Simulation/Lane.cpp`, [rw-b5.md](../plans/rw-b5.md)) makes each Main::Update a pass: every unpaused
pass runs the main iteration; lane passes (60 Hz by default) also start the frame jobs and run Main::Update's NPC and world calls.
Its call-site table is rw-b5.md 1.4. Ids found for it:

- BSTimer (SE 523657 / AE 410196): `delta` +0x18 (SE 523660 / AE 410199), `realTimeDelta` +0x1C (SE 523661 / AE 410200),
  `smoothedRunTimeMS` +0x20 (SE 523662 / AE 410201). UpdateTimeManager (SE 35574 / AE 36577) writes them from the clock (not from the
  previous delta), then `bhkWorld::SetFrameDelta(delta, complex, vatsMode == 4)` (SE 76017 / AE 77850) and `Main::QFrameAnimTime`
  (SE 516940 / AE 403447); `gSceneComplexCounter` is SE 516932 / AE 403438.
- The shader timers' callback pointer (SE 527658 / AE 414570) holds `Main::GetShaderTimerValue` (AE 36650): timers 0 and 2 are
  absolute (calendar, run time), 1 and 3 the game and real deltas; Main::Update's inline loop (AE +0x49E..+0x4F0; SE 18976 at
  +0x344) adds timer 1 to the wind timer every update.
- W1 (`WaitForJobTask(0, 0x18)`, SE +0x2CC / AE +0x2E7) is gated only by the unpaused flag: an unpaused update without frame jobs
  hangs there unless it is skipped. Every other wait tests the serving state.
- The player's parts of the lists: Player animation (SE 38099 / AE 39055) tail-jumps at +0x1B to SE 40358 / AE 41371; the movement
  queue (SE 40296 / AE 41306) queues UpdatePlayerMovementJob (SE 40429 / AE 41445) at SE +0x185 / AE +0x189 with the delta captured
  at queue time; Non render-safe AI (SE 38133 / AE 39089) calls the player's 3D update (SE 39446 / AE 40522) at SE +0x183 / AE
  +0x19B and the player's equip queue (SE 38789 / AE 39814) at SE +0x196 / AE +0x1AE; 40522 waits for stage 7 at +0xA1 and writes
  the player's root local (SE 39664 / AE 40751). The world-pass counter is raised by SE 40365 / AE 41379.
- Corrections: appendix A's AE +0x50D is the paused path's UpdateTimeManager, the paused poll is +0x567; the decal manager at
  +0x84F is AE 15207.

## 2. One update: the timeline with every wait

Unpaused world update, AE offsets into Main::Update (SE 35565 / AE 36564, AE 0x140645ea0). "Native" is CS's routed update
(`CS_ORG_NATIVE=1`); "vanilla" is the engine's own DrawFrame. Waits are **bold** and numbered W1-W7. Lists run on the serving
thread (chain) and CS host workers (jobs).

| # | Main thread | Serving chain beside it |
|---|---|---|
| M0 | +0x3E `BSThreadStagesManager` frame start AE 69510: **reset every stage event** | idle in `newWork` (last update's chain ended at W7) |
| M1 | Alt+Tab check, PlayerCharacter AE 40438, AE 36615, `BGSDynamicPersistenceManager`, `BGSSaveLoadManager` (AE 35772: save and load requests), system utility | |
| M2 | +0xC4 AE 39034(1): **the main thread takes its render-unsafe bit** | |
| M3 | unpaused flag; world root update (vfunc +0x200), Calendar, impact manager | |
| M4 | +0x29A clear the 13 dynamic lists (AE 35410); +0x29F **StartFrameJobs** (AE 35408) | list 1 "Main update cells" starts: TES animation, water audio, texture update, combat manager, terrain LOD |
| M5 | +0x2A7 Main::UpdatePlayer (AE 36581): `PlayerCharacter::Update` (Camera Latency Fix's early poll at its start), movement, `PlayerCamera::Update`; its camera helper raises 1:2 | list 1 |
| W1 | +0x2E7 **`WaitForJobTask(0,0x18)`**: the TES animation job (stall probe "WaitForJobTask #1", under 1 ms) | list 1 |
| M6 | Projectile manager, two managers, ImageSpace/TES list walk when no menu | list 1 ends: sets 0:1, **waits 1:1** |
| M7 | +0x741 ProcessLists message pump AE 41391; screen splatter; sky cell; five ProcessLists steps; +0x7F6 housekeeping round robin AE 36567; +0x825 **TES grid update** AE 13288 (cell attach and detach) | chain parked at 1:1 |
| M8 | +0x82F..+0x859 raise 1:1, 1:2, 1:3, decal manager, 1:4 | list 2 "Main update player" (actor AI update, nested list 3) then list 3 "Main prepare render" (movement, all animation, ragdolls, **VM update**: Papyrus, combat and magic) run from here |
| W2 | +0x8B3 **`WaitForJobTask(0,1)`**: list 1 done ("WaitForJobTask #2": 17-48 ms on terrain LOD steps while walking, stall-attribution.md) | lists 2-3 |
| M9 | +0x8E6.. ProcessLists AE 41390, projectiles, TES AE 13292; +0x951..+0x9BF the scene cull (AE 13409, `SetFrustum`, AE 13408; CS's portal walk runs here) | lists 2-3 |
| M10 | +0xA8A UI pump AE 82082 only if the chain is idle | lists 2-3 |
| M11 | +0xA97 Main::DrawFrame, replaced by CS's `MainUpdate_DrawFrame` | |
| C1 | native: `Snapshot::Build`, the capture (reads game data; runs **beside lists 2-3**) | lists 2-3 |
| C2 | `SideEffects::AfterCapture`: decals, actor pre-cull, CS's engine writes | |
| C3 | `RenderThread::GameFrame`: menus' PreDisplay (AE 82085), `PrepareRouted` (DCLF's game half: `EngineReadWindow::Open`, the frame values sampling job kicked) | |
| W3 | **`WaitForJobTask(0,2)`** (GameFrame's "UI job wait"): list 4's UI job. Lists are serial, so this waits for **all of lists 2 and 3** plus list 4's head (Quest for events, UI pump) | list 4 head |
| C4 | `ProduceUi` (Scaleform record), save screenshot request, scene graph upkeep (AE 76748), render pass returns | list 4 parked at "Wait For Shadow Culling" (1:5) |
| W4 | **`EngineReadWindow::Close`**: waits for this window's sampling job (decision 292; 0.3-1.2 ms mean at 4 CPUs) and drains leases | |
| C5 | `AfterRenderHalf`: animated visibility, **mask bit cleared**, current camera, `gFrameCounter++`, **raise 1:5..1:9** | lists 4-6 released: cell animations, ragdoll post physics, VM render-safe, IO completions; list 5 garbage, Havok, movement; list 6 **Non render-safe AI** (actor 3D), animated cell objects, **Post process** (queued 3D, task queues, SKSE tasks, Papyrus), Poll controls; list 7 face morphing, sky, grass |
| C6 | update-end callbacks, `Testing::OnGamePresent`, `Publish` (latest wins), `OnPublished` | lists 4-7 |
| W5 | **`PaceGameUpdate`**: the update-rate cap's waitable timer (87-92% of the main thread's time at cap 60 in light scenes) | lists 4-7 run inside this wait |
| M12 | +0xAA8 UpdateTimeManager (the next delta) | |
| W6 | +0xAAD **`WaitForFrameJobs`** (AE 35409): the chain's `workDone`. Then CS's MainTick: the retire queue's engine lane (budget 2 ms) | chain ends: Finish on its lists, `workDone` |
| M13 | scrap heap release; player vfunc 0x5D0; paused-only UI, sound, Papyrus, task queues | idle |
| M14 | `Script::ClearOptimizations` and three end calls | |

Vanilla DrawFrame (SE 35556 / AE 36555) in place of C1-C6, for comparison: `Renderer::Lock` (**W-v1**: waits for any other lock
holder: decal manager AE 15220, the task pool's texture purge, screenshots), `Renderer::Begin`, the decal state 3 -> 4 pass,
AE 82085 PreDisplay, Main::Draw (shadow casters raise 1:5, world drawn raises 1:6, first person 1:7, the mask is cleared after the
world), **`WaitForJobTask(0,2)`** before DrawInterface (AE 82084), 1:8, scene graph upkeep, `Renderer::End` (**W-v2**: Present,
vsync and the GPU), `Renderer::Unlock`, 1:9. In vanilla W3 comes after the world draw, so lists 2-3 overlap the draw.

Paused or frozen updates (`UI::numPausesGame != 0` or `Main::freezeTime`, AE Main::Update R15B false): no StartFrameJobs, no
W1/W2/W3/W6; input is polled inline (+0x50D), Papyrus, IO completions, UI and the task queues (with SKSE's tasks) run on the main
thread. This is the engine's own "main loop without the simulation" and the template for a fast loop (4.4).

What bounds the update rate today, when many NPCs animate: W3 grows with lists 2-3 (actor AI update, movement, animation graphs,
ragdolls, Papyrus' VM update) and W6 with lists 4-6 (Non render-safe AI's actor 3D updates, ragdoll post physics, Havok). Both
are joins on work whose size is the NPC count. CS's own C1-C4 also scale with what is drawn. [I for the attribution in crowds:
no crowd run was made in this round; see 5.]

## 3. Sync points and queues

"Breaks if decoupled" means: if the main thread iterated at a rate different from the render and from the other updates (the
serving chain, Papyrus, Havok).

| Sync point / queue | Function (SE / AE) | Thread | Protects (data, writer -> reader) | Breaks if decoupled | Remove or relocate |
|---|---|---|---|---|---|
| Stage reset | AE 69510 / SE 68163 at Main::Update entry | main | the per-update meaning of every stage event | Any job still waiting on the previous update's set-1 event is stranded or released by the wrong update | Version the events: CS already detours SetJobTaskEvent (`SideEffects.cpp:552`); a generation per update and per-generation waits would be needed to overlap two updates |
| W1 `WaitForJobTask(0,0x18)` | SE 68167 / AE 69516 at +0x2E7 | main | "TES animation" (list 1) finished before projectiles and the later main-thread logic read animated cell state [I: what reads it] | Projectiles and ProcessLists would read state mid-write | Keep: under 1 ms |
| W2 `WaitForJobTask(0,1)` | same, +0x8B3 | main | list 1 (terrain LOD, combat manager, texture update) finished before the late ProcessLists, the cull and the capture read LOD nodes and combat state | Cull and capture read LOD blocks mid-update | Move the terrain LOD step out of the update (companion engine fix; stall-attribution 3) |
| 1:1-1:4 | AE 69514 from Main::Update +0x82F..+0x859 | main -> chain | lists 1-3 start their per-actor work only after the player update, the message pumps and the grid shift | Actor AI would run against a grid mid-shift and before the player moved | Part of the single update; keep |
| 1:2 from the camera helper | AE 40449 +0x89 | main -> list 2 | "Wait Player Update 1": actors update after the player's movement and camera (AI reads the player's position) | NPC AI reads the player mid-update | Keep with the player update |
| W3 `WaitForJobTask(0,2)` | `RenderThread::GameFrame` (`src/RenderGraph/Engine/Native/RenderThread.cpp`) / vanilla DrawFrame +0x343 | main | UI messages processed (menus opened or closed this update, SKSE UI tasks, Scaleform advance AE 82083) before the interface is recorded; implicitly lists 2-3 done | The UI stream would record a half-processed menu state; a menu opened by script this update would be missing | Record the world snapshot's part before W3 and the UI after it, published as a later part of the same snapshot; or wait for the UI job only, not the chain (needs the UI job moved out of list 4) |
| Engine-read window close (W4) | `DCLF::EngineReadWindow::Close` | main | CS's workers out of engine memory before 1:5-1:9 release the engine's writers; the sampling job finished | Workers read transforms that cell animations, ragdolls and Non render-safe AI rewrite | Already the published state point for DCLF: the sampling job is the snapshot of poses. Shorten its start (rel-playeranim 9) |
| 1:5-1:9 | AE 69514; native raises them in `AfterRenderHalf` | main -> lists 4-6 | vanilla: the frame's reads of the scene graph (shadow casters, world, first person, interface, present) finished before the jobs that write it | none in native: CS renders from the snapshot; raising them right after W4 is already decoupled from rendering | Done (decisions 9, 14, 34, 218) |
| Render-unsafe mask | SE 517486 / AE 404075; SE 38080 / AE 39034; test SE 38079 / AE 39033 (131 callers) | main + jobs | 3D changes from game logic are deferred to the task queue while another thread is in a scene-graph phase | If the main thread held its bit across a longer or shorter span, 3D changes would be applied at a different point (earlier: race with CS's capture; later: one update late) | In native the main thread's span is "update start to after the capture". The mask is what makes the deferral automatic; keep it and keep one drain per simulation step |
| Task queue drain | AE 36891 / SE 35916 via AE 36588 ("Post process") | job thread (unpaused), main (paused) | queued 3D attaches, enables, SKSE `AddTask` delegates applied once per update after actor 3D updates | Plugins expect one drain per update at a 3D-safe point; skipping or doubling it changes their timing | Must stay attached to the simulation step, not the fast loop |
| Task queue owner semaphore | AE 36889 / 36887 (SE 35914 / 35912) | either | one drainer at a time | Two drainers would interleave | Keep |
| UI job + UI pump | AE 82082/82083 (SE 79945/79946) in "UI" (list 4) or Main::Update +0xA8A | job (unpaused), main | menu messages, SKSE `AddUITask`, Scaleform advance | Menu state for the interface and for input routing changes once per update; a faster loop without it shows stale menus | A fast loop may pump UI messages itself, as the paused path does (82082 on the main thread when the chain is idle) |
| Papyrus pumps | AE 53926 (SE 53115), AE 53928, AE 53929 (SE 53118), VM lists 0 and 1 | jobs (lists 3, 4, 6) | script execution inside a state that does not change under it; `fUpdateBudgetMS:Papyrus` 1.2 ms | Scripts would run beside main-thread logic that mutates the same forms | Stay in the simulation step. Papyrus timers step by game time, so a slower simulation step slows scripts, as now |
| IO completions | AE 75705 via "IO" (list 4), budget `iPostProcessMilliseconds` | job | loaded 3D and forms attached once per update, under the mask | Attaches would race the capture | Stay in the simulation step |
| W5 update-rate cap | `Snapshot::PaceGameUpdate` | main | nothing in the engine; a CPU budget (decision 282 holds the uncapped default back) | n/a | It is the knob that sets the simulation rate |
| W6 `WaitForFrameJobs` | SE 34554 / AE 35409 | main | the whole chain (lists 4-7) finished before the next update resets the stages, clears the dynamic lists and runs the player update that reads this update's input poll and Papyrus results | The next update would clear lists still running and read state mid-write | The real coupling. See 4.2 (pipeline) and 4.4 (two loops) |
| Serving `newWork`/`workDone` | ServingThread +0x58 / +0x60, state +0x6C | main <-> serving | one chain per update | A second StartFrameJobs while state is 1 is ignored (`StartFrameJobs` only starts from state 0) | Versioned chains, or one chain per simulation step only |
| Job lists' Wait | AE 69353/69377 (CS replaced Wait whole, sched-p3b) | any | a list's entries done before its caller goes on | none by itself | Done by sched phase 3 |
| Renderer::Lock | SE 75458 / AE 77243 | main, render | the engine's D3D11 context and targets | native: taken only for TVL volumetrics and inline interfaces (decision 246) | Done for steady play |
| Retire engine lane | `Retire::DrainEngine` at MainTick | main | engine object releases after the chain (decision 139) | Releases beside cell animations corrupted the cell animation list | Must follow W6 (or the next simulation step's join) |
| `GameThread::Post` queue | `Utils/GameThread.cpp` | render -> main | ImGui writes into engine state at the next main tick | Runs once per Main::Update | Fine at any main rate |
| Camera Latency Fix's `polledEarly` | `UpdateChain.cpp` | main -> serving | one input poll per update (early poll skips the Poll controls job's) | Relies on W6 joining the job before the next update; an overlapped chain would need a per-update token | Keep with the simulation step |

## 4. Decoupling options

The goal, restated against the timeline: the main thread should iterate (sample input, step the camera, publish) at its own rate,
while the simulation (lists 1-7, Papyrus, Havok, actor AI and animation) runs at whatever rate the CPUs allow. Today one
Main::Update is one indivisible step: StartFrameJobs (M4) to WaitForFrameJobs (W6), with W1-W3 inside.

### 4.1 Shrink the joins inside one update (low risk, moderate gain)

- **W3 later.** Publish the world part of the snapshot before the UI job wait and the UI stream after it (a second publish of
  the same snapshot id, or a ticket part the render side waits for only at its UI point). The main thread still waits at W6, so
  this helps only when the render thread is starved for snapshots, not the update rate. Cost: one new snapshot part. Risk: the
  UI point on the render side must never wait on the game (rule 1): render the previous UI stream if the new one is late.
- **Faster lists.** More host threads for crowds (K = clamp(W/2, 2, 6) today, sched-p3b) and the frame-arena priority already
  cut W6. A crowd census is needed before tuning (5, Q1).
- **Engine rates for far actors.** The engine already updates low and middle-low processes less often ("Update low list helper
  1-3", "Low messages") and lowers animation rates for hidden actors (`ModifyAnimationUpdateData`, S6/S9 in
  render-side-effects.md). CS writes S6 and S9. Feeding them correctly (actors out of CS's view really marked hidden) keeps
  off-screen crowds cheap. No engine change. Risk: gameplay of off-screen NPCs is the engine's own.

### 4.2 Pipeline the simulation one update deep (high risk, large gain)

Start update N+1's main-thread part while update N's lists 4-7 still run; join N's chain at N+1's StartFrameJobs instead of at
the end of N.

- Needs: versioned stage events (a generation per update; CS already detours SetJobTaskEvent, the WaitForJobTask sites are 15
  in AE, listed in 1.2); per-update dynamic lists (13 shared lists are cleared at StartFrameJobs); `StartFrameJobs` accepting a
  start while state is 1; the retire lane and the Camera Latency Fix token moved to the new join.
- Blocked by: N+1's player update reads input that N's "Poll controls" writes (moved earlier by the early poll, so no longer a
  blocker in native with the early poll on); N+1's ProcessLists pumps and the grid shift run beside N's Non render-safe AI and
  Post process, which move the same actors' 3D and drain the task queue: the render-unsafe mask makes N+1's 3D changes queue
  correctly, but non-3D game state (AI packages, inventory, quest stages from Papyrus) has no such guard. Papyrus scripts would run
  beside main-thread logic for the first time.
- SKSE: plugins that hook ProcessLists, Papyrus natives or the task queue assume they never run beside the main thread's update.
- Verdict: not recommended. It changes the engine's ordering contract for every mod.

### 4.3 Input at its own rate (done for look; low risk for the rest)

- Look input already reaches the screen at the render rate: Camera Latency Fix's late look (decision 281) rotates each render's
  camera by the mouse counts the snapshot does not hold yet, and the game consumes the same counts at its next update. This
  unties **camera responsiveness** from the update rate completely, through stalls too.
- Actions (attack, jump, activate) are consumed by `PlayerControls` handlers at the update's poll. Sampling them faster does not
  help unless the simulation steps faster: an action is game logic (decision 8).
- Movement can be extrapolated on the render side for the player's own rows (decoupled-input-streaming.md 4.2, phase 2), not
  simulated.

### 4.4 Two loops: a fast main loop and a simulation step at its own rate (the real decoupling; high cost)

Keep Main::Update as the **simulation step** (M0-M14 with all its joins), and between simulation steps run **light iterations**
on the main thread that do only what has no simulation dependency:

- poll input (the inline poll the paused branch already uses, +0x50D), pump UI messages (82082) and SKSE UI tasks, run menus'
  PreDisplay and record the UI stream, run `GameThread::Post` tasks, publish a **frame-only snapshot** (the producer already
  exists for loading screens and movies: `CaptureFrame`, decision 71) carrying the newest look counts and UI;
- not run: the player update, ProcessLists, the grid, the chain, Papyrus, the task queue, IO completions.

The engine already has this shape: a paused update is exactly a Main::Update without StartFrameJobs (2, end). What this buys: the
main thread's iteration rate, its input sampling and its UI become independent of NPC count; the simulation runs as fast as the
chain allows and its joins (W1-W3, W6) stay where they are, so every engine and mod contract (stage events, mask, task queue,
SKSE tasks, Papyrus) is unchanged within the step. The render side already renders the newest snapshot and moves the camera by
late look, so a frame-only snapshot needs only the newer look counts and UI stream, with the previous world payload (a repeat
with a new UI, rule 8).

Costs and blockers:

- A scheduler that decides "simulation step or light iteration" each pass: the simulation step runs when the previous one's
  work allows (or at the cap); light iterations fill the time. With the chain run on host threads this means the main thread must
  not block in W6 while a light iteration is due: W6 would have to become a poll of `workDone` with light iterations between,
  i.e. Main::Update split at W6. This is a hook on WaitForFrameJobs (CS already detours it, MainTick) that runs light iterations
  while the chain is busy. **This is the cheapest real form**: the main thread does not run Main::Update faster, it does useful
  input/UI/publish work inside W3 and W6 instead of sleeping. The same can be done inside W3 (the UI job wait) and W5 (the cap).
- Inside such a nested light iteration the main thread holds no mask bit and the chain is running, so nothing it calls may touch
  3D or game state the chain writes: input poll (writes `PlayerControls` look and move vectors that the next simulation step
  reads: fine, since the chain's Poll controls is skipped by the early poll; with the early poll off it would race the chain's
  poll), UI message pump (menu callbacks can call Papyrus and game functions: **unsafe while the chain runs**; restrict to
  CS's own UI record, not the engine's pump), the render-side handoff (safe).
- So the safe nested set is small: **sample input into a CS-owned accumulator** (InputTap already owns the only mouse read), and
  publish it to the render side; leave engine input events to the simulation step. That is late look's data path, moved from the
  render thread's poll to a main-thread or dedicated poll. It changes little over today's late look, which already reads input
  at render rate.
- Blockers: Papyrus (must stay in the step); SKSE `AddTask`/`AddUITask` (must stay in the step: once per step, at the 3D-safe
  point, as 1.8 shows); menus (82082's callbacks are game logic, so a light iteration that opens or closes menus is a step);
  the engine's input event sinks (`PlayerControls::ProcessEvent` and mod sinks on `BSInputDeviceManager`'s event source) must see
  one poll per step, so the fast loop may not send engine input events.
- SE/AE: the hook points exist on both (Main::Update, WaitForFrameJobs SE 34554 / AE 35409, the poll SE 67315 / AE 68617, the
  UI pump SE 79945 / AE 82082); the paused branch is the same on both.

### 4.5 Recommendation

1. Treat "the main thread's iteration rate" as two things. **Input to screen** is already untied (late look at render rate);
   extend late look to movement smoothing (decoupled-input-streaming phase 2) rather than speeding up the main thread.
   **Simulation rate** is bound by W3 and W6, which are joins on NPC work; speed those up (4.1), do not remove them.
2. Do not pipeline the engine (4.2), and do not run engine game logic in a fast loop (4.4's unsafe part). The engine's own
   "non-render-safe" rule (the mask and stages 5-9) is already removed from the render side in native: CS raises 1:5-1:9 right after
   its capture window, and the render thread never reads live engine memory. What remains is not a render-safety rule but the
   simulation's own single-step contract, which Papyrus, SKSE tasks and every ProcessLists hook depend on.
3. If a fast main loop is still wanted, build only the safe nested set of 4.4 (input accumulation and the render handoff inside
   W3/W5/W6), measured with a crowd scene first.

## 5. Open questions

- **Q1. Crowd attribution.** No crowd measurement exists. Run `native-vulkan` with 40 placed actors (`player.placeatme`, as
  decision 233's "40 extra actors" did) and `CS_STALL_PROBE=1`: split the update into W3 ("game frame: UI job wait" in the
  render thread's stats line, `Wait::FrameJobs`) and W6 (stall probe `WaitForFrameJobs`) and the per-job times, to show which
  lists scale. Stage name `map-mainloop`, `CS_TEST_BACKGROUND=1`, lab lock with `--wait`.
- **Q2. What the capture reads beside lists 2-3.** C1-C3 run while "Actor movement", "Actor animation", "Combat and magic" and
  "VM update" (Papyrus) run on host workers. The pose sampling reads world transforms (written later by Non render-safe AI), so it
  is consistent; other captures that read actor state (positions, process data, magic effects) are not audited. Decision 139 knew
  the capture runs beside frame jobs. An audit of `RegisterCapture` sites for actor fields is due.
- **Q3. SKSE's hook site at runtime.** Confirm with a thread-id log in an `AddTask` delegate that it runs in Post process (1.8).
- **Q4. Who reads TES animation (W1) and list 1 (W2)**: not traced; matters only for 4.2.
- **Q5. 1:0** (StartFrameJobs' prelude) has no direct waiter; a computed-argument wait may exist.
- **Q6. The mask's 32-thread limit.** Bits are never returned; host workers, JobThreads, the serving thread, the main thread and
  any CS thread that calls a 3D function all take one. Count the threads that ever take a bit in a long run (read the counter
  AE 0x142013ae0 at exit).
- **Q7. Tasklets** (BSWin32TaskletManager, 6 workers): no waits on them from Main::Update were found; `SkyrimVM::ProcessExtraTasklet`
  and `bTaskletCellTransformsUpdate` suggest Papyrus and cell transforms use them. Not traced (census: 0.01 cores).

## Appendix A: raw notes

- Docs read: render-thread-handoff.md, cpu-scheduling.md, sched-p3b.md, rel-playeranim.md, decision log 14, 17, 33-40,
  139-140, 218, 272-282, 292.
- Ghidra: GhidraMCP at 127.0.0.1:8089, programs `/skyrim/ae/SkyrimSE.exe.unpacked.exe` and `/skyrim/se/...`. Endpoints used:
  `decompile_function`, `disassemble_function`, `get_function_by_address`, `get_xrefs_to`, `read_memory` (tables, settings),
  `list_strings` (filter). Read-only; nothing renamed. The scratchpad helpers (g.py, mem.py, cdis.py with capstone 5.0.7,
  xargs.py for call-site arguments, ids.py for Address Library ids) are not kept.
- AE Main::Update call offsets (0x140645ea0 +): 0xC4 AE 39034(1); 0x29F StartFrameJobs; 0x2A7 UpdatePlayer AE 36581; 0x2E7
  WaitForJobTask(0,0x18); 0x50D (paused) PollInputDevices; 0x533 (paused) ProcessRegisteredUpdates; 0x741 AE 41391; 0x825
  AE 13288; 0x82F/0x839/0x843/0x859 SetJobTaskEvent 1/2/3/4; 0x8B3 WaitForJobTask(0,1); 0x9BF AE 13408; 0xA8A AE 82082;
  0xA97 DrawFrame AE 36555; 0xAA8 UpdateTimeManager AE 36577; 0xAAD WaitForFrameJobs; 0xB75 (paused) AE 53929; 0xB90-0xBA8
  (paused) AE 36889 / 36891 / 36887.
- AE ids met: 21919 queued enables, 21923, 35406 serving state test, 35408 StartFrameJobs, 35409 WaitForFrameJobs, 35410 list
  clear, 35419 serving list builder, 35423 ServingThread proc, 36555 DrawFrame, 36558 Main world draw helper, 36559 Main::Draw,
  36565 IO step, 36567 housekeeping, 36577 UpdateTimeManager, 36578 Poll controls body, 36581 UpdatePlayer, 36588 Post process
  body, 36615, 36887/36889/36891 task queue release/take/pump, 36991 BSTaskPool_HandleTask, 39033 ShouldUseTaskQueue, 39034 mask
  set/clear, 39036/39037 mask scope, 39046 list 1 end, 40438, 40449 camera helper, 40522 Non render-safe AI player part, 41390 /
  41391 ProcessLists pumps, 43576 AnimationObjects, 52950/52952, 53926 ProcessRegisteredUpdates, 53928/53929 VM queue pumps,
  69510 stage reset, 69514 SetJobTaskEvent, 69516 WaitForJobTask, 75705 IO completion pump, 82074 IsMenuOpen, 82076 freeze
  test, 82082/82083 UI pump and advance, 82084 DrawInterface, 82085 PreDisplay.
- SE ids met: 13148 grid, 21434, 34551, 34553, 34554, 34555, 35556, 35566, 35568, 35569, 35571, 35572, 35574, 35578, 35581,
  35912/35914/35916, 38079, 38080, 38082/38083, 38091, 40376/40377, 52063/52065, 53115, 53116, 53118, 68163, 68165, 68167,
  79945/79946.
- Settings read: `fUpdateBudgetMS:Papyrus` (AE object 0x142019478, 1.2), constant 0.05 (AE 0x1417743ec), Post process's VM budget
  0.5 (AE 0x141ad285c), `iPostProcessMilliseconds:BackgroundLoad` (AE 0x14202a5a0, 2),
  `iPostProcessMillisecondsLoadingQueuedPriority:BackgroundLoad` (AE 0x14202a5b8, 20).
- Measurements cited, not repeated: stall-attribution.md (W1, W2, WaitForFrameJobs 2-10 ms walking), sched-p3b.md
  (WaitForFrameJobs 1.2-2.5 ms mean uncapped at 4-16 CPUs), rel-playeranim.md (window close 0.3-1.2 ms), render-thread-handoff.md
  section 6 (87-92% in the cap wait at cap 60).
