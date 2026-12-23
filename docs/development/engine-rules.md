# Engine rules

The rules every change to the render engine follows, on one page: which thread runs what, what may wait, how values cross threads,
and which helper to use. Read it before writing code that runs in a frame. The linked pages hold the reasons and the details.

Community Shaders draws the game itself through [OpenRenderGraph](https://github.com/panthuncia/OpenRenderGraph) (ORG). The default
mode is **native Vulkan**: no DXVK, no D3D11 device, and a render thread of its own. Native D3D12 runs the same code. DXVK Vulkan
("guest") and plain D3D11 still exist, but D3D11 is going away. Write new GPU work for the graph only.

## The threads

| Thread | What it does | What it may read | What it may wait for |
|---|---|---|---|
| Game (main) thread | Game logic, the snapshot capture, the frame's game half, every write to engine state | Engine memory inside its write hooks and capture scopes, `Snapshot::Building()` | The update cap, and a park of the render thread at a route change |
| Render thread | Adopts the newest snapshot, writes the run's latches and gates, submits, presents | `Snapshot::Current()`, the ticket and payload it adopted, its own state | **The GPU finishing a frame** (`PacePresent`), and the frame limiter's sleep. Nothing else |
| ORG submission thread | Admits epochs, records late batches, submits to the queues | The epoch it was handed | Its next epoch, GPU timelines and its own late recorders |
| Simulation lane | NPCs, Havok and the world at their own rate | Engine state it owns during a step | Its schedule |
| Input thread | Raw Input and XInput, added to running totals | Its devices | Its poll timer |
| Shared executor | Scene lanes, frame values, culling, program and graph builds, streaming | The immutable input each job was given | Nothing on a frame-critical lane. Blocking file work goes to the streaming class |

Notes:

- **The simulation lane may be missing.** Some game versions, and plugins that hook `Main::Update`, keep it off. Native must work
  without it, so never make correctness depend on it.
- **The render owner can change.** Menus that pause, loading screens and movies render on the thread that produces them while the render
  thread is parked. Code that needs "the thread that renders now" asks `FrameAnchors::IsRenderOwner()`.
- **One known exception to the wait rule:** with the console's volumetric lighting flags (TVL) on, the render thread takes `Renderer::Lock` to call the
  engine's effect. An interface drawn inline takes it too, but on the game thread, with the render thread parked. Don't add another.

[render-thread.md](./render-thread.md) describes the frame step by step.

## The rules

### Waiting and locking

1. **The render thread waits only for the GPU.** No lock another thread can hold for long, no future, no job join, no readback wait. If a
   value is not ready, draw with the last complete one. There is no "small" wait here: each one ties frame rates together.
2. **Cross-thread data is lock-free by construction.** One thread owns each piece of mutable state. It hands others an immutable value,
   published whole. Don't share a container behind a mutex, and don't clear and refill something another thread reads.
3. **Frames never wait for asynchronous work.** A texture, mesh, pipeline or graph build gates *readiness*: the object joins the scene
   when everything it needs is ready. Until then the frame draws without it, or with its previous version.
4. **Express "when X is ready" as a requirement in the state graph** (`Exact`, `LatestAtLeast`, `ReadyGate`, `LifetimeHold` in
   `ORGModuleServices/Async/ArtifactIdentity.h`). Don't write callback lists, pending lists or polls.
5. **No frame counts or time windows as a fix.** "Wait three frames" and "ignore this for 100 ms" hide an ordering fault. Find the hook, event
   or completion that says the thing happened.

### Reading and writing the game

6. **Read engine memory only in the hook that sees it written, or in a snapshot capture.** Everything downstream reads CS's records.
   Don't walk the scene each frame to look for changes. See [engine-mirror.md](./engine-mirror.md).
7. **Write engine state only through `GameThread::Write`.** In native mode the menu runs on the render thread, so a settings callback must not
   write engine state directly.
8. **An engine writer that CS replays or replaces reports through the same Scene Writer Framework (SWF) hook family**
   (`NotifyWritten`, `Write`). A private side channel would miss other mods' writes.
9. **Engine objects are released on the game thread.** Hold one with `Snapshot::EngineRef`, and add a row to the holder table. Never wait to be the
   last holder. See [lifetimes.md](./lifetimes.md).
10. **An engine patch checks the bytes it replaces**, and a mismatch is fatal. Detours of the engine's handle methods must keep
    `OuterCaller` working ([mod-compatibility.md](./mod-compatibility.md)).
    A hook on the engine's rendering also says beside its install what becomes of it in native: `NativeHooks::Reached`, `ReplacedBy` or
    `NotNeeded` (`src/Utils/NativeHooks.h`). Most of those functions are never entered there, and a hook on one is silent. A test run
    reports each `Reached` hook that never ran, as a `[Native hooks]` warning at exit.
11. **Only the game's own poll acquires or releases DirectInput devices.** Two threads doing it can hang on refocus.

### Frames and values

12. **A render may repeat a snapshot or skip one.** Step world state once per snapshot (`GameStep()`, `StepOnce`), and visible game-timed
    motion (wind, clouds) every render (`PresentationClock::StepGameTime`). Take "previous frame"
    values from the last *render*.
13. **Blend positions, never input.** Values the game updates at its own rate are presented through `Presented<T>` and `PresentationClock`.
    Mouse and gamepad rotation is applied late and never blended.
14. **Cull with the camera that is drawn.** Work that depends on the view runs on the render side from `FrameCamera::View()`. Don't widen a frustum
    or add a guard angle to cover late camera movement.
15. **Read settings with `.Adopted()`** in code that runs in a frame. The plain value may already belong to the next frame.

### The graph

16. **Declare every access and let the graph synchronize.** No barrier, delay or `order` value to order one pass after another.
17. **Recordings are kept.** A pass is recorded once and replayed. Per-frame values go through a latch, work that is on or off through a run gate.
18. **Rebuilds in play are the exception.** Use gates by default. A per-frame value in a client's key rebuilds the graph every frame. Game state may
    trigger a rebuild only if it changes rarely and doesn't flip back and forth, the feature can appear a few frames late, and the
    rebuild removes a large group of passes, or barriers with a measured cost. An effect chain that exists in one worldspace can qualify.
    Rain that starts doesn't. The build runs off the render thread and a later revision adopts it.
19. **Work submitted early may read only memory allocated before it was submitted.** A batch can be submitted ahead of the signal it waits for. A chunk
    made after that submission is not visible to it.
20. **Pipelines live while the scene uses them.** Precompiling only warms the caches. An object's pipelines are a requirement for it to join the scene.

### Failing

21. **In a graph mode a setup or shader failure is fatal**, with the port's name in the message. There is no D3D11 path to fall back to. A
    feature the user switched off is not a failure: it records nothing.
22. **No new switch that brings back an old path.** The default is the best implementation, and the old one is deleted. A switch that only counts or logs is fine.
23. **No exception handling that hides a crash, and no bounds check that hides a bad index.** Fix the producer.

## Which helper to use

Look here before you write a queue, a cache or a thread.

| You need to | Use | Where |
|---|---|---|
| Add a fullscreen, compute, copy or clear pass | `AnchorPasses::Builder` | `src/RenderGraph/AnchorPasses.h` |
| Give a feature graph work | A `Port<T>` and `Frame::DeclareClient` | [the feature template](../new-feature-template/NewFeatureReadme.md), [org-passes.md](./org-passes.md) |
| Draw scene objects from your own cameras | A view set | [view-sets.md](./view-sets.md) |
| Send a constant to the GPU each run | A latch (`RenderGraph::MakeLatch`) | `src/RenderGraph/Fatal.h` |
| Turn a pass on or off per run | `RunGate` | `src/RenderGraph/RunGate.h` |
| Give a pass a larger CPU object per run | `RunSlots<T>` | ORG `Render/RunSlots.h` |
| Upload data each run | `RenderGraph::AcquireStaging` | `src/RenderGraph/FrameStaging.h` |
| Make a texture that follows the render or display size | `Frame::DeclareTexture2D` with `RenderSized` or `DisplaySized` | `src/RenderGraph/Frame/Declare.h` |
| Know whether last run's result can be blended in | `Frame::TemporalHistory` | `src/RenderGraph/Frame/TemporalHistory.h` |
| Dispatch over a list that can pass 65535 groups | `RenderGraph::LinearGroups`, with `LinearThread` in the shader | `src/RenderGraph/LinearDispatch.h`, `Common/LinearDispatch.hlsli` |
| Let another epoch read a resource | `PublishedResources::Publish`, once at setup | `src/RenderGraph/PublishedResources.h` |
| Read a result back from the GPU | `org::RunReadback` | ORG `Render/RunReadback.h` |
| Copy game data for the render side | A snapshot block (`Snapshot::RegisterCapture`) | `src/Snapshot/FrameSnapshot.h`; [the walkthrough](./org-passes.md#game-data-for-a-pass) |
| Carry data that belongs to one frame's ticket | A ticket part (`RegisterTicketPart`, `TicketPartOf`) | [render-thread.md](./render-thread.md) |
| Hand over the newest value | `LatestSlot` with its rule: `WholeValue` if older ones may be lost, `Joined<&Join>` if each holds changes since the last, which are then put together in order | `src/RenderGraph/Async/LatestSlot.h` |
| Hand over events that must all arrive | `EventQueue` | `src/RenderGraph/Async/EventQueue.h` |
| Run work off the frame | A lane (`Frame::MakeLane`, `JobLane`) or `Frame::Detach` | `src/RenderGraph/Async/Lanes.h` |
| Free something once the GPU is done with it | The retirement clock, or `Snapshot::Retire` for engine objects | `src/RenderGraph/Async/Retirement.h`, `src/Snapshot/Retire.h` |
| Write engine state from any thread | `GameThread::Write` | `src/Utils/GameThread.h` |
| Read an engine object | `CS_ENGINE_READ`, in a capture | `src/Snapshot/EngineReads.h` |
| Assert which thread owns some state | `ThreadSide::OwnedBy<Side, T>` for a value, `ThreadSide::ExpectRender`, `ExpectGame` for code | `src/Utils/ThreadOwned.h`, `ThreadSide.h` |

- **Don't use `std::atomic<std::shared_ptr>` for a new per-frame hand-off.** MSVC's version takes a lock. `LatestSlot` does not.
- **Don't start a thread.** Use a lane on the shared executor. If you really need one, name it and add a row to
  `tools/cs-test/data/thread-roles.json`; the `sched-census` check fails on an unknown thread.

## Shaders

The rules are in [shader-rules.md](./shader-rules.md). These cause the most trouble:

- A new shader must build for FXC, SPIR-V and DXIL while D3D11 exists. Check it with `python tools/check-dual-target-shaders.py <file>`.
- Every texel a pass declares as written must be written, or cleared first. Memory is aliased, so an unwritten texel holds another texture's data.
- Mark an index that differs between pixels or threads with `NonUniformResourceIndex`.
- On AMD's RDNA2, an early return on `a == X || b == Y` can be miscompiled. [AGENTS.md](../../AGENTS.md) gives the form to use.

## Before you hand over a change

| Check | Command |
|---|---|
| It compiles | `./BuildDevFast.bat` |
| Shaders build for every backend | `python tools/check-dual-target-shaders.py <file>` |
| Runtime D3D11 shaders build | `python tools/validate-runtime-shaders.py --from-source` |
| Include layers | `python tools/layer-check.py` |
| Hooks on the engine's rendering | `python tools/check-native-hooks.py` |
| DCLF's layout rules | `python tools/dclf-layout-check.py` |
| Holders and engine lifetimes | `python tools/check-holders.py`, `python tools/check-engine-lifetimes.py` |
| Writes to game state | `python tools/check-game-writes.py` |
| Raw reads of engine memory | `python tools/check-engine-reads.py` (`--list <file>` shows them) |
| Menu text and debug sections | `python tools/check-hardcoded-ui-strings.py --check`, `python tools/check-debug-sections.py` |
| Translations | `python tools/extract-i18n.py --write`, then `python tools/sort-i18n.py --write --prune-extra` |
| It works in game | `python tools/cs-test/cs_test.py run native-vulkan+quick --stage <name>` |

Some checkers already report errors on this branch. Run them before and after your change: it must add none.

For the game check:

- **Name a native mode.** A run without a mode switch uses DXVK Vulkan, which has one thread and hides races.
- **Keep runs short.** One load, one place, one thing to check. Use more runs only for different scenes or code paths.
- **A flicker lasts one frame.** A single screenshot misses it. Take a burst, or use FlickerScope. The usual cause is CS state that the game and
  render threads both touch.
- **Turn on the check for your kind of change:** `--set dclf.mirror_strict=true` for engine reads, `native-vulkan+core-validation` for barriers and
  descriptors, `CS_ORG_SHUFFLE_PASSES=<seed>` for missing declarations, `ORG_LATCH_OWNER_CHECK=1` for latch writes.

[debugging.md](./debugging.md) covers setup and picks a tool for each symptom.
