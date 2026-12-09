# Native render thread: handoff

Start here if you pick up Community Shaders' native mode with no memory of the render-thread work. This page says what the
architecture is, where each part lives, which rules keep it correct, how to test it and what is still open. It is a map. For
depth, follow the links:

- [plans/render-thread-snapshots.md](plans/render-thread-snapshots.md): the roadmap (phases 0 to 7 and the steps after).
- [plans/render-thread-decisions.md](plans/render-thread-decisions.md): every decision, numbered. It is the authoritative record.
  "Decision N" below means entry N there. Add new decisions there, at the end.
- `docs/development/plans/snap*.md` and `post-*.md`: one note per lead, with design, runs and open items. Notes can be stale;
  check the code.
- [testing.md](testing.md) and [tools/cs-test/README.md](../../tools/cs-test/README.md): the test harness.

State as of 2026-11-28 (decision 261): phases 0 to 7 are done, the cleanup and performance steps are done, and routed frames run
fully asynchronously. The interim GPU wait is deleted (decision 260).

## 1. What it is

CS has three ways to draw (see [render-graph.md](render-graph.md)):

| Mode | Switch | Who drives the frame | Thread |
|---|---|---|---|
| Plain D3D11 | `CS_ORG=0` | the engine | main thread |
| Guest | the default graph mode | the engine's hooks; CS's passes run on DXVK beside D3D11 mods | main thread |
| Native | `CS_ORG_NATIVE=1` | CS, from game data; the engine's renderer is not called | CS's render thread for routed frames |

This page is about native. Guest is out of scope for the thread split (decision 5): it stays single-threaded so that mods that
draw with D3D11 still order with CS's draws. Feature code is shared, so guest uses the same snapshot model with a different
producer (hooks fill the blocks, and the frame consumes them at once on the same thread).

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
sample of each source. It draws each source one of its own periods late, blended between its last two completed samples
([plans/presentation-interpolation.md](plans/presentation-interpolation.md), decisions 368-373):

- **Two clocks** (`Snapshot/PresentationClock`): Main (the camera position, the player, the mount, first person) and Lane
  (everything the lane writes). Each maps source time to wall time from arrivals and presents at now - (period + jitter margin).
  In lockstep or with the lane off both use one delay. A history break, teleport, cut, load, pause or non-world frame resets them
  (the frame is inactive and draws the newest samples).
- **What blends**: the camera position (`FrameCamera`, before late look), the game-driven part of the camera's heading (decision
  372), DCLF's rows and palette blocks (`FrameValues::BlendDrawn`), Light Limit Fix's captured lights, Grass Collision's bodies and
  the sun cascades' caster spheres (`Snapshot/PresentationTrack`), and texture transforms. Each keeps up to three timed samples. A
  jump over 1024 units, a large rotation step or a new owner draws the newest sample. Mouse and gamepad look stay immediate
  (late look). No extrapolation, and the render thread never evaluates animation: it lerps published poses.
- **The eye**: native's per-frame block takes the drawn camera's position (the blend, then a late look orbit) as `CameraPosAdjust`,
  so the eye is at the origin of camera-relative space as shaders assume (view rays from positions alone). Records are absolute and
  made relative to it per render. Values a capture made relative to the snapshot camera are moved by the difference (Grass
  Collision's bodies, the sky root), and Skylighting's occlusion map is placed at the frame eye (skyflicker, decision proposed).
- **The setting**: "Motion Interpolation" (Advanced, Simulation Lane card; on by default; saved as `Advanced."Motion
  Interpolation"`). Each capture takes it into `FrameSnapshot::motionInterp`, and a render follows the snapshot it adopted
  (`Frame::enabled`), so a change never lands mid-frame. `CS_MOTION_INTERP` (cs-test `cs.motion_interp`) overrides it when set.
  Game-half readers (culling guards) use `PresentationClock::Enabled()`, the newest capture's value. Off, a ticket carries no sample
  times, so nothing blends and held entries draw their newest sample and leave.
- **Cost**: one main pass of delay on the player's position and the camera position, one lane step (plus margin) on NPCs and
  physics; about 1 ms of producer time a render at 80 skinned actors on DCLF's frame-values pool thread (presrows.md).
- **Debug**: the Simulation Lane card's Debug section shows both clocks (period, delay, margin, alpha, samples, late renders,
  resets) and the entries each blend holds.

### The input thread

Native reads the mouse and the gamepad on the input thread (`Input/InputThread`, decision 368), not through the game's DirectInput
read. Mouse counts come from Raw Input on a message-only window (`RIDEV_INPUTSINK`, never `RIDEV_NOLEGACY`), counted only while a
window of the process is in the foreground. The game's mouse read (`BSWin32MouseDevice::Poll`'s device read) is served from the
thread's totals with no device call (`CameraLatencyFix/InputTap`), so the engine never acquires the mouse and DirectInput never
takes the registration. The thread retakes a lost registration, and after 3 losses a minute (or a failed register) reads the
game's DirectInput mouse itself at 1 kHz. Camera Latency Fix's "Read the Mouse With Raw Input" setting (on by default) picks that
DirectInput read from the start. While the game window is in the foreground with the cursor hidden and the game not paused, the
thread confines the cursor with `ClipCursor`, as exclusive mode did. XInput is polled every 1 ms; gamepad look between polls is
the last poll's gain times the stick's integral. Keyboard stays on DirectInput. The source, losses, gamepad and confinement show in
Camera Latency Fix's Debug section.

### Routed and unrouted frames

A **routed** update is native, `FrameKind::World`, not paused, no map open, and not the debug camera path
(`RenderThread::Routes`). It does not call Main::DrawFrame. The render thread draws it.

Everything else is **unrouted** and renders on the thread that produces it, with the render thread **parked** (decision 226,
TH-a in [plans/snap7-thread.md](plans/snap7-thread.md)):

| Frame | Producer thread | Render thread |
|---|---|---|
| Unpaused world update | game thread: CS's game frame; render half on the render thread | renders it, and repeats it |
| A routed update whose UI jobs opened a pausing menu or the map | game thread (interface drawn inline) | parked |
| Menu over world, paused menus, menu scenes, map, local map | game thread, Main::DrawFrame (CS's native drivers inside it) | parked at DrawFrame's entry |
| Main menu | game thread, Main::DrawFrame | parked (or not started yet) |
| Loading screen | serving thread (`RunLoadingScreen`) | parked at the loop's start |
| Bink movie | the movie tick's thread | parked at the tick |
| Main-thread frame outside Main::Update (cell change) | game thread, Main::DrawFrame | parked |

Parking is the only wait between the threads. It happens at route changes (a menu opens, a load starts) and lasts at most one
render frame. The next routed publish wakes the render thread.

Unrouted frames still draw natively. "Unrouted" only means "on the producing thread": the engine's render functions are still not
called (phase 3 to 5 ports; a native world frame makes one engine render call, Main::DrawFrame itself, decision 194; a routed
update makes none).

## 2. Where things live

All paths are under `src/`.

### Snapshot core (`src/Snapshot/`)

| What | Where | Notes |
|---|---|---|
| `FrameSnapshot`, `BlockId`, `Events`, `MenuStates`, `CameraView` | `Snapshot/FrameSnapshot.h` | The contract. Immutable once published. Blocks are value structs, one per feature (decision 22). |
| Publish and adopt | `Snapshot/Publication.{h,cpp}` | `RegisterCapture`, `Building()` (game side), `Current()` and `CurrentBlock<T>()` (render side), `Render()`, `GameStep()`, `VisualDelta()`, `StepOnce()`, `HistoryBreak()`, `PaceGameUpdate()`, `CaptureFrame()` for frame-only snapshots. |
| Shared frame state | `Snapshot/CoreFrame.{h,cpp}` | `BlockId::CoreFrame`: sun, DALC, sky flags, near/far, water tiles (decision 20). |
| Frame camera | `Snapshot/FrameCamera.{h,cpp}` | Per-render camera block, render-owned jitter, previous camera = last drawn (decisions 41, 42). The camera position blend (370, 372). |
| Presentation clocks and keyed blends | `Snapshot/PresentationClock.{h,cpp}`, `Snapshot/PresentationTrack.{h,cpp}` | The Main and Lane clocks, the Motion Interpolation setting, and the render-side blend of lights and grass bodies (decisions 370, 371). |
| Input thread | `Input/InputThread.{h,cpp}`, `Features/CameraLatencyFix/InputTap.{h,cpp}` | Raw Input mouse, XInput pad, `ClipCursor`; the game's mouse read served from it (decision 368). |
| Game-visible side effects | `Snapshot/SideEffects.{h,cpp}` | What the engine's render half did that game code reads (S1-S25 in [plans/render-side-effects.md](plans/render-side-effects.md)): stage events, visibility, fades, decal queue, CS's own engine writes. |
| Retire queue | `Snapshot/Retire.{h,cpp}` | Engine lane (drained on the main thread at MainTick, after the frame-job wait) and render lane (drained at adoption). |
| Live-read detector | `Snapshot/EngineReads.{h,cpp}` | `CS_ENGINE_READ`, scopes by half (`RenderHalfScope`, `FrameStartScope`). |
| UI command stream | `Snapshot/UiCommandStream.h` | Scaleform calls recorded per stream with a start-state header (decision 62). |
| Other blocks | `FaceTint`, `PrecipitationOcclusion`, `StealthLights` | Face tint bakes (128), precipitation projection (220), stealth light sums (44). |

### The native drivers (`src/RenderGraph/Engine/Native/`)

| What | Where | Notes |
|---|---|---|
| Render thread, routing, park, payload | `RenderThread.{h,cpp}` | `Routes`, `GameFrame`, `RenderHalf`, `OnPublished`, `Park(ParkReason)`, `Superseded`, `TakeStatsLine`. Design: [plans/snap7-thread.md](plans/snap7-thread.md). |
| Frame skeleton | `RenderScene.{h,cpp}` | `PrepareRouted` (game half) returns `Scene::Prepared`; `RecordRouted` (render half) records from it. Unrouted world frames run both halves in one call. |
| World, depth, water effects | `RenderWorld.cpp`, `RenderDepth.cpp`, `WaterEffects.cpp`, `WorldPass.{h,cpp}` | CS's replacements for Main::RenderWorld, RenderDepth, RenderWaterEffects (decisions 109, 122, 142, 151). |
| Engine globals and calls | `EngineAccess.h` (`Native::Access`) | One place for engine addresses the drivers use (decision 230). |
| Native device and present pacing | `NativeDevice.cpp`, `Native.h` (`PacePresent`) | Present pacing runs before any lock (post-perf 4.3). |
| Renderer::Begin's CS part | `RenderGraph/Frame/FrameDriver.h` (`StartRendererFrame`) | Adoption, resize event, menus, revisions, frame clock. |
| Revisions and adoption | `RenderGraph/Frame/Revision.{h,cpp}` | Graph installs and settings adopt at the render owner's frame start. `ReturnPostedFragment` (decision 251). |
| UI producer and replay | `RenderGraph/Engine/Scaleform/Renderer.cpp`, `Scaleform.h` | `ProduceUi` records on the game thread; `ReplaySnapshotUi` replays on the render side. |
| ImageSpace, post chain | `RenderGraph/Engine/ImageSpace/`, `RenderGraph/Frame/PostChain.cpp` | `BlockId::ImageSpace` (decision 54), `NativePost` (133). |
| Menu scenes | `Features/MenuViews/MenuScenesNative.cpp`, `MenuScenesShadows.cpp` | Every light scheme with a 3D scene is CS's (decision 210); local map (225). |
| Engine-render detector | `EngineZones.{h,cpp}` | Counts engine render calls per frame kind (decisions 18, 57, 59). |

### DCLF's split frame (`src/Features/DrawcallLimitFix/`)

| What | Where | Notes |
|---|---|---|
| Frame ticket | `Core/Render/FrameTicket.h` | The game half's product: frame globals, scene step, installed frame, late-pose plan, sampling sequence, ticket parts, the scene fragment. |
| Game half and render half | `Core/Render/FrameDriver.{h,cpp}` | `GameFrameStart` (game), `BeginFrame` (render), `GameHalfEnd`, `TicketSuperseded`. |
| Ticket parts | `FrameDriver.h` `TicketPart`, `RegisterTicketPart`, `TicketPartOf` | WaterScene, SkyRoot, Fades, AnimatedFades, FirstPerson, Portals. A part may have a fold for skipped tickets (decision 237). |
| Frame values producer | `Core/Gpu/FrameValues.{h,cpp}`, `Api/FrameValues.h` | `KickSample` per ticket on the game half; `Kick` per render on the render side; staged records applied in ticket order (decision 252); `perRender` pools. |
| Scene state per half | `Core/Scene/FrameView/` | `InstalledFrame` copied per ticket and adopted per render (TH-m); `SceneStep`, `RenderSerial`. |
| Engine-read window | `Core/Engine/EngineReadWindow.h` | Open from the game half's start to the update's close. Render-kicked jobs take no lease (decision 223). |
| Shadow light set | `Features/Shadows/Native/LightSet.{h,cpp}` | Captured shadow lights, boards and portal context; the render side reads only this (decisions 204, 227). |
| Portal walk per ticket | `Features/Portals/PortalViews.h` | `FrameContext()`, `FramePrograms()` read the ticket's walk (decisions 257, 259). |
| Cull history | `Core/Render/Direct/Cull.h` | `MainStampBefore`: "in view last frame" is the last render that stamped (decision 259). |
| Load hold | `Core/Render/LoadHold.{h,cpp}` | Holds presents after a load until the scene is ready; counts game snapshots and load epochs (decision 75). |
| Frame audit | `Diagnostics/Scene/FrameAudit.cpp` | Per-shot check that placement rows match their objects (decision 247). |
| Sun watch | `Features/ShadowMask/SunWatch.cpp` | Logs any change of the sun inputs at the world masks (decision 258). |

### Cross-thread helpers (`src/Utils/`)

| What | Where | Notes |
|---|---|---|
| Game-thread queue | `Utils/GameThread.{h,cpp}` | `Post` runs a task at the next main tick; `Run` runs now on the main thread, else posts; `UiFrameScope` marks the ImGui frame (decision 197). |
| Thread ownership checks | `Utils/ThreadSide.{h,cpp}` | `ExpectRender`, `ExpectGame`: log once per call site on the wrong side (decision 261). |

## 3. One routed update, step by step

Game thread, inside Main::Update's call of Main::DrawFrame (`MainUpdate_DrawFrame` in `Snapshot/Publication.cpp`):

1. **Capture.** Core fields, cameras, menus, events, then every registered feature capture fills its block
   (`Capture(Snapshot::Builder&)`). Engine reads here use `CS_ENGINE_READ(..., CapturePoint, ...)`.
2. **Side effects after the capture** (`SideEffects::AfterCapture`): CS's own engine writes (`State::WriteCsEngineState`), the
   decal queue, the actor pre-cull.
3. **Route?** `RenderThread::Routes(snapshot)`. If not, publish and call Main::DrawFrame as before (the render thread is parked
   at its entry).
4. **CS's game frame** (`RenderThread::GameFrame`), in DrawFrame's order: the menus' PreDisplay, the WorldPtToScreenPt3 camera,
   the driver's game half (`PrepareRouted`: DCLF's `GameFrameStart` makes the ticket; shadow caster selection and `CaptureSet`;
   Light Limit Fix's `CaptureLights`), the frame jobs and the UI jobs' wait, the UI recorded into the snapshot (`ProduceUi`), the
   save screenshot request, the scene graph's upkeep.
5. **Close the engine-read window**, then `SideEffects::AfterRenderHalf` (stage events 5-9, the render-unsafe clear, fades S8).
6. **Test steps** (`Testing::OnGamePresent`), then **publish** the snapshot with its payload. `OnPublished` starts or wakes the
   render thread. A snapshot that was never adopted is superseded: its events merge into the new one and its ticket's scene
   fragment is handed on (`Superseded`, `TicketSuperseded`).
7. **Pace** (`Snapshot::PaceGameUpdate`): wait for the next slot of the update-rate cap (setting "Update Rate Cap", Advanced,
   default 60, 0 uncapped; `State::updateRateCap`).

Render thread (`RenderThread::RenderHalf`), in a loop:

1. Present pacing (`Native::PacePresent`, decision 275), then the Reflex sleep (when on), so the render takes the newest
   snapshot when it wakes.
2. `Frame::Driver::StartRendererFrame`: adopt the newest snapshot or keep the current one (a repeat), apply a resize event, take the
   menus, adopt revisions, run the frame clock. The previous snapshot goes to the retire queue. Then the ported part of Begin's body
   and the face tint bakes' render frame.
3. `RecordRouted(payload.prepared)`: DCLF's `BeginFrame` from the ticket, water work, then the driver's render half (shadow maps
   from the light set, world, post chain).
4. The UI point: `Scaleform::ReplaySnapshotUi(snapshot)`.
5. Renderer::End through CS's Present hook (`RenderFrameEnd`): DCLF's BeforePresent, present, seal, `State::Reset`, the harness's
   render side. Then dynamic resolution's scale for the next frame.

`Renderer::Lock` is taken only for renders that run engine code: volumetric lighting under the console's TVL flags and an
inline interface (decisions 246, 271). In steady play the render thread never takes it.

## 4. The rules that keep it correct

Each rule has the decision that set it and why it exists. Break one and you get one-frame corruption, device losses or hangs that
only show in native, often only on repeats or after loads.

| # | Rule | Decisions | Why |
|---|---|---|---|
| 1 | Neither thread waits on the other. The render thread renders the newest snapshot or repeats; the game thread paces itself by the update cap. The only wait is a park at a route change. | 1, 2, 226, 260 | The goal of the roadmap. Any wait couples frame rates and can deadlock with `Renderer::Lock`. |
| 2 | Game logic stays on the game thread; only rendering moves. | 8 | Engine CPU logic (camera updates, menu PreDisplay, light selection bookkeeping) is not rendering and is not thread-safe. |
| 3 | Port first: native never calls the engine's render functions, latches engine draws or reads engine-bound GPU state. | 3, 194 | Engine render code assumes the main thread and live engine state. The engine-render detector guards it. |
| 4 | The render side reads only the snapshot, the payload (ticket, `Prepared`, light set) and its own state. Never live engine memory, never game-half state. | 201, 211, 219, 224, 227 | The game thread is already running the next update. The live-read detector counts game-mutated reads in the render half (0.02 per world frame, one-time reads). |
| 5 | The game half never reads render-side state (`Snapshot::Current()`, the render frame, adopted copies). It reads `Snapshot::Building()` and its own state. Feedback the render side posts as immutable messages is allowed: DCLF's visibility readback (`kAccumulated`) and the drawn main cameras the actor pre-cull counts (`SideEffects::PostDrawnView`). | 244, 253, post-ghost | The render thread replaces that state at any time. `Current()` logs an off-thread read once per call site. |
| 6 | CS state shared between the threads is published once and immutable (an atomic `shared_ptr` of a const value, or a ticket part), or atomic. No clear-then-refill. | 227, 257, 258, 261 | Clear-then-refill caused F2 (portal walk) and the missing-sun frame. Mark owned state with `ThreadSide::ExpectRender`/`ExpectGame`. |
| 7 | Game identity and render identity are separate. "A new game frame" keys on the snapshot id; slots and counters key on the render frame. | 26, 35, 49 | One update can render several times or not at all. |
| 8 | World state steps once per snapshot (`GameStep()`, `StepOnce`); visual-only animation steps by render delta (`VisualDelta()`). | 23, 27, 49 | A repeat must hold the world still; a skipped snapshot must lose no time. |
| 9 | Previous-frame inputs (transforms, palettes, cameras, histories) come from the last render, not the last update. A repeat draws still what did not move. | 41, 43, 245, 252 | Otherwise TAA smears moving objects on repeats and motion vectors jump after skipped updates. |
| 10 | A render draws its ticket's row set, with values blended to presentation time. Rows reach the GPU only through staged records applied in ticket order; the blend only lerps between samples those records brought, never a later ticket's set. | 252, 260, 371 | An upload that sent a later ticket's rows drew objects one update ahead of the camera, and a row numbering mismatch read past written rows (the device loss). Visibility that pairs with the camera is per ticket too: first person through its ticket part, the third-person body through its rows (decision 274). Values blend so bodies, camera, lights and grass move evenly between updates (presentation interpolation above). |
| 11 | Anything a repeat reads that the game half can change goes in per-render pools or ticket copies, never the newest installed list. | 255, 260 | Texture-transform rows sampled from the newest list caused purple fires and the device loss. |
| 12 | Events of skipped snapshots merge into the next one; a cut resets histories even if its snapshot was never rendered. | 50, 71 | `HistoryBreak()` and `Events::MergeOlder`. |
| 13 | A ticket that retires unrendered returns its scene fragment (`ReturnPostedFragment`) or hands it to the next ticket. Ticket parts with per-update values fold. | 251, TH-o, 237 | A lost fragment stalls the next frame revision forever (DCLF drew the exterior with the interior camera). |
| 14 | Engine objects a snapshot names are held keys (`Snapshot::EngineRef`), created and released only on the main thread, through the retire queue. | 99, 100, 138, 139 | Engine destructors run on the thread that drops the last reference and touch engine state unlocked. |
| 15 | Resources are versioned or superseded, never mutated in place while a snapshot can read them. | 102, 103, 235, 250 | Resized engine targets keep their view objects; caching by pointer read released images. |
| 16 | Settings reach the frame through the revision lane; game-side code reads bound settings with `.Adopted()`. ImGui writes into engine state go through `GameThread::Post`. | 81, 82, 197, 199 | ImGui runs on the render thread. |
| 17 | Window calls from the render thread are asynchronous (`ShowWindowAsync`, `SWP_ASYNCWINDOWPOS`). | 244 | `SetWindowPos` on the render thread waited for the game thread, which waited for the lock. |
| 18 | Engine patches check their original bytes and are fatal on a mismatch. Native-only paths install nothing in guest. | 33, 97 | A wrong runtime or another mod's patch must not silently corrupt the frame. |
| 19 | In an owned menu scheme, a draw CS cannot compute is fatal, not skipped. A draw whose shader or buffers are not ready yet is left out of that render. | 149, 169, 242 | Skipping hides real port gaps; compiling and streaming are normal. |
| 20 | No new switch that only brings back an old path. A diagnostic that only counts or logs may have one. | 230, BRIEF | Old paths rot. The three roadmap switches stay: `CS_SNAPSHOT_DETECT`, `CS_SNAPSHOT_CADENCE`, `CS_ENGINE_ZONES`. |
| 21 | No bounds checks in shaders to hide a CPU-side mismatch. | DV8-b in 260 | They would only hide the next mismatch. Fix the producer. |

When you add a feature or a capture:

- Put its game inputs in a block (`RegisterCapture`, `Builder::Set`) or a ticket part, read them on the render side with
  `CurrentBlock<T>()` or `TicketPartOf`.
- Run the game half's engine reads inside the capture scope. Anything read at record time shows in the detector.
- If a value steps with game time, use `StepOnce` or `GameStep()`. If it needs a "previous", take it from what this render side
  drew last.
- If state is written on one thread and read on the other, publish it whole once, and add a `ThreadSide` check.
- A new CS, ORG or OMS thread gets an OS name at its creation site and a row in `tools/cs-test/data/thread-roles.json`;
  `sched-census` fails on a thread without one (decision 284).
- A CPU-written buffer DCLF reads (t16 or above) calls `DrawcallLimitFix::MirrorFrameBuffer` when it is created, so its
  mirror records every write; a watch that starts at the first read misses that frame's write (decision 288).

## 5. Testing and debugging

### cs-test basics

`python tools/cs-test/cs_test.py`. Full reference: [tools/cs-test/README.md](../../tools/cs-test/README.md) and
[testing.md](testing.md).

- **Stage, then run.** `stage <worktree> --name <stage> --preset Dev-Fast`, then `run <mode>+<config> --stage <stage>`. Stages do
  not copy DXVK or Streamline DLLs: copy them from an existing stage (`CS AB nfg`) or pipelines rebuild and frame generation may
  break.
- **Modes:** `native-vulkan`, `native-d3d12`, `guest`, `d3d11`. Compose with a scenario: `native-vulkan+quick`.
- **Lab slots** run several games at once (`D:\CSLab`). Perf, VRAM, uncapped and PresentMon runs are exclusive. Set
  `CS_TEST_BACKGROUND=1` when someone is using the machine: no focus change, no mouse moves.
- **Displays may sleep** during runs. That does not change frame rates (`CS_TEST_KEEP_DISPLAY_ON=1` keeps them on).
- **CPU saturation.** Other processes that keep every CPU busy starve the game to 2-4 updates per second in every mode. The game
  runs above normal priority; `result.json` `cpu_load` and a summary clause report saturation (decision 241). Do not build while
  timing.
- **Thread census.** `--set run.census=true` records the game's threads beside the run and writes the CPU invariant (I-1 to I-4)
  into `result.json`'s `sched`; `sched-census` turns it on, `+sched-invariant` adds the limits. `run.affinity = N` limits the game
  to its first N CPUs to simulate a smaller machine. See [cpu-scheduling.md](plans/cpu-scheduling.md).
- **A fatal in a test run** ends the process at once with outcome `failed` and reason `fatal: <area>: <why>`; outside a test
  run the message box still shows (decision 288).
- **SE 1.5.97 runs:** the recipe is in [sched-p3.md](plans/sched-p3.md); pass `--set 'expect.shot_refs=[]'`, since the
  references are AE's.
- **`no-progress`** outcome: a native run with a `mark` step whose render thread never ran between world-ready and exit (the world
  stayed on Main::DrawFrame, for example under an open menu). Its perf numbers are invalid.
- **Timing:** Dev-Fast is /Od. Say so when you quote it. `game.uncapped = true` turns off SSE Display Tweaks' limiter and makes the
  run exclusive. Read the `[Perf]` lines and the render thread's stats line (below).

### The suite and what each part guards

- **Pinned scenes** (decision 236). The autoload save is a guard fight. Suite configs run `tgm`, `tai`, `tcai`, restore the save's
  position and heading, close the Health Low tutorial, set 13:00 with timescale 0 and lock the weather. Two native runs then agree
  closely enough for references.
- **Reference shots** (decision 180): `expect.shot_refs` in about 30 configs. `ref accept <run>` by hand only, after looking at the
  shots; commit `tools/cs-test/refs.json`. PNGs live in `C:\Modding\CS-AB\refs`. A shot showing a known bug stays out of
  `shot_refs` until it is fixed.
- **Bursts and flicker** (decision 249): a `burst` step captures consecutive rendered frames on the render side, labelled
  fresh or repeat. `cstest/flicker.py` scores one-frame spikes; `expect.flicker` sets `max_spike` (20) and `max_tiles` (8), and
  `[expect.flicker.bursts.<name>]` sets one burst's own limits for real motion (decision 258). Bursts after loads catch
  post-load corruption (decision 255).
- **Cadence configs** (`cadence-repeat`, `cadence-drop`, `cadence-drop-cells`, `cadence-still` with `tools/cs-test/cadence.py`):
  `CS_SNAPSHOT_CADENCE=repeat:N|drop:N` forces repeats and skipped snapshots.
- **Update-rate configs:** `update-cap30`, `update-cap240`, `cap30` (composable), `mvec-turn` (motion on repeats).
- **Stress:** `window-resize-stress-taa` (resizes, references), `graph-switches` (twelve cocs between CPU and GPU pipelines),
  `land-cocs` (placement rows after cocs), `dragonsreach-bursts` (broken repeat renders), `flicker-scenes`.
- **Menus and frame kinds:** `menu-scenes`, `menu-scenes-features-off`, `menu-main`, `menu-loading`, `menu-loadscreens`,
  `menu-items`, `menu-lockpick`, `menu-book`, `menu-ui`, `map`, `map-local`, `facegen`, `first-person-switch`.
- **Merge checks** used by the director (one set, run on every merge, more where the change reaches): `native-vulkan+quick`,
  `guest+quick`, `native-d3d12-quick`, `native-interior`, `native-tour`, `native-river`, `cadence-drop-cells`,
  `first-person-switch`, `menu-scenes`, `flicker-scenes`, `update-cap30`/`update-cap240`. Menu-over-world configs belong in every
  validation set (decision 159).

### Detectors and always-on checks

| Check | How to turn it on | What it tells you |
|---|---|---|
| Live-read detector | `--set env.CS_SNAPSHOT_DETECT=1` | `[Snapshot]` tables at loads and exit: engine reads per world frame by site, feature, category and half (capture, game half, record half, frame start, frame end). The record half's game-mutated reads must stay near 0. |
| Engine-render detector | same switch (`CS_ENGINE_ZONES=1` installs only the sites, for Tracy) | `[EngineZones]` tables: engine render calls per frame by kind. Native world frames: 1 (Main::DrawFrame), routed updates 0. |
| Off-thread `Current()` | always on | `[Snapshot] Current() read off the render thread while it renders` names the call site. |
| `ThreadSide` | always on | One line per call site that touches owned state from the wrong thread. |
| `PortalViews` off-thread reads | always on | `MainContext()` read off the walk's thread logs once. |
| Frame audit | always on, per shot | Wrong placement rows, naming whose place a row holds (`land-cocs`). |
| Sun watch | always on, on change, capped | `[DCLF] sun watch:` lines when sun inputs change between renders. |
| Stalled revision | always on | A frame revision not adopted 600 frames after it was planned logs what it waits for (decision 251). |
| Render thread stats | always on | `[ORG native] routed updates: ...` every 600 updates: fresh and repeat renders, waits by kind (update cap, frame jobs, Reflex, lock), lock held, publish to adoption and to the render's end. |
| Retire stats | at load ends | Snapshots alive, engine references held, each lane's counts (leak check). |

### Device losses and GPU faults

- Every run sets `DXVK_DEBUG=hang` (crash markers; DRED on D3D12). A loss writes `device-lost` with the fault address.
- BasicRHI retries the fault query for 3 s after a loss and decodes addresses that look like a descriptor heap base plus a float
  index (decision 248). A float "index" means a shader read an index from the wrong buffer: look for a row-numbering mismatch first.
- `BASICRHI_VK_VIEW_REF_POISON=1` points released view refs at an unbound address that names them in the fault report (decision
  244).
- Symbolize a crash against the staged build's PDB of the same commit (`build/Dev-Fast/CommunityShaders.pdb`).
- Do not link while a test game runs: the game holds the PDB (LNK1201).

### Tools outside the repository

The director's scripts live in `C:\Users\matth\source\repos\SARP\external_refs\org-port-worktrees\perf-tools\` and are not part
of this repository. Treat them as examples, not as a supported interface:

- `director/mkwt.sh <round> <name>`: a worktree `<round>-<name>` on branch `<round>/<name>` from `org_integration`, with
  submodules from the main checkout. Run one at a time (the git config lock).
- `director/check.sh <tag> <configs...>`: build the main checkout (Dev-Fast), stage it as `dir` on the `CS AB nfg` base, copy the
  DXVK and Streamline DLLs, run the configs in parallel lab slots with `CS_TEST_BACKGROUND=1`.
- `director/build-wt.cmd`, `build.cmd`, `release.cmd`, `dxvk.cmd`, `helper.cmd`: builds.
- `sampler.py`: a no-admin stack sampler for one thread (never walk a suspended thread). `trun.sh`, `load.py`, `buckets.py`:
  Tracy captures and their attribution. `gensites2.py`: the engine-render detector's site table (Ghidra over HTTP).
- `BRIEF*.md`: the briefs given to lead agents. BRIEF7 lists the standing rules and the observe-then-switch method.

### Traps

- **Brightness varies between runs** (eye adaptation, weather). Check reproducibility before calling a picture a regression.
- **Repeats hide bugs from guest.** Guest runs both halves on one thread, so cross-thread races never show there. Test native at
  cap 30 (many repeats) and cap 240 (many skipped snapshots).
- **One-frame bugs need bursts.** Shots are a dozen frames apart and miss them.
- **The first frames after a load hold** are where most cross-thread bugs showed (the render thread's first render after a park).
- **Unity builds hide missing includes.** Check changed files with `-DSC_UNITY_BUILD=OFF` before pushing.
- **Generic struct names** (`Camera`, `Eye`, `Inputs`) in new headers clash in the scene settings catalog generator (decision 220).
- **Hostile NPCs**: start configs with `tgm`; the pinned-scene steps also stop AI and combat.

## 6. Performance

Measured by post-perf ([plans/post-perf.md](plans/post-perf.md), decision 233) on an RTX 5080 at 1080p, then rechecked after the
interim wait was deleted (decision 260).

- **The game thread does not wait on the render thread.** It spends 87-92% of its time in the update cap's wait and under 0.3% in
  any other wait. It holds 30, 60 and 240 updates per second whatever the render rate (60 at 58 fps in 4K and at 225 fps).
- **The render thread does not wait on the game.** Its rate follows the GPU: 146-149 fps in perf-taa at any cap, 137 fps with the
  game thread saturated by 40 extra actors.
- **Repeats:** 1.4-2.8 renders per update at cap 60. At cap 240 about 42% of updates are never rendered (newest wins).
- **Latency** (decisions 275, 276): a look poll reaches the camera two updates later in the engine; CS adds about 6 ms
  (poll to Present 41.8 ms at cap 60, 71.1 at cap 30, /O2). Snapshot age at Present 9.3 ms at cap 60, 17.7 at cap 30.
- **Render thread CPU:** 1.2-1.9 ms per render in an optimized build. These scenes are GPU-bound on Vulkan.
- **Lock:** `Renderer::Lock` is held 0 in steady play since snap7-lock (decision 246); before, 2-3.4 s per 10 s.
- **After the interim wait went:** Vulkan 143.6 -> 143.3 fps, D3D12 88.7 -> 91.0 fps (Dev-Fast, CPUs busy).
- **Fixed by post-perf:** one Streamline simulation id per update; Reflex sleeps on the render thread before each adoption (a frame
  limit now limits renders, not updates); present pacing runs before the lock.

What runs asynchronously: the game update and the render thread; ORG's stream and submission threads; the frame values' sampling
job (kicked per ticket by the game half) and upload job (per render) on one ordered chain; graph builds and shader compiles off the
render thread, switched in by revisions; texture jobs.

What is still serial: the render thread's own recording; ORG's submission thread (39% busy in perf-taa, the next serial stage);
engine code under the lock for resizes, TVL volumetric lighting and inline interfaces.

Design decisions recorded for later (post-perf section 7):

| Id | Decision | Status |
|---|---|---|
| D-1 | Port Renderer::Begin's and End's bodies so the render side never takes the engine lock. | Mostly done (decisions 246, 271): steady play and resizes are lock-free. Left: TVL volumetric lighting and the inline interface. |
| D-2 | Repeats never idle the render thread; consider a display-rate cap when no frame generation needs the extra renders. | Open. Repeats cost the game about a fifth of its CPU when the machine is saturated (decision 241). Keep the never-wait rule. |
| D-3 | DCLF's animated fade batch was shared; the game thread waited in `WaitAnimatedDrain`. | Done (decision 237): a ticket part with a fold. |
| D-4 | Render non-world frame kinds (menus over the world, map, loading screen) on the render thread. | Open. Needs the inline interface (`interfaceInline`) ported first. Parks were 0 in steady-play windows. |
| D-5 | ORG's submission thread is the next serial stage. | Open, not measured since the wait went. |
| D-6 | The interim wait hid GPU-bound time inside the depth commit. | Done: the wait is deleted (decision 260). |

## 7. Open items

Status as of 2026-11-28. Names in brackets are the lead notes with the detail.

### Render thread and correctness

1. **Driver-side reset hang** (decisions 264, 267, 270; [plans/post-hang.md](plans/post-hang.md),
   [plans/post-hang2.md](plans/post-hang2.md), [plans/rel-hang.md](plans/rel-hang.md)): seen twice (menu-scenes, land-cocs),
   then 34 clean runs. A thread spins inside the NVIDIA driver's `vkResetCommandBuffer` while every queue's progress is
   complete. No CS-side ordering cause found: teardowns only free their own lists under their pools' claims. Both samples began
   in the first frame after a render ownership change. On the next hang, read the hang report's long-reset line (names the
   list and its last submission), then send the NVIDIA draft in rel-hang section 4.
3. **Resize follow-ups** (decision 271, [plans/rel-resize.md](plans/rel-resize.md)): a resize that needs a target the startup
   set did not make is fatal (1080p to 4K adds a luminance step); native's post chain output is sized to the old build and still
   relies on BasicRHI's clip. A menu open across a resize keeps its old layout until reopened.
4. **Render-side reads left after rel-writes** (decision 269): Skin's `Observe` walks a geometry's parents on the render side,
   Horizon Fix reads `farWaterDistanceFn` per frame, and debug panels (TerrainShadows, WetnessEffects, CS Editor's first data
   load) read live engine state in ImGui. The Effects11 races other than the grading lag are reviewed in code only (no ENB
   preset in the lab).
5. **Dim sun after a load** (decision 269): after a coc the world draws with the weather's sunlight until Physical Sky's light
   arrives, normally 4-5 updates; once 78 updates under CPU load (a cadence-drop-cells flicker failure).
7. **B3: the player drawn solid up close after a teleport** (decision 243): the GPU judged the fade root out of view; stopped
   reproducing. Seen in guest too.
8. **Face-tint copy device loss** (decision 266, [plans/post-tint.md](plans/post-tint.md)): one invalid write copying
   `kPLAYER_FACEGEN_TINT` at menu-loading's held frame; the raw-handle hazard is fixed, not proven to be the cause. The fault report
   now names the placed image or gap and any recently destroyed image.
9. **The debug camera path** (MenuControls 52210/52211) is not ported: such updates go through Main::DrawFrame (TH-g).
10. **Frame generation on the split build**: PCL markers use the snapshot id and the render frame (decisions 85, 233); still no valid
    DLSS-G run on the split build. The 2026-11-28 `fg-dlss` runs never had the foreground (`[FGTEST] ... unusable true` every
    second; PresentMon presents = rendered): cs-test's one `SwitchToThisWindow` at launch is refused while someone uses the desktop.
    Check `unusable false` in the `[FGTEST]` lines before reading a frame-generation run.
11. **Lock waits on the game thread** are not counted in process; only the sampler shows them (snap7-lock).

### Ports still incomplete (native)

12. **Local map**: membership differs (CS draws 174 passes the engine does not, misses 2); the frozen-world menu background copy
    (AE 107130) is still an engine call; tree LOD fails the frame; SE untested (decision 225).
13. **Image-based lens flares** are not ported; CS forces IBLF off unless the console turns it on (decision 79).
14. **Book page copies** stay engine RenderEffect calls (decision 202).
15. **`RenderSnowSSS`** (improved snow only) stays an engine call (decision 125).
16. **Improved Camera** is incompatible with native; native runs turn it off (decision 200).
17. **Native's brighter river water** is accepted in the references for now (decision 236).

### Guest and shared code

18. Guest's lens flare visibility pass writes channel 5, native the rotating channel (decision 173).
19. Guest does not refresh NPC tint jobs for NPCs without FaceGen files (decision 166).
20. Linear Lighting: lit Effect light colours are unchecked; menu models in the ORG build lack Linear Lighting where D3D11 has it
    (decisions 161, 221).

### Tooling

21. A fresh worktree needs `extern/dxvk` and `extern/Streamline` initialised recursively, plus Streamline's plugin DLLs, before
    a Release AIO build (decision 268).
22. Tracy CS zones in a `TRACY_SUPPORT` Dev-Fast /O2 unity build captured only startup zones (post-perf); a Release build
    captured them normally (decision 268). Not rechecked on that build.

## 8. Further reading

| Topic | Note |
|---|---|
| The snapshot contract | [plans/snap0-contract.md](plans/snap0-contract.md) |
| The detectors | [plans/snap0-detect.md](plans/snap0-detect.md), [plans/snap0-detfix.md](plans/snap0-detfix.md) |
| Side effects on the game | [plans/render-side-effects.md](plans/render-side-effects.md), [plans/snap1-sidefx.md](plans/snap1-sidefx.md) |
| Cadence, counters, frame camera | [plans/snap2-cadence.md](plans/snap2-cadence.md), [plans/snap2-camera.md](plans/snap2-camera.md) |
| The frame skeleton driver | [plans/snap3-skeleton.md](plans/snap3-skeleton.md), [plans/snap3-facegen.md](plans/snap3-facegen.md) (the skeleton inventory) |
| Lifetimes and the retire queue | [plans/snap6-life.md](plans/snap6-life.md), [plans/snap6-dclf.md](plans/snap6-dclf.md) |
| The game/render split before the thread | [plans/snap7-split.md](plans/snap7-split.md), [plans/snap7-ticket.md](plans/snap7-ticket.md), [plans/snap7-reads.md](plans/snap7-reads.md), [plans/snap7-hold.md](plans/snap7-hold.md) |
| The render thread | [plans/snap7-thread.md](plans/snap7-thread.md), [plans/snap7-thread2.md](plans/snap7-thread2.md), [plans/snap7-pace.md](plans/snap7-pace.md), [plans/snap7-lock.md](plans/snap7-lock.md) |
| Motion vectors and staged rows | [plans/snap7-mvec.md](plans/snap7-mvec.md), [plans/snap7-mvec2.md](plans/snap7-mvec2.md) |
| The device loss hunt | [plans/snap7-devloss.md](plans/snap7-devloss.md) to [plans/snap7-devloss8.md](plans/snap7-devloss8.md) |
| Cleanup and performance | [plans/post-cleanup.md](plans/post-cleanup.md), [plans/post-perf.md](plans/post-perf.md) |
| Cross-thread races | [plans/post-f2.md](plans/post-f2.md), [plans/post-sun.md](plans/post-sun.md), [plans/post-race.md](plans/post-race.md), [plans/post-stamp.md](plans/post-stamp.md), [plans/post-ghost.md](plans/post-ghost.md) |
| Test harness additions | [plans/snap3-shotref.md](plans/snap3-shotref.md), [plans/post-refs.md](plans/post-refs.md), [plans/post-flicker.md](plans/post-flicker.md), [plans/post-corrupt.md](plans/post-corrupt.md) |
| DCLF's own design | [dclf-architecture.md](dclf-architecture.md), [dclf-layout.md](dclf-layout.md) |
| Engine subsystems CS took over | [engine/](engine/) |

Older round notes were removed from the tree on 2026-11-26. Read them with `git show 13403653f:docs/development/<path>`.
