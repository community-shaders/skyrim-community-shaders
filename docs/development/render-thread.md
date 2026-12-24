# Native render thread

How Community Shaders' native mode draws on its own thread: the architecture, where each part lives, the rules that keep it
correct, how to test it and what is still open. It is a map. The headers named here document each part in detail.

## 1. What it is

CS has three ways to draw (see [render-graph.md](render-graph.md)):

| Mode | Switch | Who drives the frame | Thread |
|---|---|---|---|
| Plain D3D11 | `CS_ORG=0` | the engine | main thread |
| Guest | DXVK with the render graph (`CS_ORG_NATIVE=0`) | CS, from game data, as in native; its passes run in DXVK's stream beside D3D11 mods | main thread |
| Native | `CS_ORG_NATIVE=1` | CS, from game data; the engine's renderer is not called | CS's render thread for routed frames |

This page is about native. Guest runs the same driver with the same snapshots, game half and render half, one after the other on
the main thread, so that mods that draw with D3D11 still order with CS's draws.

### The model in one paragraph

Each game update runs on the game (main) thread. At Main::Update's call of Main::DrawFrame, CS builds an immutable
**FrameSnapshot** from game data and runs the **game half** of the frame: everything that reads or writes engine state (DCLF's
frame start, shadow caster selection, the light walk, the UI recording). The game half's products travel with the snapshot: a
**FramePayload** with `Native::Scene::Prepared` and DCLF's **FrameTicket**. The game thread publishes them (latest wins) and returns
at the update-rate cap. CS's **render thread** renders the newest published snapshot, or repeats the one it has, and never waits
on the game. It reads only the snapshot, the payload and its own render-side state. Engine objects a snapshot names are released
on the game thread later, through the **retire queue**, once the GPU is done with them.

### Presentation interpolation

Native has three rates: the render thread (free), main-thread passes (the player, the camera, the input poll, the capture; capped
by "Update Rate Cap") and the simulation lane (NPCs, Havok, the world; "NPC Simulation Rate"). A render does not draw the newest
sample of each source. It draws each source one of its own periods late, blended between its last two completed samples:

- **Two clocks** (`Snapshot/PresentationClock`): Main (the camera position, the player, the mount, first person) and Lane
  (everything the lane writes). Each maps source time to wall time from arrivals and presents at now - (period + jitter margin).
  Without the lane both use one delay. A history break, teleport, cut, load, pause or non-world frame resets them
  (the frame is inactive and draws the newest samples).
- **What blends**: the camera position (`FrameCamera`, before late look), the game-driven part of the camera's heading,
  DCLF's rows and palette blocks (`FrameValues::BlendDrawn`), Light Limit Fix's captured lights, Grass Collision's bodies and
  the sun cascades' caster spheres (`Snapshot/PresentationTrack`), and texture transforms. Each keeps up to three timed samples. A
  jump over 1024 units, a large rotation step or a new owner draws the newest sample. Mouse and gamepad look stay immediate
  (late look). No extrapolation, and the render thread never evaluates animation: it lerps published poses.
- **The eye**: native's per-frame block takes the drawn camera's position (the blend, then a late look orbit) as `CameraPosAdjust`,
  so the eye is at the origin of camera-relative space as shaders assume (view rays from positions alone). Records are absolute and
  made relative to it per render. Values a capture made relative to the snapshot camera are moved by the difference (Grass
  Collision's bodies, the sky root), and Skylighting's occlusion map is placed at the frame eye.
- **The setting**: "Motion Interpolation" (Advanced, Simulation Lane card; on by default; saved as `Advanced."Motion
  Interpolation"`). Each capture takes it into `FrameSnapshot::motionInterp`, and a render follows the snapshot it adopted
  (`Frame::enabled`), so a change never lands mid-frame. `CS_MOTION_INTERP` (cs-test `cs.motion_interp`) overrides it when set.
  Game-half readers (culling guards) use `PresentationClock::Enabled()`, the newest capture's value. Off, a ticket carries no sample
  times, so nothing blends and held entries draw their newest sample and leave.
- **The kernels** (`SceneRenderer/Gpu/Blend`): the sampling job writes each palette block a second time as columns of 16 matrices, with
  what the blend needs worked out (`MatrixGroup`), into a ticket that never changes. What moves is a dense list of tracks
  (`Blend/Tracks.h`) that point into the tickets. The upload blends them with the widest kernel the CPU has (SSE, AVX, AVX2, AVX-512;
  `CS_SIMD_LEVEL` picks one). Every kernel gives the scalar reference's bits (`Blend/Reference.h`), which
  `DclfBlendKernelTests` checks, so no fused multiply-add and no approximate square root. A matrix that turned too far for a lerp comes back
  in a mask and takes the reference's slerp.
- **Order in the upload**: what the culls read comes first (rows, billboards, spheres, then the row set with `startsCulls`); held particle
  blocks and the other `perRender` row sets follow. With the stall probe on, `stall-values.csv` has every job's steps.
- **Cost**: one main pass of delay on the player's position and the camera position, one lane step (plus margin) on NPCs and
  physics. The upload job (the blend is part of it) takes about 1.1 ms a render with 80 placed bandits (crowd-anim), on DCLF's
  frame-values pool thread.
- **Debug**: the Simulation Lane card's Debug section shows both clocks (period, delay, margin, alpha, samples, late renders,
  resets) and the entries each blend holds.

### The input thread

Native reads the mouse and the gamepad on the input thread (`Input/InputThread`), not through the game's DirectInput
read. Mouse counts come from Raw Input on a message-only window (`RIDEV_INPUTSINK`, never `RIDEV_NOLEGACY`), counted only while a
window of the process is in the foreground. The game's mouse read (`BSWin32MouseDevice::Poll`'s device read) is served from the
thread's totals with no device call (`CameraLatencyFix/InputTap`), so the engine never acquires the mouse and DirectInput never
takes the registration. The thread retakes a lost registration, and after 3 losses a minute (or a failed register) reads the
game's DirectInput mouse itself at 1 kHz. Camera Latency Fix's "Read the Mouse With Raw Input" setting (on by default) picks that
DirectInput read from the start. While the game window is in the foreground with the cursor hidden (or CS's menu showing it) and the
game not paused, the thread confines the cursor with `ClipCursor`, as exclusive mode did. XInput is polled every 1 ms; gamepad look between polls is
the last poll's gain times the stick's integral. Keyboard stays on DirectInput. The source, losses, gamepad and confinement show in
Camera Latency Fix's Debug section.

### Routed and unrouted frames

A **routed** update is native and `FrameKind::World`: it draws the world to the screen (`RenderThread::Routes`). It does not call
Main::DrawFrame. The render thread draws it, or the game thread when its interface can't be recorded alone (a menu that pauses, the
map, a book): those draw scenes, copies and effects between the interface's displays.

Everything else is **unrouted** and renders on the thread that produces it. The render thread is **parked** whenever another thread
renders:

| Frame | Producer thread | Render thread |
|---|---|---|
| Unpaused world update | game thread: CS's game frame; render half on the render thread | renders it, and repeats it |
| World update under a menu that pauses, the map, a book or a menu that draws a 3D scene; a load's last frames under its loading menu | game thread: CS's game frame, then the render half with the interface drawn inline | parked before the render half |
| A menu that freezes its background | game thread, Main::DrawFrame (CS's native drivers inside it) | parked at DrawFrame's entry |
| Main menu | game thread, Main::DrawFrame | parked (or not started yet) |
| Loading screen | serving thread (`RunLoadingScreen`) | parked at the loop's start |
| Bink movie | the movie tick's thread | parked at the tick |
| Main-thread frame outside Main::Update (cell change) | game thread, Main::DrawFrame | parked |

Parking is the only wait between the threads. It happens at route changes (a menu opens, a load starts) and lasts at most one
render frame. The next routed publish wakes the render thread.

Unrouted frames still draw natively. "Unrouted" only means "on the producing thread": the engine's render functions are still not
called. Main::DrawFrame is only the order they are asked in: each one it names is CS's.

## 2. Where things live

All paths are under `src/`.

### Snapshot core (`src/Snapshot/`)

| What | Where | Notes |
|---|---|---|
| `FrameSnapshot`, `BlockId`, `Events`, `MenuStates`, `CameraView` | `Snapshot/FrameSnapshot.h` | The contract. Immutable once published. Blocks are value structs, one per feature. |
| Publish and adopt | `Snapshot/Publication.{h,cpp}` | `RegisterCapture`, `Building()` (game side), `Current()` and `CurrentBlock<T>()` (render side), `Render()`, `GameStep()`, `VisualDelta()`, `StepOnce()`, `HistoryBreak()`, `PaceGameUpdate()`, `CaptureFrame()` for frame-only snapshots. |
| Shared frame state | `Snapshot/CoreFrame.{h,cpp}` | `BlockId::CoreFrame`: sun, DALC, sky flags, near/far, water tiles. |
| Frame camera | `Snapshot/FrameCamera.{h,cpp}` | Per-render camera block, render-owned jitter, previous camera = last drawn. The camera position blend. |
| Presentation clocks and keyed blends | `Snapshot/PresentationClock.{h,cpp}`, `Snapshot/PresentationTrack.{h,cpp}` | The Main and Lane clocks, the Motion Interpolation setting, and the render-side blend of lights and grass bodies. |
| Input thread | `Input/InputThread.{h,cpp}`, `Features/CameraLatencyFix/InputTap.{h,cpp}` | Raw Input mouse, XInput pad, `ClipCursor`; the game's mouse read served from it. |
| Game-visible side effects | `Snapshot/SideEffects.{h,cpp}` | What the engine's render half did that game code reads, listed in the header: stage events, visibility, fades, decal queue, CS's own engine writes. |
| Retire queue | `Snapshot/Retire.{h,cpp}` | Engine lane (drained on the main thread at MainTick, after the frame-job wait) and render lane (drained at adoption). |
| Live-read detector | `Snapshot/EngineReads.{h,cpp}` | `CS_ENGINE_READ`, scopes by half (`RenderHalfScope`, `FrameStartScope`), the check of a read against its thread (`Site::Misplaced`). |
| Copy group | `Snapshot/CopyGroup.{h,cpp}` | The update's CS jobs that read game state, from the game half's start to the update's seal. Only where the simulation lane is not installed do they read engine memory, and then the group holds the engine's later writers. |
| UI command stream | `Snapshot/UiCommandStream.h` | Scaleform calls recorded per stream with a start-state header. |
| Other blocks | `FaceTint`, `PrecipitationOcclusion`, `StealthLights` | Face tint bakes, precipitation projection, stealth light sums. |

### The native drivers (`src/RenderGraph/Native/`)

| What | Where | Notes |
|---|---|---|
| Render thread, routing, park, payload | `RenderThread.{h,cpp}` | `Routes`, `GameFrame`, `RenderHalf`, `OnPublished`, `Park(ParkReason)`, `Superseded`, `TakeStatsLine`. |
| Frame skeleton | `RenderScene.{h,cpp}` | `PrepareRouted` (game half) returns `Scene::Prepared`; `RecordRouted` (render half) records from it. Unrouted world frames run both halves in one call. |
| World, depth, water effects | `RenderWorld.cpp`, `RenderDepth.cpp`, `WaterEffects.cpp`, `WorldPass.{h,cpp}` | CS's replacements for Main::RenderWorld, RenderDepth, RenderWaterEffects. |
| Engine globals and calls | `EngineAccess.h` (`Native::Access`) | One place for engine addresses the drivers use. |
| Native device and present pacing | `NativeDevice.cpp`, `Native.h` (`PacePresent`) | Present pacing runs before any lock. |
| Renderer::Begin's CS part | `RenderGraph/Frame/FrameDriver.h` (`StartRendererFrame`) | Adoption, resize event, menus, revisions, frame clock. |
| Revisions and adoption | `RenderGraph/Frame/Revision.{h,cpp}` | Graph installs and settings adopt at the render owner's frame start. `ReturnPostedFragment` gives an unrendered ticket's scene fragment back. |
| UI producer and replay | `EnginePorts/Scaleform/Renderer.cpp`, `Scaleform.h` | `ProduceUi` records on the game thread; `ReplaySnapshotUi` replays on the render side. |
| ImageSpace, post chain | `EnginePorts/ImageSpace/`, `RenderGraph/Frame/PostChain.cpp` | `BlockId::ImageSpace`, `NativePost`. |
| Menu scenes | DCLF's `Features/MenuViews/MenuScenesNative.cpp`, `MenuScenesShadows.cpp` | Every light scheme with a 3D scene is CS's, and the local map. |
| Engine-render detector | `src/EngineZones.{h,cpp}` | Counts engine render calls per frame kind. |

### DCLF's split frame (`src/Features/DrawcallLimitFix/`)

| What | Where | Notes |
|---|---|---|
| Frame ticket | `SceneRenderer/Render/FrameTicket.h` | The game half's product: frame globals, scene step, installed frame, late-pose plan, sampling sequence, ticket parts, the scene fragment. |
| Game half and render half | `SceneRenderer/Render/FrameDriver.{h,cpp}` | `GameFrameStart` (game), `BeginFrame` (render), `GameHalfEnd`, `TicketSuperseded`. |
| Ticket parts | `FrameDriver.h` `TicketPart`, `RegisterTicketPart`, `TicketPartOf` | WaterScene, SkyRoot, Fades, AnimatedFades, FirstPerson, Portals, Membranes, Precipitation, TreeLodAtlas, GrassShown. A part may have a fold for skipped tickets. |
| Frame values producer | `SceneRenderer/Gpu/FrameValues.{h,cpp}`, `Api/FrameValues.h` | `KickSample` per ticket on the game half; `Kick` per render on the render side; staged records applied in ticket order; `perRender` pools. |
| Scene state per half | `SceneRenderer/Scene/FrameView/` | `InstalledFrame` copied per ticket and adopted per render; `SceneStep`, `RenderSerial`. |
| Shadow light set | `Features/Shadows/Native/LightSet.{h,cpp}` | Captured shadow lights, boards and portal context; the render side reads only this. |
| Portal walk per ticket | `Features/Portals/PortalViews.h` | `FrameContext()`, `FramePrograms()` read the ticket's walk. |
| Cull history | `SceneRenderer/Render/Direct/Cull.h` | `MainStampBefore`: "in view last frame" is the last render that stamped. |
| Load hold | `SceneRenderer/Render/LoadHold.{h,cpp}` | Holds presents after a load until the scene is ready; counts game snapshots and load epochs. |
| Frame audit | `Diagnostics/Scene/FrameAudit.cpp` | Per-shot check that placement rows match their objects. |
| Sun watch | `Features/ShadowMask/SunWatch.cpp` | Logs any change of the sun inputs at the world masks. |

### Cross-thread helpers (`src/Utils/`)

| What | Where | Notes |
|---|---|---|
| Game-thread queue | `Utils/GameThread.{h,cpp}` | `Post` runs a task at the next main tick; `Run` runs now on the main thread, else posts; `UiFrameScope` marks the ImGui frame. CS's writes to game state go through `GameThread::Write`. |
| Thread ownership checks | `Utils/ThreadSide.{h,cpp}`, `Utils/ThreadOwned.h` | `ExpectRender`, `ExpectGame`: log once per call site on the wrong side. `OwnedBy<Side, T>`: a value whose every access is checked. |

### The simulation (`src/Simulation/`)

| What | Where | Notes |
|---|---|---|
| Simulation lane | `Simulation/Lane/Lane.h` | Runs the NPCs' and the world's job lists at their own rate, beside the main iterations. |
| Simulation publication | `Simulation/Publication.h` | Engine writers publish what CS draws, so CS's readers read a sealed step and never engine memory the lane is writing. |
| Physics | `Simulation/Lane/Physics.h` | The Havok step and what may run beside it. |

## 3. One routed update, step by step

Game thread, inside Main::Update's call of Main::DrawFrame (`MainUpdate_DrawFrame` in `Snapshot/Publication.cpp`):

1. **Capture.** Core fields, cameras, menus, events, then every registered feature capture fills its block
   (`Capture(Snapshot::Builder&)`). Engine reads here use `CS_ENGINE_READ(..., CapturePoint, ...)`.
2. **Side effects after the capture** (`SideEffects::AfterCapture`): CS's own engine writes, the decal queue, the actor pre-cull.
3. **Route?** `RenderThread::Routes(snapshot)`. If not, park the render thread, publish and call Main::DrawFrame.
4. **CS's game frame** (`RenderThread::GameFrame`), in DrawFrame's order: the menus' PreDisplay, the WorldPtToScreenPt3 camera,
   the driver's game half (`PrepareRouted`: DCLF's `GameFrameStart` makes the ticket; shadow caster selection and `CaptureSet`;
   Light Limit Fix's `CaptureLights`), the frame jobs and the UI jobs' wait, the UI recorded into the snapshot (`ProduceUi`), the
   save screenshot request, the scene graph's upkeep.
5. **Seal** (`SideEffects::AtSeal`, `CopyGroup::Seal`): the stage events 5-9 that release the engine's later jobs, the fade step,
   the frame counter.
6. **Other plugins' present hooks**, on this thread, where Main::DrawFrame would have run them: those inside Renderer::End
   (`RunPresentHooks`) and the one on DrawFrame's call of End (`RunEndCallHook`). Plugins count frames there, so a skipped hook can
   stop work they spread over frames.
7. **Publish** the snapshot with its payload. `OnPublished` starts or wakes the render thread. A snapshot that was never adopted
   is superseded: its events merge into the new one and its ticket's scene fragment is handed on (`Superseded`,
   `TicketSuperseded`).
8. **Pace** (`Snapshot::PaceGameUpdate`): wait for the next slot of the update-rate cap (setting "Update Rate Cap", Advanced,
   default 60, 0 uncapped).

The test steps (`Testing::OnGamePresent`) run later, after the engine's frame-job wait: a step can run engine code, such as a
`coc`, which must not run beside the engine's job lists.

Lockstep (setting "Multithreaded engine" off under Graphics API, switch `CS_ORG_NATIVE_LOCKSTEP`) starts no render
thread: the game thread runs the render half right after Publish, so input, update and render run in order on one thread, as
frames that draw the interface inline do. There is no update-rate cap or Pace wait, presentation interpolation is off, the
Reflex sleep stays at the input poll and the simulation lane is off (`CS_SIM_LANE=off` unless set). A foreign present does
not wait for the next frame (`RenderThread::ServeForeignPresent`).

Render thread (`RenderThread::RenderHalf`), in a loop:

1. Present pacing (`Native::PacePresent`), then the Reflex sleep (when on), so the render takes the newest snapshot when it wakes.
2. `Frame::Driver::StartRendererFrame`: adopt the newest snapshot or keep the current one (a repeat), apply a resize event, take the
   menus, adopt revisions, run the frame clock. The previous snapshot goes to the retire queue. Then the ported part of Begin's body
   and the face tint bakes' render frame.
3. `RecordRouted(payload.prepared)`: DCLF's `BeginFrame` from the ticket, water work, then the driver's render half (shadow maps
   from the light set, world, post chain).
4. The UI point: `Scaleform::ReplaySnapshotUi(snapshot)`.
5. Renderer::End through CS's Present hook (`RenderFrameEnd`): DCLF's BeforePresent, present, seal, `State::Reset`, the harness's
   render side. Then dynamic resolution's scale for the next frame.

`Renderer::Lock` is taken only for renders that run engine code: volumetric lighting under the console's TVL flags and an
inline interface. In steady play the render thread never takes it.

## 4. The rules that keep it correct

Break one of these and you get one-frame corruption, device losses or hangs that only show in native, often only on repeats or
after loads.

| # | Rule | Why |
|---|---|---|
| 1 | Neither thread waits on the other. The render thread renders the newest snapshot or repeats; the game thread paces itself by the update cap. The only wait between them is a park at a route change. The render thread waits only for the GPU to finish a frame (`PacePresent`), and sleeps for the frame limiter. Its one other wait is `Renderer::Lock`, and only while the console's TVL flags are on; add no other case. The render thread does not wait for DCLF's pool jobs (the frame values' upload job, the cull jobs) either: it names buffers and slots, and the late recording or the GPU reads the values. `ThreadSide::RefuseRenderWait` marks what is left of such waits, reports each site once, and cs-test fails a run that logs it. | Any wait couples frame rates and can deadlock with `Renderer::Lock`. |
| 2 | Game logic stays on the game thread; only rendering moves. | Engine CPU logic (camera updates, menu PreDisplay, light selection bookkeeping) is not rendering and is not thread-safe. |
| 3 | Native never calls the engine's render functions, latches engine draws or reads engine-bound GPU state. Port the work instead. | Engine render code assumes the main thread and live engine state. The engine-render detector guards it. |
| 4 | The render side reads only the snapshot, the payload (ticket, `Prepared`, light set) and its own state. Never live engine memory, never game-half state. | The game thread is already running the next update. The live-read detector counts game-mutated reads in the render half. |
| 5 | The game half never reads render-side state (`Snapshot::Current()`, the render frame, adopted copies). It reads `Snapshot::Building()` and its own state. Feedback the render side posts as immutable messages is allowed: DCLF's visibility readback (`kAccumulated`) and the drawn main cameras the actor pre-cull counts (`SideEffects::PostDrawnView`). | The render thread replaces that state at any time. `Current()` logs an off-thread read once per call site. |
| 6 | CS state shared between the threads is published once and immutable (a const value through `LatestSlot`, a snapshot block or a ticket part), or a lock-free atomic. Don't use `std::atomic<std::shared_ptr>` for a new hand-off: MSVC's takes a lock. No clear-then-refill. | A reader in the gap of a clear-then-refill draws one frame without the sun, or with a wrong portal walk. Mark owned state with `ThreadSide::ExpectRender`/`ExpectGame`. |
| 7 | Game identity and render identity are separate. "A new game frame" keys on the snapshot id; slots and counters key on the render frame. | One update can render several times or not at all. |
| 8 | World state steps once per snapshot (`GameStep()`, `StepOnce`); game-timed motion the player sees (wind, clouds) steps every render by the presented game time (`PresentationClock::StepGameTime`); visual-only animation steps by render delta (`VisualDelta()`). Counts of updates, renders and lane steps are different types (`Snapshot/Ticks.h`). | A repeat must hold the world still; a skipped snapshot must lose no time. |
| 9 | Previous-frame inputs (transforms, palettes, cameras, histories) come from the last render, not the last update. A repeat draws still what did not move. | Otherwise TAA smears moving objects on repeats and motion vectors jump after skipped updates. |
| 10 | A render draws its ticket's row set, with values blended to presentation time. Rows reach the GPU only through staged records applied in ticket order; the blend only lerps between samples those records brought, never a later ticket's set. | Rows of a later ticket draw objects one update ahead of the camera, and a row numbering mismatch reads past the written rows and loses the device. Visibility that pairs with the camera is per ticket too: first person through its ticket part, the third-person body through its rows. |
| 11 | Anything a repeat reads that the game half can change goes in per-render pools or ticket copies, never the newest installed list. | The newest list can name rows this render never wrote. |
| 12 | Events of skipped snapshots merge into the next one; a cut resets histories even if its snapshot was never rendered. | `HistoryBreak()` and `Events::MergeOlder`. |
| 13 | A ticket that retires unrendered returns its scene fragment (`ReturnPostedFragment`) or hands it to the next ticket. Ticket parts with per-update values fold. | A lost fragment stalls the next frame revision forever, so DCLF keeps drawing the old scene. |
| 14 | Engine objects a snapshot names are held keys (`Snapshot::EngineRef`), created and released only on the main thread, through the retire queue. | Engine destructors run on the thread that drops the last reference and touch engine state unlocked. Every holder of them is a row in the holder table ([lifetimes.md](./lifetimes.md)). |
| 15 | Resources are versioned or superseded, never mutated in place while a snapshot can read them. | Resized engine targets keep their view objects, so a cache keyed by pointer reads released images. |
| 16 | Settings reach the frame through the revision lane; game-side code reads bound settings with `.Adopted()`. Writes to engine state go through `GameThread::Write`. | ImGui runs on the render thread. |
| 17 | Window calls from the render thread are asynchronous (`ShowWindowAsync`, `SWP_ASYNCWINDOWPOS`). | `SetWindowPos` waits for the game thread, which owns the window and may be waiting itself. |
| 18 | Engine patches check their original bytes and are fatal on a mismatch. Native-only paths install nothing in guest. | A wrong runtime or another mod's patch must not silently corrupt the frame. |
| 19 | In a menu scheme CS draws, a draw CS cannot compute is fatal, not skipped. A draw whose shader or buffers are not ready yet is left out of that render. | Skipping hides real port gaps; compiling and streaming are normal. |
| 20 | No new switch that only brings back an old path. A diagnostic that only counts or logs may have one. | Old paths rot. |
| 21 | No bounds checks in shaders to hide a CPU-side mismatch. | They would only hide the next mismatch. Fix the producer. |
| 22 | A run's latches and gates have one writer: the thread holding the lease's write window (a commit, or a stage's staging window from `OpenInputs` to its commit). Take the run inside the window, never store it to write later. A route change moves the staging windows with `TransferWrites`. | Latch writes take no lock. A write from another thread tears values or loses them, and shows as a one-frame flicker. `ORG_LATCH_OWNER_CHECK` finds it. |

When you add a feature or a capture:

- Put its game inputs in a block (`RegisterCapture`, `Builder::Set`) or a ticket part, read them on the render side with
  `CurrentBlock<T>()` or `TicketPartOf`.
- Run the game half's engine reads inside the capture scope. Anything read at record time shows in the detector.
- If a value steps with game time, use `StepOnce` or `GameStep()`. If it needs a "previous", take it from what this render side
  drew last.
- If state is written on one thread and read on the other, publish it whole once, and add a `ThreadSide` check.
- A new CS, ORG or OMS thread gets an OS name at its creation site and a row in `tools/cs-test/data/thread-roles.json`;
  `sched-census` fails on a thread without one.
- A CPU-written buffer DCLF reads (t16 or above) calls `DrawcallLimitFix::MirrorFrameBuffer` when it is created, so its
  mirror records every write; a watch that starts at the first read misses that frame's write.

## 5. Testing and debugging

How to stage and run is in [tools/cs-test/README.md](../../tools/cs-test/README.md) and [testing.md](testing.md). For this
mode in particular:

- **Repeats and skipped snapshots.** Guest runs both halves on one thread, so cross-thread races never show there. Test native
  with many repeats (`update-cap30`) and many skipped snapshots (`update-cap240`). The `cadence-*` configs force both
  (`CS_SNAPSHOT_CADENCE=repeat:N|drop:N`).
- **One-frame bugs need bursts.** Shots are a dozen frames apart and miss them. A `burst` step captures consecutive rendered
  frames, labelled fresh or repeat, and `expect.flicker` scores the spikes.
- **The first frames after a load hold** are where most cross-thread bugs show (the render thread's first render after a park).
- **Menu configs belong in every validation set** (`menu-scenes`, `menu-main`, `menu-loading`, `map`): those frames render
  on the game thread.
- **Brightness varies between runs** (eye adaptation, weather). Check that a difference repeats before calling it a regression.
- **Hostile NPCs**: start configs with `tgm`; the pinned-scene steps also stop AI and combat.
- **Saturated CPUs** starve the game to 2-4 updates a second in every mode. `result.json`'s `cpu_load` says so. Don't build
  while timing.
- **Generic struct names** (`Camera`, `Eye`, `Inputs`) in new headers clash in the scene settings catalog generator.

### Detectors and always-on checks

| Check | How to turn it on | What it tells you |
|---|---|---|
| Live-read detector | `--set env.CS_SNAPSHOT_DETECT=1` | `[Snapshot]` tables at loads and exit: engine reads per world frame by site, feature, category and half (capture, game half, record half, frame start, frame end). The record half's game-mutated reads must stay near 0. |
| Misplaced engine reads | always on in development builds | `[Snapshot] misplaced engine read:` once per site, and `report.engine_reads.misplaced_reads`: the render side read a game-mutated object outside a capture, or the game thread made a read tagged as recording. Raw reads are not seen: `tools/check-engine-reads.py` counts those. |
| Engine-render detector | same switch (`CS_ENGINE_ZONES=1` installs only the sites, for Tracy) | `[EngineZones]` tables: engine render calls per frame by kind. Unrouted world frames: 1 (Main::DrawFrame), routed updates 0. |
| Off-thread `Current()` | always on | `[Snapshot] Current() read off the render thread while it renders` names the call site. |
| `ThreadSide` | always on | One line per call site that touches owned state from the wrong thread. |
| `PortalViews` off-thread reads | always on | `MainContext()` read off the walk's thread logs once. |
| Frame audit | always on, per shot | Wrong placement rows, naming whose place a row holds (`land-cocs`). |
| Sun watch | always on, on change, capped | `[DCLF] sun watch:` lines when sun inputs change between renders. |
| Stalled revision | always on | A frame revision not adopted 600 frames after it was planned logs what it waits for. |
| Render thread stats | always on | `[ORG native] routed updates: ...` every 600 updates: fresh and repeat renders, waits by kind (update cap, frame jobs, Reflex, lock), lock held, publish to adoption and to the render's end. |
| Retire stats | at load ends | Snapshots alive, engine references held, each lane's counts (leak check). |

### Device losses and GPU faults

- Every run sets `DXVK_DEBUG=hang` (crash markers; DRED on D3D12). A loss writes `device-lost` with the fault address.
- BasicRHI retries the fault query for 3 s after a loss and decodes addresses that look like a descriptor heap base plus a float
  index. A float "index" means a shader read an index from the wrong buffer: look for a row-numbering mismatch first.
- `BASICRHI_VK_VIEW_REF_POISON=1` points released view refs at an unbound address that names them in the fault report.

## 6. What runs where

Asynchronous: the game update and the render thread; ORG's stream and submission threads; the frame values' sampling job (kicked
per ticket by the game half) and upload job (per render) on one ordered chain; graph builds and shader compiles off the render
thread, switched in by revisions; texture jobs.

Still serial: the render thread's own recording; ORG's submission thread; engine code under the lock for TVL volumetric lighting
and inline interfaces.

## 7. Open items

Defects are in [dclf-open-defects.md](dclf-open-defects.md). What is left of the design:

- **Frames other than the world's are not on the render thread**: menus over the world, the map and the loading screen render on
  the thread that produces them. Moving them needs the inline interface ported first.
- **Repeats never idle the render thread.** With every CPU busy they cost the game about a fifth of its CPU time. A cap at the
  display's rate, when no frame generation needs the extra renders, would give it back without breaking rule 1.
- **Main::DrawFrame still orders three kinds of frame**: the main menu, a menu that freezes its background, and the frames a cell
  change draws outside Main::Update.
- **Image-based lens flares** are not ported. CS forces them off (`BSImageSpace_Init_IBLF`). Turned on by the console, they are an
  error that names them.
- **Local map**: CS draws some passes the engine leaves out, since the engine's membership rule was not found.
- **Improved Camera** has known native gaps ([known-mod-issues.md](known-mod-issues.md)).

## 8. Further reading

- DCLF's own design: [dclf-architecture.md](dclf-architecture.md), [dclf-layout.md](dclf-layout.md).
- Engine subsystems CS took over: [engine/](engine/).
- How the engine splits its own work between threads: [engine-threading/](engine-threading/README.md).
