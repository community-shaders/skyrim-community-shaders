# presclock: presentation interpolation, phase 2 (times, clocks, camera position)

Lead notes for phase 2 of `presentation-interpolation.md` (sections 2 and 3). Branch `feat/presentation-clock`.

## What changed

- **Step times.** `Simulation::Publication::Step` has `time` (the lane's own time: the summed real seconds of every sealed lane
  step, each capped as `EnterLaneTime` caps it), `seconds` (the step's game seconds) and `sealNs` (steady clock at the seal).
  `Lane::SyncPoint` passes the step's game and real seconds to `Seal(a_game, a_real)`; `Make` copies the sealed values into every
  step, so `Take`'s steps between seals carry the last seal's times.
- **Clock tag.** `Simulation::Publication::Clock { Main, Lane }`. `ActorRecord::clock` is set in `WriterPublish`'s actor `Publish`
  from the actor, not the thread: the player (any source) and the mount whose job the player's body runs on the main thread are
  Main, every other actor Lane (the sync point's main-thread republish of NPCs stays Lane). `ObjectRecord::clock` is Main only for
  a main-thread write in a pass that runs no lane step (`Lane::MainOnlyPass`); projectiles and the lane's jobs are Lane.
- **Presentation clocks.** New `src/Snapshot/PresentationClock.{h,cpp}`. One clock per source, fed on the render thread at
  adoption: Main with (capture time, publish time) per new snapshot, Lane with (step time, publish time of the first adopted
  snapshot that carries the step). Source time maps to wall time by an offset that follows arrivals (gain 0.05 a sample). The
  period is an EMA of source steps (divided by the id gap when the render side skipped snapshots). The margin is a decaying peak
  of the residual lateness (floor 0.5 ms, at most one period). D = period + margin, eased per render (up 0.25, down 0.02).
  Presentation time = now - D - offset, in source seconds. In lockstep or with the lane off both clocks use the main clock's D.
  A gap over 250 ms or a lateness over 250 ms re-anchors. Reset (epoch step, frame inactive) on HistoryBreak, pause and non-world
  frames. Exit report: one `[PresClock]` line (period, margin, delay, samples, anchors, late renders per clock).
- **Camera samples.** `FrameSnapshot::camera` (this capture: id, steady-clock time, view, mode, third person's pivot) and
  `previousCamera` (the previous published game update's). Mode: FirstPerson, ThirdPerson (third person or mount, not the
  animation camera), Locked (everything else). The pivot is the third-person state's camera anchor, as late look's orbit uses.
- **Camera blend.** `FrameCamera::TakeDrawn` calls `PresentationClock::BeginRender`, then `Place`, then `LateLook::Correct`. The
  render side keeps the last four camera samples by id (each adopted snapshot's camera and previous one; the previous one is
  skipped on a snapshot with a break event, which repeats without HistoryBreak). It takes the pair around the main presentation
  time (the oldest pair at alpha 0 when it is earlier, the newest at alpha 1 when the next sample is late). The three modes must
  agree, and a pair more than 1024 units apart draws the newest. First person lerps the eye. Third person with pivots lerps the
  pivot and the eye's offset in each sample's camera space, placed by the newest rotation, and hands the blended pivot to
  `Correct`'s orbit. Without pivots it lerps the eye. Locked lerps the position and slerps the rotation. Rotation otherwise stays
  the newest snapshot's plus late look. View, proj and viewProj are rebuilt from the placed camera (view is camera-relative, so
  only a locked blend changes them; `WriteMain` keeps turning `drawn.position - eye` into the view translation).
- **Portal walk pad.** `PortalViews::Build` moves every frustum plane out by the camera's travel since the last walk (at most
  256 units; a larger jump pads nothing), on top of late look's angular guard.
- **Switch.** `CS_MOTION_INTERP` (bool, default 1, `cs.motion_interp`), native only. Registered in `SwitchRegistry.cpp` and
  `tools/cs-test/switches.json`.

Shared files touched (small): `Simulation/Publication.{h,cpp}`, `Simulation/Lane.cpp` (one line), `WriterPublish.{h,cpp}`,
`Snapshot/FrameSnapshot.h`, `Snapshot/Publication.cpp`, `Snapshot/FrameCamera.cpp`, `LateLook.{h,cpp}` (the optional pivot
argument of `Correct` only), `PortalViews.cpp`.

## API for the phase 3 lead (rows and palettes)

- Sample times. A Lane record's time is its step's `Step::time` (`PresentationClock::LaneTime(step)`): FrameValues' `Job::sim`
  reaches it, so `Staged` can carry it per block. A Main record's time is the snapshot's capture time
  (`PresentationClock::MainTime(snapshot)`, `snapshot.camera.timeNs`): the job is kicked from a snapshot (`kickBuilding`), so add
  that value to `Job` beside `sim`. A record's clock is `ActorRecord::clock` / `ObjectRecord::clock`.
- Per render, after `FrameCamera`'s `TakeDrawn` ran (it calls `BeginRender` once a render frame), `PresentationClock::Current()`
  returns a `Frame` value: `active`, `epoch`, `present[clock]`, and each clock's newest two sample times. Copy it into whatever
  blends on another thread. `Frame::Alpha(clock, from, to)` gives alpha for any sample pair on that clock (1 when inactive,
  late or degenerate). Hold three samples (the plan's ring), take the pair whose start is at or before `present[clock]`, and
  drop held samples when `epoch` changes: that is how the camera does it (`Place` in `FrameCamera.cpp`).
- The camera's pair and the player's rows use the same Main times (capture time of the same snapshots), so body and camera
  blend in step once phase 3 lands.
- Measurement columns: `PresentationClock::CameraAlpha()` (the camera's blend alpha this render) and
  `Current().NewestAlpha(Clock::Lane)` (the lane's newest pair).

## Known limits

- Phase 2 alone blends only the camera position. The player's body (Main rows) is still drawn at the newest pass, so in third
  person the body leads the camera by up to one main pass until phase 3; body-minus-camera gets worse with phase 2 alone. First
  person's arms use their own camera (`FirstPersonEpochs`), so they are unaffected.
- The portal pad widens the outer frustum only; portal sub-frustums through the eye are not padded.
- `CameraView::worldToCam` of the drawn camera stays the snapshot's (no reader of the drawn one uses it; `Correct` leaves it too).

## Runs

Stage `presclock` (cs-test runs under C:/Modding/CS-AB/runs, prefix 1202-22). All native-vulkan unless named.

| Run | Result |
|---|---|
| quick (q-nvk) | passed; main period 16.6 ms, delay 18.7 ms; lane margin 2.5 ms |
| mvec-turn (mv, m2mv) | passed, both shots sets (no smear on repeats) |
| cadence-still (cs) | passed |
| cadence-drop-cells (cdc, m2cdc) | passed, no streaks across the three cocs; drop:3 makes most renders late (held at 1, as designed) |
| camfix-turn+camfix+cap30 (ct, ctoff, before the inputthread merge) | on: burst spikes 0.16-4.8, 0 flickering tiles; off: first-turn 33.8 (576 tiles), third-turn 28.5 (134 tiles) |
| same at lane 20 Hz (m2ct, m2ctoff, after the merge) | on and off alike: four bursts under 1; third-turn 62-68 at (40,160) f26 with ~970 tiles in both, so not the blend. Lane clock at 20 Hz: period 49 ms, margin 15 ms, delay 67 ms |
| latency-look on/off (m2ll, m2ll0) | look chain unchanged (poll to update 0.4 ms, publish to adoption 3.8-4.0 ms p50 in both); residual 0.000 |
| update-cap30 (u30) | passed |
| update-cap240 (u240, u240b, u240off) | first run failed the turn shot (view direction differs from the reference); rerun on and off both passed: a flaky turn amount, not the blend. Main period 4.2 ms, delay 5 ms; lane margin 4.5-5.3 ms (the async tail) |
| guest+quick, d3d11+quick (m2qg, m2qd) | passed (unchanged modes) |

The camfix bursts measure image change, not position steps, so they are not the score.

## Score (interp-walk + smooth.py, after merging presmeasure)

`StallProbe::OnPresentationAlpha(camera alpha, lane newest-pair alpha)` is called once a render in `TakeDrawn` while the clock is
active. On and off ran back to back on stage presclock (git 03170c613).

| Run | Rates | cam d2 / uneven / still | player d2 / still | player-cam d2 / saw | npc-cam d2 / saw |
|---|---|---|---|---|---|
| 1202-230144 iw-def-on | defaults | **0.43 / 0.14 / 0.0%** | 5.53 / 59% | 5.53 / 11.3 | 5.05 / 8.7 |
| 1202-230238 iw-def-off | defaults | 5.23 / 1.19 / 59.1% | 5.49 / 59% | 1.73 / 11.1 | 4.29 / 13.6 |
| 1202-230331 iw-l20-on | cap 30, lane 20, uncapped | **9.93 / 0.33 / 1.7%** | 7.43 / 80% | 12.95 / 68.1 | 12.74 / 61.3 |
| 1202-230437 iw-l20-off | cap 30, lane 20, uncapped | 11.68 / 1.68 / 80.2% | 7.32 / 80% | 10.01 / 56.6 | 12.24 / 55.1 |

- The camera's still share drops to 0-2% and uneven to 0.1-0.3 at both rates. d2 drops 12x at defaults.
- Body minus camera rises, as expected while the rows still step (phase 3).
- At cap 30, cam d2 stays near 10. The CSV shows why: the alpha ramps evenly (0.2 a render), and the remaining spikes (4.6 units
  against 2.2 a render) are exactly the renders where the drawn yaw steps (0.03-0.05 rad, game-driven heading changes on the
  route, no look input). Third person's eye is pivot + newest rotation x offset, so a 30 Hz rotation step swings the eye around
  the orbit. That follows from "rotation immediate" (decision 1). Blending the game-driven part of rotation (turns that late
  look does not supply) would remove it; that is the user's call.
- Using the snapshot's game time instead of the capture time as the main source time changed nothing (runs 1202-231339,
  1202-231231); the capture time stays, as the plan says.

## camfix-turn third-turn spike (lane 20, cap 30)

| Build | Runs | third-turn spike |
|---|---|---|
| org_integration c1a963629 (no presclock), stage presclock-oi | 1202-230543 oi-ct, oi-ct2 | 19.4 (0 tiles), 22.9 (30 tiles) |
| presclock, CS_MOTION_INTERP=0 | 1202-225006 m2ctoff, 1202-231432 ct3off | 67.9 (969 tiles), 9.3 (2 tiles) |
| presclock, on | 1202-224709 m2ct, 1202-231557 ct3on | 62.4 (975 tiles), 57.3 (2 tiles) |

It is in org_integration too, and it varies run to run from 9 to 68 in every build. Two runs each cannot tell whether it comes
from inputthread or whether the blend makes it larger.

## Proposed decision line

Presentation interpolation phase 2: lane steps carry their time (summed capped real seconds) and seal time; actor and object
records carry a Main/Lane clock tag set from the actor (player and its main-thread mount are Main); one presentation clock per
source maps source time to wall time from arrivals and shows it at now - (period + jitter margin), one delay in lockstep; the
native camera's position blends between the last two main passes before late look (locked states also slerp rotation), with a
positional pad on the portal walk; CS_MOTION_INTERP=0 turns it off.
