# Presentation interpolation and the input thread (native mode)

## Context

Native mode runs three rates: the render thread (free), main-thread passes (player, camera, input poll, snapshot capture;
capped at 60 by default or uncapped at 230-300/s), and the simulation lane (NPCs, Havok, world; 60 Hz grid). The render
thread draws the newest snapshot or repeats it, so:

- NPCs, physics objects and everything else the lane writes move in 60 Hz steps under a faster display.
- The player's body and the camera position step at the main-pass rate. Only mouse rotation is per render (late look).
- Gamepad look is consumed whole at the game's poll, so late look does nothing for pads today.

Nothing interpolates today. Earlier notes deferred it (decision 306, rw-b5b section 4) or proposed extrapolating the
player (decoupled-input-streaming section 4.2). This plan replaces both.

**Decisions taken for this plan (user, 2026-12-02):**

1. Interpolate between completed states. No extrapolation. Camera rotation stays immediate.
2. Each source is shown one of its own periods late: player body, mount, first-person arms and camera position blend
   between main passes; lane-written state blends between lane steps.
3. The render thread blends published poses whatever rate or source produced them. It never evaluates animation.
4. A dedicated input thread is the first phase. It owns mouse look (Windows Raw Input) and reads the gamepad.

Outcome: at any render rate, world and camera motion are continuous between simulation updates and look input is
sampled at the device's rate. The cost is one lane step (16.7 ms plus a jitter margin) of delay on NPCs and physics and
one main pass on the player's position.

## What already exists and is reused

| Piece | Where | Role here |
|---|---|---|
| Late look, `LookCamera` block, residual monitor | `src/Features/CameraLatencyFix/LateLook.{h,cpp}` | Immediate rotation; the position blend runs before it |
| Input tap (detour of the game's mouse `GetDeviceState`), virtual counts | `src/Features/CameraLatencyFix/InputTap.{h,cpp}` | Becomes a reader of the input thread's totals |
| Look latch at `PlayerCharacter::Update`, early poll | `src/Features/CameraLatencyFix/UpdateChain.cpp` | Unchanged |
| Per-render camera (`TakeDrawn`, `WriteMain`), previous = last drawn | `src/Snapshot/FrameCamera.cpp` | Gains the position blend |
| Sealed lane steps, main-thread records, `ActorSource` | `src/Simulation/Publication.{h,cpp}`, DCLF `Core/Gpu/WriterPublish.{h,cpp}` | Gain times and an explicit clock tag |
| Row and palette sampling and upload (`ApplyOne`, `DrawStill`, `RunUpload`) | DCLF `Core/Gpu/FrameValues.cpp` | Gains the blend step |
| `HistoryBreak`, `Teleport`, `CameraCut`, `LoadStarted`, `FirstAfterLoad` | `src/Snapshot/FrameSnapshot.h`, `Publication.cpp` | Reset the blend |
| `judder-walk` + `judder.py`, `shake.py`, `pose-watch`, `stall.py`, `mvec-turn`, `crowd-anim`, `CS_SIM_LANE_RATE` | `tools/cs-test/` | Measurement, low-rate testing |

## Design

### 1. Input thread (phase 1)

New `src/Input/InputThread.{h,cpp}` (native only, installed with the tap).

- One thread, above-normal priority, blocked in `MsgWaitForMultipleObjects`. It owns a message-only window registered
  for mouse Raw Input (`RIDEV_INPUTSINK`, never `RIDEV_NOLEGACY`). Each report adds to 64-bit totals (x, y, wheel) and
  updates buttons. It counts only while the game window is in the foreground (the tap's background gate today).
  Absolute-mode mice are converted to deltas.
- Gamepad: `XInputGetState` every 1-2 ms while a pad is connected. It is non-consuming, so the game keeps its own read.
  The thread keeps the newest right stick and its time-integral.
- Publication: one seqlock block (totals, wheel, buttons, stick, stick integral, QPC time). Readers never block.
- **The game's mouse read is served from the block.** A process has one Raw Input target per device class and
  DirectInput reads `WM_INPUT` itself, so the registration may silence DirectInput's mouse. The tap's `MouseRead` thunk
  therefore fills `DIMOUSESTATE2` from the block (counts since the game's last read, wheel in z, newest buttons) with no
  device call. The menu's wheel read (`Hooks.cpp` `RecordDirectInputWheelDelta`) keeps working through z. Keyboard stays
  on DirectInput.
- **Fallback.** Once a second the thread checks `GetRegisteredRawInputDevices`. If the registration failed or was taken
  (another plugin, or the engine's `Acquire` re-registering), the thread reads the DirectInput mouse itself at 1 kHz.
  Log once; show the active source in the Debug section. Which case a stock game lands in is tested first.
- Render side: `InputTap::Read()` becomes a lock-free load. The mutex and the render thread's device read go away.
- Gamepad look between polls: the render side turns by the game's gain at its last poll times the stick integral since
  the latch. The residual monitor covers the response-curve error.
- Tests: `ConsumeVirtual` stays a separate pair added to both sides. A new test command injects counts into the
  thread's totals, so unconsumed counts can be produced without focus.

### 2. Times and the presentation clock (phase 2)

- `Simulation::Publication::Step` gains the lane step's time and its seal time (QPC), set from `Lane::SyncPoint` through
  `Seal` and copied by `Take`. Lane time is capped per step, so alpha uses the lane's own time and the clock maps it to
  wall time from arrivals.
- Each record gets an explicit clock tag set in `WriterPublish::Publish`: `Main` (player, mount, first-person skeleton)
  or `Lane`. The existing main map is chosen by thread and also holds republished lane records, so it cannot serve.
- New `src/Snapshot/PresentationClock.{h,cpp}`, one clock per source. Fed (source time, arrival time) per new sample; per
  render it gives the presentation time `now - D`, with `D` = period plus a margin from measured arrival jitter (an
  async lane tail can seal a main pass late). For a sample pair it gives alpha in [0, 1]; a late sample holds at 1.
- In lockstep, or with the lane off, there is one clock.
- Reset on `HistoryBreak`, `Teleport`, `CameraCut`, `LoadStarted`, `FirstAfterLoad`, pause and non-world frames.

### 3. Camera position (phase 2)

- The snapshot carries the previous published pass's `CameraView`, pivot and capture time, so the camera's pair is the
  same pair the rows blend (the render thread may skip snapshots).
- The blend runs in `FrameCamera::TakeDrawn` before `LateLook::Correct`, so it works when late look is off or locked.
- Rotation: newest snapshot plus late look, as today. The latch and the residual monitor are unaffected.
- First person: lerp the eye. Third person with a captured pivot: lerp the pivot and the pivot-relative offset in camera
  space, pass both into `Correct`'s orbit. Without a pivot: lerp the eye. Locked camera states: lerp position, slerp
  rotation.
- `WriteMain` already turns `drawn.position - eye` into the view translation. Rebuild `drawn.view` / `viewProj` when only
  the position changed, for `View()` readers.
- The portal walk's guard band is angular only: add a positional pad of one pass of camera travel.

### 4. Rows and palettes (phase 3)

In DCLF's `FrameValues`:

- A per-slot clock/flags byte beside `rowPrevious` and in `StagedBlock`; times on `Staged` and `Job`.
- A sparse `drawn.blend` map keyed by slot and by palette block: a ring of **three** timed samples plus the last drawn
  value. Three, because the next sample arrives while the current pair is still being shown. Entries are created in
  `ApplyOne` only where previous is "last drawn" today, which already leaves out billboards, LOD, new objects and
  particle rows.
- A blend step in `RunUpload` after `DrawStill`, before `StoreLiveSpheres`: previous = last drawn, current = lerp of the
  3x4 world, bound centre and palette rows. Hidden bounds are not lerped. Blending slots stay out of `drawn.moving`.
- An entry is erased once alpha reached 1 and one upload sent previous == current. The game-half settle logic is
  unchanged.
- Rule 9 holds as is. Rule 10 becomes: a render draws its ticket's row set, with values blended to presentation time.
- Element-wise matrix lerp. Records are final skinning matrices with no hierarchy, and at 30 Hz or more the per-step
  rotation is small. A per-mover rotation threshold (and a speed threshold) draws the newest sample unblended.
- First-person arms blend in first-person-camera space (`camB * lerp(inverse(camA) * MA, inverse(camB) * MB)`), with the
  first-person camera on the same Main alpha, so they stay locked to the screen.
- Other discontinuities: first sample, a changed row owner or geometry set, a removed record, a hidden-root change. An
  explicit SetPosition / MoveTo flag is a new SceneWriterFramework hook family (follow-up; thresholds cover it first).
- `CaptureParity` and `FrameAudit` compare drawn rows: give them the newest sample.
- Journal: a blending row is sent once per render to each backing as today; volume rises from sample rate to render
  rate (estimate 3.8 MB a render at 500 skins). Measure with `crowd-anim`; a GPU blend pass is the fallback.

### 5. Remaining steppers (phase 4)

Light Limit Fix's captured lights, grass collision bodies and wetness, and shadow caster selection now lead the drawn
body by one period: blend lights and bodies on the same clocks. Then texture-transform values and particle rows.
World-anchored HUD markers and the underwater test stay on the newest camera.

### 6. Settings, docs (phase 5)

- "Motion Interpolation" (on by default in native) in the card with the NPC simulation rate
  (`AdvancedSettingsRenderer.cpp`), adopted per snapshot. The input thread switch goes in Camera Latency Fix. Debug
  lines for both clocks and the input source. Strings through `T(...)`.
- Decision log from 366: the interpolation model and rule 10's wording (supersedes 306 and the extrapolation proposal);
  the input thread and Raw Input (supersedes rel-camfix C-6). Update `render-thread-handoff.md` and
  `mod-compatibility.md`.
- Whether Camera Latency Fix leaves Beta is a separate call after hand testing.

## Phases

| Phase | Work | Depends on | Status |
|---|---|---|---|
| 0 | Measurement: per-Present columns in `stall-renders.csv` (both alphas, drawn camera position, drawn translation of the player's and a watched NPC's row); a script scoring the second difference per present interval and body minus camera. `judder.py` and `shake.py` stop looking renders up by snapshot id. Raw Input against stock DirectInput tested | - | done: decision 369 ([presmeasure.md](presmeasure.md)) |
| 1 | Input thread, tap served from it, gamepad look between polls | - | done: decision 368 ([inputthread.md](inputthread.md)); hand check of real devices pending |
| 2 | Times, clock tag, presentation clock, camera position blend | 0 | done: decision 370 ([presclock.md](presclock.md)); game-driven rotation blend: decision 372 ([presrot.md](presrot.md)), edge burst closed by 373 ([edgespike.md](edgespike.md)) |
| 3 | Row and palette blend, discontinuities, first person | 2 | done: decision 371 ([presrows.md](presrows.md)) |
| 4 | Lights, grass collision bodies, texture transforms, particles | 3 | done ([presstep.md](presstep.md); decision line pending). Particles and Advanced Skin's wetness stay unblended |
| 5 | Settings, Debug section, i18n, docs, decision log | 1-4 | done ([presui.md](presui.md); decision line pending) |

Phases 0 and 1 run in parallel. Leads work in their own worktrees; the main session validates and merges.

## Verification

- `./BuildDevFast.bat`; runs through `tools/cs-test` with `CS_TEST_BACKGROUND=1`, one load, early exit, Whiterun /
  WhiterunDragonsreach, affected configs only.
- Make faults obvious: lane at 20 Hz and update cap 30 with rendering uncapped.
- Phase 0's score before and after for a walking NPC (`judder-walk`), the running player and the camera eye: even
  displacement across renders, body minus camera constant.
- Consecutive-frame bursts: no stair-steps, no body slide, first-person arms steady during a flick.
- `mvec-turn`, `cadence-still`, `cadence-drop-cells`: no smear on repeats, no streak across a teleport or cell change.
  The other cadence configs expect unblended values and need new references.
- `camfix-turn`, `latency-look`: residual near 0, look latency no worse than 4.1 ms at cap 60.
- `first-person-switch`, `crowd-anim`, `lane-combat`, `native-interior`, `update-cap30`, `update-cap240`, guest and
  d3d11 quick (unchanged modes).
- By hand (focus, real mouse and pad): look feel, gamepad look, alt-tab, the menu's wheel and cursor.
