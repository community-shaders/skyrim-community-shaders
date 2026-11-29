# Decoupling the view from the game update: late input, player motion and streaming stalls

Research note, 2026-11-28. Read-only study of the engine (Ghidra, AE 1.6.1170 and SE 1.5.97) and of CS's native render thread.
No product code. It proposes a design a lead can implement from. "Decision N" means entry N in
[render-thread-decisions.md](render-thread-decisions.md). The proposal needs a new decision (section 9).

## 1. Summary

The native render thread renders the newest snapshot or repeats it. The camera is part of the snapshot, so the view moves only
when the game updates. Two things follow:

1. At the update cap (default 60) the camera steps at 60 Hz while the display runs faster. Repeats draw the same camera.
2. When the game thread stalls (cell attach, IO completion, scripts), the camera stalls with it.

The recommendation, in order:

1. **Late look (build first).** The render thread reads the mouse and gamepad itself, right before it builds each render's
   camera. It rotates the snapshot's camera by the input the game has not consumed yet. The game still consumes every input
   itself at its next update, so the next snapshot lands where the render side already is. Nothing has to be "handed back":
   the game and the render side read the same counts. This removes the look judder at any cap and keeps the view responsive
   through stalls. It moves no game logic (decision 8): the render side reads an input device and changes only what it draws.
2. **Player motion smoothing (second).** Move the camera and the player's own rows (body, mount, first-person arms) by a
   per-render offset: extrapolated from the last two snapshots (no added latency, a small overshoot at stops), clamped to one
   update period, reset on cuts. Interpolation at a one-update delay is the alternative mode.
3. **Streaming (third, measure first).** The engine already preloads the next cell row and delays the grid shift until the
   loader is idle. What remains is main-thread finishing work joined at `WaitForFrameJobs`. Late look already keeps the view
   alive through stalls (the position holds). Reduce the stalls themselves only after a game-thread sample shows what
   dominates, starting with CS's own game-half work on attach, which CS controls.

Rejected: running the player or camera update off the game thread (section 5.3), and making Main::Update stop joining the
engine's frame jobs (section 5.4).

## 2. What the game does

Addresses are AE (1.6.1170) unless marked. Ids are address-library ids (SE / AE). An id marked "verify" was not mapped on both
runtimes.

### 2.1 Main::Update order (SE 35565 / AE 36564, AE 0x140645ea0)

`R15B` in the function is "not in a menu and not frozen" (`UI::numPausesGame == 0` and `Main::freezeTime == 0`). In unpaused
play most per-frame engine work runs as **frame jobs on JobListManager's serving thread**; the inline copies further down run
only when paused or in a menu.

| AE call site | Callee | What |
|---|---|---|
| +0x3E | 0x140cfd280 | BSThreadStagesManager frame start |
| +0x9A | 0x1406130b0 (35772 AE) | BGSSaveLoadManager update (save/load processing) |
| +0x29A..+0x29F | 0x1405fc260, `StartFrameJobs` 0x1405fc180 (SE 34553 / AE 35408; SE 34555 is the list clear) | clears the 13 job lists, signals the serving thread to run the frame jobs |
| +0x2A7 | **Main::UpdatePlayer** 0x1406474c0 (SE 35578 / AE 36581; SE 35581 is the ImageSpace and ScreenSplatter helper) | calls `PlayerCharacter::Update` (Actor vfunc 0xAD, +0x568) with the frame delta, then checks the player's cell and calls the TES grid update on a cell change |
| +0x2D6 | 0x140437d40 | BSTreeManager |
| +0x2E7 | `WaitForJobTask(0, 0x18)` | joins a serving-thread stage |
| +0x2F3.. | Projectile manager, ... | |
| +0x50D (paused only) | `BSInputDeviceManager::PollInputDevices` (SE 67315 / AE 68617) | the inline poll; unpaused play polls in the frame jobs (2.2) |
| +0x741 | 0x140772290 (AE 41391) | ProcessLists: the interface effects update (`ProcessLists+0x128`). Not the actor update: actor AI runs in the frame jobs (lists 2-4) |
| +0x7F6 | 0x140646c40 (AE 36567) | a 7-way round robin of housekeeping (garbage collector, FaceGen, ...), one per update |
| +0x825 | **TES grid update** 0x14019b0b0 (SE 13148 / AE 13288) with the player's position | exterior grid preload and shift (2.6) |
| +0x82F..+0x859 | `SetJobTaskEvent(1..4)`, BGSDecalManager (AE 15220, SE 15033) | lets serving-thread stages run |
| +0x8E6..+0x8FE | ProcessLists, Projectile, `TES 0x14019c3e0` (AE 13292) | late actor/world node updates |
| +0x951..+0x9BF | `0x1401a4a00` (AE 13409), `NiCullingProcess::SetFrustum` with the world camera's frustum, `0x1401a43c0` (AE 13408) | the engine's scene cull with the camera. CS's `PortalViews::Build` runs in this walk |
| **+0xA97** | **Main::DrawFrame** 0x140643c00 (SE 35556 / AE 36555) | CS's `MainUpdate_DrawFrame` thunk (`Snapshot/Publication.cpp`): capture, routed game frame, publish, `PaceGameUpdate` |
| +0xAA8 | UpdateTimeManager 0x140647330 | the next frame's delta |
| +0xAAD | **`WaitForFrameJobs`** 0x1405fc210 (SE 34554 / AE 35409) | joins the serving thread's frame jobs; CS's MainTick hook (retire queue engine lane) is here |
| +0xB1C.. | `PlayerCharacter` vfunc 0x5D0, then paused-only sound, Papyrus, task queues | |

So inside one update: player and camera first (+0x2A7), then actors, the grid, the cull, then CS's capture at DrawFrame, then
the frame-job join. CS's update-cap wait sits inside the DrawFrame thunk, before the join.

### 2.2 Input: where mouse and gamepad deltas come from

- The serving thread's frame jobs are a static table at AE 0x142011c00 (pairs of function and name). In order: Garbage, Ref
  movement, Path update, Bounds manager, Avoidance manager, Sleep manager, AI sync, Havok reset, Havok sync, Post swap,
  Particles, Pathing and nav-mesh, end; Non render-safe AI, Anim SG sync, Animated cell object update, Cell update sync,
  **Post process**, **Poll controls**, end; Face morphing, Sky, Shared particles, Update grass, End sync, Post reset.
- "Poll controls" is the thunk AE 0x1406d3490 -> AE 0x140647410 (AE 36578): `BSInputDeviceManager::PollInputDevices(frame
  delta)`. In unpaused play **input is polled on the serving thread**, late in the update's frame jobs, and the update joins it
  at `WaitForFrameJobs`. What it reads drives the **next** update's `PlayerCharacter::Update`. (Order inferred from the job
  table and the stage events; confirm with a thread-id and order log in phase 0.)
- `PollInputDevices` polls each device (vfunc +0x10), then sends the event list (`BSTEventSource<InputEvent*>::SendEvent`,
  AE 68655). CS already detours that call (`Hooks.cpp`, `REL::RelocationID(67315, 68617) + 0x7B`) for its menu and the PCL
  SimulationStart marker. The sinks (`PlayerControls::ProcessEvent`, AE 42338) therefore run on the serving thread.
- **Mouse device:** `BSWin32MouseDevice::Poll` (SE 67491 / AE 68802, AE 0x140cde920) calls
  `BSDirectInputManager::GetDeviceState(device, 0x14, &state)`: DirectInput **immediate mode**, `DIMOUSESTATE2`. Each call
  returns the relative motion since the previous call. A second reader would steal counts from the game.
- **Gamepad:** `BSWin32GamepadDevice` (XInput). `XInputGetState` is stateless: a second reader takes nothing from the game.
- `LookHandler::ProcessMouseMove` (SE 41350 / AE 42424) **sets** `PlayerControlsData::lookInputVec` (PlayerControls+0x2C) to
  `(dx, -dy)` as floats. `ProcessThumbstick` (SE 41351 / AE 42425) copies the stick.
- `PlayerControls::ProcessEvent` then scales the vector (AE 0x14079bb30, AE 42354, SE verify):
  - mouse: `x = dx * fMouseHeadingSensitivity * fMouseHeadingXScale / frameDelta`, `y = dy * fMouseHeadingSensitivity *
    fMouseHeadingYScale` (not divided by the delta). Consumers multiply by the delta again, so **yaw per count is frame-rate
    independent and pitch per count scales with the update's delta**. At cap 30 vertical mouse look is twice as fast as at 60
    (the known vanilla bug; SSE Engine Fixes patches it).
  - gamepad: a response curve, snap-to-axis, acceleration over time held (`fGamepadLookAccelSec`, `...YawMult`,
    `...PitchMult`), time normalisation (`fLookTimeNormalizing*`), then `fGamepadHeadingSensitivity` and the X/Y scales.
  - The setting objects behind the constants (AE): `fMouseHeadingSensitivity:Controls` 0x142015098 (0.0125),
    `fMouseHeadingXScale` 0x1420150b0 (0.02), `fMouseHeadingYScale` 0x1420150c8 (0.85), `bInvertYValues` 0x142014ff0,
    `fFreeRotationSpeed:Camera` 0x142017038 (3.0), `fHorseHeadingMovementMult` 0x142015248.
- `prevLookVec` (PlayerControls+0x3C) keeps the last value.

### 2.3 Movement and the camera

- `PlayerCharacter::Update` (SE 39375 / AE 40447) runs the movement step (the character controller's vfuncs +0x18/+0x38 with the
  position scaled by `bhkWorld` scale), `Actor::Update`, and then, on each of its exits, the camera helper AE 0x140733d10
  (SE 39377 / AE 40449): `SetJobTaskEvent(2)`, **`PlayerCamera::Update`** (SE 49852 / AE 50784), the audio listener from the
  world root camera.
- `PlayerCamera::Update` runs the current `TESCameraState`'s `Update` (vtable slot 3 on SE and AE; 4 on VR).
- **ThirdPersonState::Update** (SE 49960 / AE 50896, AE 0x1408e7810; Ghidra names it `DragonCameraState::Update`, shared):
  1. unless `toggleAnimCam`, calls `HandleLookInput(&PlayerControls.lookInputVec)` (slot 0x0F, SE 49978 / AE 50914);
  2. zoom from the look vector when `fovSlideMode`;
  3. `UpdateDelayedParameters`, `UpdateRotation` (slot 0x0E, SE 49976 / AE 50912), `GetRotation`;
  4. the translation: the anchor plus offsets, with camera collision (AE 0x1408e90f0, AE 50921);
  5. writes the camera node's local rotation (+0x48) and translation (+0x6C) and calls `NiAVObject::Update`.
- `HandleLookInput`: with `freeRotationEnabled` (+0xDC) it adds `fFreeRotationSpeed * input * delta` to `freeRotation` (+0xD4
  yaw, +0xD8 pitch, pitch clamped to +-pi/2 around the actor's pitch). Without free rotation, pitch is the **actor's** pitch.
- `UpdateRotation`: `targetYaw` is the actor's heading (vfunc +0x520); the camera rotation is built from the actor's pitch minus
  the free pitch and from `currentYaw + freeRotation.x`.
- **FirstPersonState::Update** (SE 49795 / AE 50724) builds the camera from the actor's angles and the eye node; it reads the look
  vector only for its head-yaw offset in special states.
- So in first person and in third person without free rotation, **look input becomes the actor's angle (`data.angle.x/z`)
  during `PlayerCharacter::Update`, and the camera reads the angle afterwards**. In free rotation (sheathed, standing, or TDM)
  the camera state owns the yaw. The site that writes `data.angle.z` from the look vector was not pinned (open item 10.1).
- The main `NiCamera` (`Main::WorldRootCamera`) hangs under `PlayerCamera::cameraRoot`. CS captures its world transform
  (`FrameCamera::Capture`) at DrawFrame, so the capture sees every write made by `PlayerCamera::Update` or later in Main::Update.

### 2.4 What CS's snapshot camera is

- `CaptureMainCamera` (Publication.cpp) copies the world root camera after `WaterEffects::SetupSunAndSky` (FOV). `CameraView`
  holds `worldToCam`, `position`, `rotation`, `frustum`, `port` and SetCameraData's row-major `view`, `proj`, `viewProj`.
- `view` is **rotation only**; the eye is `position` and goes to `CameraPosAdjust` (c40). Rows are drawn camera-relative.
  `DCLF::ShadowCameras::CameraMatrices`.
- The render side builds the per-frame block once per render (`FrameCamera::BeginRender` at `Main::UpdateJitter`). The previous
  camera (c16, c41) is the camera this render side last drew (decision 41). Repeats therefore have zero camera motion today.
- DCLF's main-view cull reads `FrameCamera::Main()` on the render side (`Payload/Uploads.cpp:320`), so it would follow a corrected
  camera. Other render-side readers take `snapshot->cameras.Current(ViewId::Main)` directly: `OcclusionMapsFeature.cpp:36`,
  `ShadowMaskNative.cpp:281`, `SunWatch.cpp:77`, `SkyNative.cpp:1301`, `TextureStreamingFeature.cpp:53`, `WaterNative.cpp:742`,
  `GrassCollision.cpp:346`, `LightLimitFix.cpp:1615`, `Skylighting.cpp:727`, `ORGVolumetricLighting.cpp:989`,
  `WaterEffects.cpp:522`, `WorldPass.cpp:191/209`. Game-side readers (`CoreFrame.cpp:85`, `PrecipitationOcclusion.cpp:181`,
  `GrassCollision.cpp:65`, `SideEffects.cpp:258`, the cut detection in Publication.cpp) must keep the snapshot camera.
- Game-half work that depends on the camera's orientation: the engine cull and CS's portal walk (2.1, +0x951..+0x9BF), the shadow
  views and caster selection (`LightSet`, `ShadowCapture`), the `WorldPtToScreenPt3` camera for world-anchored HUD.

### 2.5 Yaw and pitch: where a render-side rotation meets the game

- Mouse counts are total motion since the previous poll. The game turns them into an angle once, at the next update. No count is
  lost when updates are slow: the angle comes in bigger steps.
- If the render side rotates by the counts the game has **not consumed yet**, the next snapshot already contains that rotation.
  The correction then resets to the counts read since. There is nothing to write back into the game, as long as the render side
  maps counts to radians the way the game will (2.2) and the game does not override the rotation (scripts, cutscenes, killcams,
  furniture, dialogue look limits, controls disabled).
- Gamepad look is a rate. The render side can extrapolate `processed lookInputVec * dt` and the game integrates the same rate at
  its next update. The two differ only by the stick's change within one update.

### 2.6 Streaming: what runs where during a cell transition

- **TES grid update** (SE 13148 / AE 13288, AE 0x14019b0b0), main thread, every unpaused update with the player's position, and
  again from Main::UpdatePlayer on a cell change:
  - While the player is inside the current center cell's margin, it **pre-queues the next row** of cells in the movement direction
    with `ExteriorCellLoader::QueueCellLoad` (AE 18541) on the background loader.
  - It **shifts the grid** (new center in TES+0xB0/0xB4, water system offsets, then AE 0x1401a66e0 / AE 13440: detach the cells
    that leave, attach the cells that enter) only when the loader reports nothing pending (AE 0x14029ce70, AE 18548), on a save
    flag, or when the player went too far past the margin. The engine already waits for preloading where it can.
  - It also drives `BGSTerrainManager::Update` (LOD), grass and water.
- **Serving thread "Post process" job** (AE 0x1406d34b0 -> AE 0x1406479e0, AE 36588): waits for main-thread stage 0x14, then
  - AE 0x14033fa30 (AE 21919): queued reference enables and queued 3D completions (`TESObjectREFR::Enable`, vfunc +0x448),
    under a critical section;
  - `TaskQueueInterface` queued tasks and `BSTaskPool` tasks (main-thread completions of background loads: attaching loaded
    3D);
  - Papyrus `SkyrimVM` update (AE 0x1409c0bd0, AE 53929) under `fUpdateBudgetMS:Papyrus`;
  - then signals stage 0x16.
- **Main::Update joins all of it** at `WaitForFrameJobs` right after DrawFrame. Serving-thread time is game-update time.
- Engine budgets in the binary (string search): `iPostProcessMilliseconds:BackgroundLoad`,
  `iPostProcessMillisecondsLoadingQueuedPriority:BackgroundLoad`, `iPostProcessTaskWarningMilliseconds:BackgroundLoad`,
  `bBackgroundCellLoads:BackgroundLoad`, `bLoadBackgroundFaceGen`, `bUseMultiThreadedFaceGen`, `bUseMultiThreadedTrees`,
  `bBackgroundLoadLipFiles`, `bSelectivePurgeUnusedOnFastTravel`, `bBackgroundLoadVMData:General`,
  `bTaskletCellTransformsUpdate:General`, `fUpdateBudgetMS:Papyrus`, `fMaxTime:HAVOK`, `fMaxTimeComplex:HAVOK`, the
  `BudgetCaps` group. `uGridsToLoad:General`, `uExterior Cell Buffer:General`, `uInterior Cell Buffer:General` and
  `fExtraTaskletBudgetMS:Papyrus` are in SE's strings; AE's string search did not find them (likely unanalysed strings).
- What dominates a typical exterior transition is **not known from static reading**. Candidates, to be measured (phase 0): the
  grid shift's detach and attach (3D creation, Havok world adds, navmesh), BSTaskPool completions, Papyrus OnCellAttach/OnLoad
  work, the round-robin housekeeping, LOD updates, and **CS's own game half on the attach frame** (DCLF scene install,
  placement rows, shadow sets, texture jobs).

### 2.7 How camera mods hook (from public sources; verify per mod)

| Mod | Typical hooks | Seen by CS's capture today |
|---|---|---|
| SmoothCam | `PlayerCamera::Update` and the third-person/horse state `Update` slots; its own solver writes the camera node / `NiCamera` | yes (before DrawFrame) |
| True Directional Movement | `LookHandler`, `MovementHandler`, `ThirdPersonState::HandleLookInput`/`SetFreeRotationMode`/`ProcessButton`, the player's rotation | yes |
| Improved Camera | first-person state and `SetFirstPerson` (SE 39401 / AE 40476); body hiding by node scale | off in native (decision 200) |
| Immersive First Person View | first-person camera state, head-bone camera | yes if written before DrawFrame |
| Custom Camera, camera presets | ThirdPersonState offsets and settings | yes |
| Scripts (`SetAngle`, `TranslateTo`, `ForceThirdPerson`) | the actor's angle and position, the camera state | yes |

Any mod that writes the camera **inside** Main::DrawFrame is missed by a routed update, which does not call DrawFrame (already
true today). The same capture point gives every proposal below the mods' final camera; the render side only adds a correction
on top.

## 3. The two coupled problems in numbers

- At cap 60 and 144 fps there are 1.4-2.8 renders per update (handoff section 6). The camera moves on about 40% of renders;
  the rest repeat it. At cap 30 two of three renders repeat.
- Look latency today: the poll runs in update N's frame jobs, update N+1 turns it into an angle, update N+1's DrawFrame captures
  it, the render thread draws it (publish to render end 6.5-9.9 ms, Dev-Fast). At cap 60 the input is 17-33 ms old at the
  capture, plus the render and present.
- During a game-thread stall the render thread keeps repeating (it never waits), so the picture is frozen too.

## 4. Options

### 4.1 Late look on the render thread (recommended, phase 1)

What it does: each render reads the input the game has not consumed, maps it to a yaw and pitch delta with the game's own rules,
and rotates the snapshot's camera. The game consumes the same input at its next update.

**Input tap (game and render side read one source).**
- Detour `BSDirectInputManager::GetDeviceState`'s call in `BSWin32MouseDevice::Poll` (SE 67491 / AE 68802; `write_thunk_call` at
  the call site, original bytes checked, rule 18).
- One small `InputTap` owns every real read of the mouse device. A read adds `lX`, `lY`, `lZ` to running 64-bit totals and keeps
  the newest buttons. The game's call gets `total - gameConsumed` as its relative motion and the newest buttons, then sets
  `gameConsumed = total`. The render thread's read returns the totals.
- Both callers take one mutex around the real `GetDeviceState` (microseconds). This is not a frame wait (rule 1 is about frame
  waits); document it. Alternative without a lock: a 1 kHz CS input thread does every real read and publishes atomics. Start
  with the mutex; measure.
- Gamepad: the render thread calls `XInputGetState` itself. Nothing is consumed.
- Latch point: at Main::UpdatePlayer's call (AE +0x2A7, a `write_thunk_call`), copy the tap's "consumed by the last game poll"
  totals into the update's game state. The capture reads that copy. The poll runs on the serving thread and can race the
  capture, so the capture must not read the tap directly.

**Snapshot additions** (a new `CameraRig` block, captured in `FillCore` right after `CaptureMainCamera`):
- `mouseConsumed` (int64 x, y): the tap totals the game used for this update.
- `gamepadRate` (float x, y): `PlayerControls.lookInputVec` after scaling, when the last event was a stick.
- `pollTime`, `captureTime`: QPC.
- `mode`: FirstPerson, ThirdPerson, ThirdPersonFree, Horse, Locked. From `PlayerCamera::currentState` and
  `ThirdPersonState::freeRotationEnabled`. Locked for every other state (furniture, VATS, killcam, bleedout, dragon, auto
  vanity, free camera, transition), for menus, dialogue, `PlayerControls::blockPlayerInput`, ControlMap's looking control off.
- `yawPerCount`, `pitchPerCount`, `gamepadYawGain`, `gamepadPitchGain` for the active path (2.2): yaw `sens * xscale` (times
  `fFreeRotationSpeed` in free rotation, times `fHorseHeadingMovementMult` when mounted); pitch `sens * yscale * nextDelta` where
  `nextDelta` is the cap's period (or this update's delta when uncapped). `invertY`.
- `pitch`, `pitchMin`, `pitchMax`: the game's clamp for the active path.
- `pivot`: the point the camera orbits. First person: the eye (`position`). Third person: the anchor's world position
  (`ThirdPersonState::thirdPersonCameraObj` +0x30, world translate). `collisionActive`: `collisionPosValid` is not NaN or the
  zoom is shortened.

**Render side** (`Snapshot/LateView.{h,cpp}`, render owner, native only):
- `Sample()` once per render, inside `FrameCamera::Build`, after the Reflex sleep and the adoption: read the tap and XInput,
  compute `dYaw = (mouseNow.x - mouseConsumed.x) * yawPerCount + gamepadRate.x * gamepadYawGain * (now - pollTime)`, the same
  for pitch, clamp `pitch + dPitch` to the snapshot's limits.
- Corrected camera: yaw about world up, then pitch about the new right axis, roll kept. Position: `pivot + dR * (position -
  pivot)`. Use radius 0 (rotate about the eye) when `collisionActive`, in first person, or when the pivot is implausible (farther
  than the zoom range).
- Apply it in `WriteMain` for `Main()` and `Post()`. Keep `CameraPosAdjust` = the snapshot's eye and put the eye change into the
  view matrix as a translation, unless every camera-relative position is formed on the render side from the frame camera's eye
  (check DCLF rows, sky, water; then move the eye instead, which keeps eye-based shading exact). The previous camera stays the
  last drawn one, so motion vectors and TAA are right with no other change.
- `FrameCamera::View()`: the corrected `CameraView` for the render-side readers listed in 2.4. Game-side readers keep the
  snapshot's.
- First person: draw the first-person views (DCLF's first-person epoch, `Draws::PerFrameBlock`) with the **snapshot's** camera
  and their own previous-camera history. The arms then stay locked to the screen while the world turns, as in the game.
- Reset the correction to zero on `Snapshot::HistoryBreak()`, a mode change, `Locked`, or a parked/unrouted frame.
- **Residual monitor.** When a new snapshot is adopted, compare its camera with what the render side predicted for it (previous
  snapshot plus the counts the new one consumed). Keep an average and a max. When the residual stays above a threshold (another
  mod reshapes look, smoothing, scripted rotation), fall back to no correction for that mode for a while and log once. This is
  also the test metric.
- A setting, "Late look": Off, Auto (on, the monitor may turn it off), On. Native only; guest renders once per update.

**Game-half guard bands.** The game half culls and selects for the snapshot camera. A turned render can show an edge the game
half did not prepare:
- the engine cull and CS's portal walk (2.1): widen the frustum used for that walk by a margin (start with the larger of 10 degrees
  and the largest per-update turn seen recently), restore it before anything else reads the camera. Pure rotation about the eye
  keeps portal clip planes valid; only rooms outside the old frustum are missing.
- the sun's shadow cascades and caster selection: fit them to the widened frustum.
- DCLF's main cull already runs on the render side from `FrameCamera::Main()` and needs nothing.

**Camera mods.** The base is the captured final camera, so every mod's output is respected. The correction adds only the input the
game has not consumed. Risks: a mod that smooths rotation (SmoothCam's rotation smoothing) makes the game apply less than the counts
in transients, so each snapshot pulls the view back a little (the monitor sees a steady residual). A mod with its own orbit model
moves the true pivot (small error in third person). TDM keeps the camera on the mouse in third person (free rotation path), which
the free-rotation gain covers. Mods that change sensitivity in the look path after `lookInputVec` need their gain; the monitor
catches them.

**First person, frame generation, Reflex, motion vectors, TAA.**
- First person: section above; the arms are locked to the snapshot view.
- Motion vectors and TAA: unchanged rules. Repeats now carry real camera motion, which TAA and the upscalers handle as normal motion.
- Frame generation: DLSS-G and FSR-FG take the camera and motion vectors per rendered frame (`FrameCamera::Post()`), so they get
  the corrected camera with no change. Rendered frames are already smooth, so generated frames are too.
- Reflex: sample after the Reflex sleep (the render thread's `ReflexSleep` before adoption), so the input is as fresh as Reflex
  allows. PCL markers stay keyed by the snapshot id (simulation) and the render frame (decisions 85, 233). Reflex's measured
  latency still starts at SimulationStart, so it over-reports look latency; acceptable.
- Side effects: world-anchored HUD (`WorldPtToScreenPt3`, floating markers, mod health bars) and the crosshair pick use the
  snapshot camera and lag the view by at most one update. Aiming is unchanged: the game fires along its own angle, which reaches
  the drawn angle at its next update, sooner than today's view.

Cost: one device read and a 4x4 build per render. Error: zero at the next snapshot when the gains are right; during a fast flick, the
difference between the drawn and the next snapshot's camera is the gain error times the counts of one update.

### 4.2 Player motion: extrapolate or interpolate (recommended, phase 2)

Moving only the camera would slide the player's body on screen in third person (the body is drawn at the snapshot position). So the
same per-render offset must move the camera **and** the player's own rows: the third-person body, the mount, attached weapons and
effects, and the first-person arms.

- **Extrapolation** (default): velocity from the last two snapshots' player positions over their `published` wall-clock times;
  offset `v * (now - captureTime)`, clamped to one update period and to a speed cap. Zero after `HistoryBreak`, `Teleport`,
  `CameraCut`, `LoadStarted`, `FirstAfterLoad`, a mode change, or when the game is paused. No added latency. Error at a stop or a
  sharp turn is up to one period of motion: running at 400 units/s, 7 units at cap 60, 13 at cap 30; a horse at 900 units/s, 15
  and 30 units. Blend the error out over about 50 ms when the next snapshot arrives instead of snapping.
- **Interpolation** (option): draw at `now - period`, between the last two snapshots. Exact and smooth, but position latency grows by
  one update period (17 ms at 60, 33 ms at 30). With late look, rotation latency is unaffected.
- **Implementation point.** DCLF draws exactly the ticket's rows (rule 10). The offset is a render-side, per-render value applied in
  the row upload (`FrameValues::Kick`, `perRender` pools) to rows whose owner is the player tree, and the same rule for the
  shadow views. The previous transform stays the drawn one (rule 9). Needs: the set of player-owned rows per ticket (player 3D,
  mount, first-person root; DCLF knows the fade root and the first-person ticket part). Camera translation goes into the view
  matrix as in 4.1.
- Other actors and objects still step at the update rate. That reads as the actors' animation rate, not as camera judder.
- Camera collision is not re-run: extrapolation can push a third-person camera into a wall by the clamp distance for one update.
  Use interpolation, or no translation, while `collisionActive`.
- Full-scene interpolation (every row and bone palette between two tickets at a one-update delay) is the complete answer but
  breaks rule 10's "exactly its ticket" and doubles the row state. Not recommended now; revisit after phase 2.

### 4.3 A camera or character step off the main thread (rejected)

To move the camera at render rate off the game thread, the render thread would have to run, per render: the player's movement step
(character controller, Havok world, animation graph root motion), `PlayerCamera::Update` and the state `Update` (actor reads, the
anchor bone, collision raycasts into `bhkWorld` under its world lock), fade-node updates, and every camera mod's detour. That is
game logic (decision 8), it touches state the game thread is changing at the same time, and the Havok lock would make the render
thread wait on the game (rule 1). Mods' detours would run on a thread they never expected. Not acceptable.

The acceptable form of this idea is what 4.1 and 4.2 already do: a small render-side camera model fed by captured parameters
(pivot, angles, limits, gains, velocity). It reads no live engine state.

Raising the update cap is the baseline alternative: it costs game-thread CPU (the game thread spends 87-92% of its time in the cap's
wait at 60) and does nothing for stalls.

### 4.4 Streaming stalls

**A. Make the game thread stall less.**
- Measure first (phase 0). Without that, any change is a guess.
- CS's own game-half cost on attach frames is CS's to fix: spread DCLF's scene install of a new cell over several updates where the
  ticket can carry partial installs (cells already draw only when ready: "a draw whose buffers are not ready is left out", rule 19).
- Engine budgets: `iPostProcessMilliseconds` bounds the IO finishing work per update; `fUpdateBudgetMS` bounds Papyrus. Lower values
  shorten the worst update but slow loading and scripts. Offer as documented INI advice, not a CS default.
- Preloading: the engine already queues the next row and waits for the loader before shifting (2.6). A larger
  `uExterior Cell Buffer` keeps recently left cells, which helps going back and forth. CS should not add its own preloader.
- Time-slicing the grid shift's attach across updates, or letting Main::Update skip the frame-job join, changes engine invariants
  (attached cells, script events, the serving thread's stages). High risk for mod compatibility. Not recommended.

**B. Let the view keep moving while the game is stalled.**
- With 4.1 the view rotates at full rate through any stall. The game applies all the counts at its next update, so the view does not
  jump back.
- With 4.2 the position holds after one update period (the clamp). The player cannot move; that needs the simulation.
- What the world looks like: the last ticket, held. Actors freeze mid-pose. Visual-only animation (grass wind, water, sky,
  particles that step by `VisualDelta`) keeps moving. New cells are not attached yet; LOD covers the distance. The player is where
  the game last put them, so nothing outside the loaded area can come into view.

Recommendation: B through phases 1 and 2, then A for what phase 0 shows dominates, starting with CS's own work.

## 5. Recommended design, consolidated

New pieces:
- `Utils/InputTap.{h,cpp}`: the mouse tap (detour on `BSWin32MouseDevice::Poll`'s `GetDeviceState`), totals, the game's consumed
  totals, XInput reads. Thread checks with `ThreadSide`.
- A latch at Main::UpdatePlayer's call: the consumed totals for this update.
- `Snapshot/CameraRig.{h,cpp}`: the `CameraRig` block (4.1 fields plus the player position for 4.2), captured in `FillCore`.
  Avoid generic struct names in the header (handoff trap: the settings catalog generator).
- `Snapshot/LateView.{h,cpp}`: render-side sampling, the correction, the residual monitor, the stats line
  (`[LateView] renders N, corrected N, mean/max correction deg, residual mean/max deg, resets by cause, auto-off`).
- `FrameCamera`: apply the correction in `Build`/`WriteMain`; add `View()`; first-person views keep the snapshot camera with their
  own previous history.
- Render-side readers in 2.4 move to `FrameCamera::View()`.
- Guard band: widen the frustum for the engine cull and portal walk (around AE 13409/13408) and for the sun cascade fit.
- Phase 2: the player-row offset in DCLF's per-render upload, and in the shadow views.

Rules kept: no thread waits on the other for frames (the tap's mutex guards a device read only); no game logic moves; the render
side reads only the snapshot, its own state and an input device; previous camera = last drawn; world state steps once per
snapshot.

## 6. Phased plan

### Phase 0: measure (no product change, about two days)

- A test-only switch `CS_TEST_LOOK=<yaw deg/s>,<pitch deg/s>` (or a `call` command) that feeds synthetic counts into the input tap's
  real-read path. Both the game and the render side then see the same counts, with no focus or mouse needed (`CS_TEST_BACKGROUND`
  runs stay valid). Phase 0 can land the tap with injection only.
- Log per render: snapshot id, fresh or repeat, the drawn camera's yaw, pitch and position, the render's wall time. A
  `cadence.py`-style script computes the judder metric: the spread of angular speed between consecutive renders.
- A walk test: a `call` command that moves the player a fixed distance per game update across exterior cell borders (game thread,
  test only), so grid shifts happen without a loading screen. Record the longest update interval and a histogram.
- Sample the game thread with `perf-tools/sampler.py` during the walk. Bucket by the Main::Update callees in 2.1 and the serving
  thread's jobs (sample the serving thread too). Confirm the poll's thread and order (2.2).
- Output: a table of what dominates a grid shift, in CS's game half and in the engine.

### Phase 1: late look (one lead, about a week)

1. InputTap with the mutex, the UpdatePlayer latch, XInput reads.
2. `CameraRig` capture: mode, consumed counts, gamepad rate, gains, limits, pivot, collision.
3. LateView in `FrameCamera::Build`; `View()`; readers switched; first-person views on the snapshot camera.
4. Residual monitor and the setting.
5. Guard bands for the cull, portal walk and sun cascades.

Tests (`native-vulkan`, cap 30 and 60, and `--set game.uncapped=true`):
- New `late-look-turn` config: pinned scene, the injected turn at a steady rate, bursts in third person and in first person, at cap
  30. Expect: the judder metric near zero on repeats, `flicker.py` spikes within limits, residual under 0.2 degrees, no edge
  pop-in (burst tiles at the screen edges).
- `mvec-turn` with late look on: no TAA smear on repeats (the existing check).
- `first-person-switch`, `cadence-repeat`, `cadence-drop`, `update-cap30`, `update-cap240`, `flicker-scenes`, `native-interior`
  (portal walk with the guard band), `native-fg` and `fg-dlss` if a foreground run is possible (DLSS-G needs the foreground).
- Guest and D3D11 unchanged (native only): `guest+quick`.

### Phase 2: player motion (one lead, about a week)

1. The player-owned row set per ticket; the per-render offset in the row upload and the shadow views.
2. Extrapolation with clamp and error blend; the interpolation mode behind the same setting.
3. Translation in the view matrix (or the eye, per the check in 4.1).

Tests: `late-move` config: the walk command at a steady speed with a stop and a turn, third person and first person, cap 30;
bursts. Expect smooth camera position on repeats, no body slide in third person, overshoot within the clamp at the stop, no smear.
`cadence-drop-cells` and `land-cocs` for cuts after loads.

### Phase 3: streaming stalls (after phase 0's table)

- CS's own attach-frame work first: time-slice what phase 0 shows (DCLF install, shadow sets, texture jobs).
- Then document the engine budgets with measured effects.
- Test: the walk test's longest update interval and histogram before and after; `native-tour`.

### Later (needs a decision)

- Full-scene interpolation between tickets.
- World-anchored HUD reprojection.
- Late latching the camera on the GPU (write the camera constants just before submit) if phase 1's sample point is not late enough.

## 7. Risks

| Risk | Where | Mitigation |
|---|---|---|
| Wrong gains (sensitivity mods, Engine Fixes' vertical patch, TDM paths) | 4.1 | Gains from the same settings and the active path; the residual monitor; Auto mode turns it off |
| Rotation smoothing mods pull the view back each update | SmoothCam | Monitor; per-mod default to Off if confirmed; ask the user (section 10) |
| Edge pop-in after a turn | game-half cull, portals, cascades | Guard bands; bursts at the edges in tests |
| Third-person camera inside a wall during a turn | no collision on the render side | Rotate about the eye when collision is active |
| Arms swim in first person | first-person views | Snapshot camera and own history for first-person views |
| Two readers of the DirectInput device | tap | One owner of every read; the mutex; check CS's menu wheel read (`RecordDirectInputWheelDelta`) still gets `dInputNextState.z` |
| Another mod replaces the mouse device or uses raw input | tap | Detect at install (the call site's original bytes, rule 18) and keep late look off for the mouse; gamepad still works |
| Body slide in third person if only the camera moves | phase 2 | Offset the player's rows with the camera |
| Overshoot at stops | extrapolation | Clamp, blend, or interpolation mode |
| HUD markers lag the view | game-side `WorldPtToScreenPt3` | Accept; reprojection later |
| Slow-motion effects (time multiplier) | gains and velocity | Velocity in wall time from `published`; check look speed under slow time (open item) |

## 8. What it needs from the snapshot (checklist)

- `CameraRig` block: `mouseConsumed`, `gamepadRate`, `pollTime`, `captureTime`, `mode`, gains, `invertY`, `pitch`, limits, `pivot`,
  `collisionActive`, player position (and mount), the set of player-owned rows (phase 2, via the ticket).
- Events already present: `CameraCut`, `Teleport`, `LoadStarted`, `FirstAfterLoad` (merged for skipped snapshots, rule 12).
- No change to `CameraView`. The render side derives the corrected view.

## 9. Decision to record

"The drawn main camera is the snapshot's camera plus a render-side correction from input the game has not consumed yet (and, in
phase 2, a clamped player-motion offset applied to the camera and the player's own rows). The game consumes every input itself;
nothing is written back. The input tap is the single reader of the mouse device. First-person views draw with the snapshot
camera. The previous camera stays the last drawn one. Native only."

## 10. Open items and questions

Open technical items:
1. Pin the site that writes the actor's yaw and pitch from `lookInputVec` (first person and third person without free rotation),
   to confirm the per-count gains there (the free-rotation path is `fFreeRotationSpeed * input * delta`).
2. Confirm the poll's thread and its order against UpdatePlayer (2.2) with a log.
3. Check whether every camera-relative position is formed on the render side from the frame camera's eye (decides eye vs. view
   translation, 4.1).
4. Where the sun cascades are fit in native (engine shadow views captured in `ShadowCapture` or CS's own), for the guard band.
5. Look speed under the global time multiplier (slow time, VATS-like effects).
6. SE ids for AE 13440, 21919, 36588, 36578, 42338, 42354 (map through SE Main::Update's calls as done for the others).

Questions for the user:
1. Late look default: Auto (on, with the monitor) or opt-in at first?
2. SmoothCam and similar smoothing mods: keep late look on with the monitor, or default it off when they are loaded?
3. Phase 2 default: extrapolation (no added latency, small overshoot) or interpolation (exact, one update of position latency)?
4. Is a world frozen mid-pose with a live view acceptable during long stalls, or should the view freeze too (today's behaviour) past
   some stall length?
5. Should CS fix vanilla's frame-dependent vertical mouse sensitivity in native (the render side has to model it either way), or
   leave that to SSE Engine Fixes?
6. May phase 0 add test-only `call` commands that move the player and inject look input (game thread, test builds and switches only)?

## Appendix: addresses used

| What | SE | AE | AE address |
|---|---|---|---|
| Main::Update | 35565 | 36564 | 0x140645ea0 |
| Main::DrawFrame (CS hooks its call in Main::Update at +0x5D2 / +0xA97) | 35556 | 36555 | 0x140643c00 |
| Main::UpdatePlayer | 35578 | 36581 | 0x1406474c0 |
| StartFrameJobs / WaitForFrameJobs | 34553 / 34554 | 35408 / 35409 | 0x1405fc180 / 0x1405fc210 |
| Serving-thread job table | | | 0x142011c00 |
| Poll controls job (thunk -> body) | verify | 36578 | 0x1406d3490 -> 0x140647410 |
| Post process job body | verify | 36588 | 0x1406479e0 |
| Queued enables / 3D completions | verify | 21919 | 0x14033fa30 |
| SkyrimVM update (Papyrus budget) | verify | 53929 | 0x1409c0bd0 |
| BSInputDeviceManager::PollInputDevices | 67315 | 68617 | 0x140cd8f40 |
| InputEvent SendEvent (CS hooks the call at +0x7B) | verify | 68655 | 0x140cd9e00 |
| BSWin32MouseDevice::Poll | 67491 | 68802 | 0x140cde920 |
| LookHandler::ProcessMouseMove / ProcessThumbstick | 41350 / 41351 | 42424 / 42425 | 0x14079f4a0 / 0x14079f4d0 |
| PlayerControls::ProcessEvent | verify | 42338 | 0x14079a970 |
| Look vector scaling | verify | 42354 | 0x14079bb30 |
| PlayerCharacter::Update | 39375 | 40447 | 0x140732660 |
| Player camera helper (calls PlayerCamera::Update) | 39377 | 40449 | 0x140733d10 |
| PlayerCamera::Update | 49852 | 50784 | 0x1408e29a0 |
| ThirdPersonState::Update (slot 3) | 49960 | 50896 | 0x1408e7810 |
| ThirdPersonState::UpdateRotation (slot 0x0E) | 49976 | 50912 | 0x1408e89a0 |
| ThirdPersonState::HandleLookInput (slot 0x0F) | 49978 | 50914 | 0x1408e8d80 |
| ThirdPersonState translation and collision | verify | 50921 | 0x1408e90f0 |
| FirstPersonState::Update (slot 3) | 49795 | 50724 | 0x1408dec70 |
| TES grid update | 13148 | 13288 | 0x14019b0b0 |
| Grid shift | verify | 13440 | 0x1401a66e0 |
| ExteriorCellLoader::QueueCellLoad / pending test | verify | 18541 / 18548 | 0x14029c530 / 0x14029ce70 |
| Engine scene cull (with the camera frustum) | verify | 13409, 13408 | 0x1401a4a00, 0x1401a43c0 |
| Housekeeping round robin | verify | 36567 | 0x140646c40 |
| BGSDecalManager update | 15033 | 15220 | |
| Vtables: ThirdPersonState, FirstPersonState, LookHandler | 256647, 267810, 263052 | 205236, 214855, 208710 | 0x141872b48, 0x1418ef1f8, 0x1418b6d18 |
