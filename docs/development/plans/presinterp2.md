# presinterp2: late look's pitch gain, water at presentation time, FrameValues on Presented

Lead presinterp2, branch `feat/pres-interp-2`, base 4d46081dd (decision 420). Follows `plans/presinterp.md` (decision 414) and
`plans/waterrefl.md` (decision 411). User report still open: water reflections slide and snap back while a third-person camera
pitches (river outside Whiterun, native Vulkan, DLSS, about 100-120 fps against 60 Hz updates, late look on).

## 1. Late look's pitch gain

Cause: `LateLook::LearnPitch` learned the elevation per count of y only from a capture whose own y counts were 2 or more. Slow
pitch input (one count every few updates: 20 counts a second is a third of a count an update at 60 Hz) never taught it, so the
gain stayed 0, late look did not correct pitch, and input pitch stepped at the update rate while the world rendered between
updates. A real mouse moved at a usual speed gives several counts an update, so in a session with any faster vertical move the gain
was learned; slow aiming before the first faster move stepped.

Fix: captures with y input are summed until a whole count is in, and one count gives a sample (mouse counts are whole, and the game
applies a capture's counts before the camera is built, so a single count is exact). Captures without y input stay out of the sum
(a turn there is the game's own). The first gain waits until the summed move is above rounding (2e-4 rad), so a low sensitivity
sums a few counts. Limits and the 3x outlier gate are unchanged.

## 2. Water normal scroll and reflection timer at presentation time

The water material rows are evaluated on the game half (`WaterSceneRows.cpp` KickMaterials), so the normal scroll (the engine
writes it each update: sincos(wind direction) x wind speed x the water clock, wrapped to [0, 1)) and the reflection timer
(ReflectionColor.w, which drives the flowmap scroll) held on repeated renders.

- The material row gains `scrollRate[2]`: NormalsScroll0 and 1's change a game second between the last two kicks, taken the short
  way round (the scroll wraps at 1). Zero for a new row or a gap over 0.5 s.
- The per-render frame row gains `Presentation.x`: the game seconds from the ticket (`FrameGlobals::gameTime`) to the render's
  presentation game time (`PresentationClock::Frame::gameTime`), clamped to [-0.5, 0]. Decision 414's clock keeps that time between
  the ticket's previous capture and its own, so `scroll + rate x gap` is the lerp of the last two captures' scrolls.
- The frame row's Eye.w (the timer) is taken at the render's game time with `AtGameTime` in `Port::CaptureFrame` (native), and the
  DCLF water draw reads it in place of the material row's timer. WaterNative's batch draws get the same timer through CaptureFrame;
  their scroll is still the capture's (they read material bytes per batch).
- Guest: the frame row is the game half's, gap 0 and the capture's timer, so nothing changes there.

## 3. FrameValues entries on Snapshot::Presented: measured, not merged

Branch `feat/pres-interp-2-fv` (e9780d80c, on top of this branch's water commit): each row and palette block entry is a
`Snapshot::Presented` of samples (a row's 20 floats in place, a block's in a vector, each with its snapshot's camera) with traits for
the matrix lerp, first-person placing by the drawn camera and the break test; the hold until the clock's previous time is the newest
pushed again at that time. `Presented` gained `MutableDrawn()`.

crowd-anim with `dclf.stats=true` (one run each; other sessions' builds loaded the CPUs in both), the report's "presentation blend
... us a frame" at n0 / n40 / n80, same entry counts (about 500/1000/1450 rows, 250/680/1060 blocks):
- before (presinterp2-crowd-a2): 130 / 325 / 510 us
- after (presinterp2-crowd-b): 178 / 410 / 650 us

About a third more per entry (the samples are copied and swapped whole where the old entry moved one flat array, and the newest is
copied out before first-person placing). Per the brief it is reported, not merged.

## Evidence

Stage presinterp2 (this branch). Native Vulkan unless named.
- presinterp2-wpt2/wpt3, `native-vulkan+water-pitch-third+cap30+camfix --set cs.stall_probe=true` (new config, third person at
  Riverwood's river). Log: `pitch -0.001063 rad a count` learned during the slow sweep, the session's first pitch input (presinterp's
  run had 0.000000 at the same input rate). stall-renders.csv, slow sweep (20 counts/s, about 4 Presents an update): the drawn pitch
  moved 337 times, 285 of them on repeated snapshots (input before the game), each by one count's gain, leading the snapshot.
- Bursts (bandshift.py: vertical shift per consecutive frame of the mill wall and of the water's reflection of it):
  - slow: wall and reflection moved on the same 14 of 39 Presents (each count), by -0.96 / -0.85 px; no Present moved one alone.
  - down and up (240 counts/s): both moved on every Present (35/35, 39/39), the reflection at a steady 0.8 of the wall (the
    reflection's parallax); no slide-and-snap pattern at snapshot boundaries.
  - Looked at the frames: the water, its reflections and the bank look right.
- presinterp2-nriver, `native-vulkan+river-flicker+cap30` (about 4 renders an update): water change on repeat renders against
  first renders 1.88 / 2.31 (0.81) at the river and 1.56 / 1.56 east. presinterp's ratios before the scroll was presented were 0.41 /
  0.50 (its own region and measure, so only the trend compares; about 1 is even motion). Passed, no flickering tiles.
- presinterp2-griver, `guest+river-flicker`: passed, no flickering tiles, the water looks as before (frame row gap 0).

## Left

- The user's slide is still not reproduced. With the pitch gain learned from the first count, input pitch and water now move on
  every Present in the lab. If the user still sees it, it is likely DLSS history on water (no reactive mask) or something only their
  setup has; a short recording would tell.
- presinterp2-wpt3's down burst had one frame (f031) where the light shafts behind the water wheel were darker for one Present
  (15 flickering tiles at the top right); not in the other bursts or the reruns. Not water; not chased.
- presinterp2-wpt (first try) failed at the first world frame with `native pacing: Renderer::End's code ... is not the engine's`
  while the config turned ImprovedCameraSE off; the rerun with it on passed. Unexplained, once.
- WaterNative's batch draws (not DCLF's water rows) still take the capture's scroll; their timer is presented.
- FrameValues onto `Presented` (above): needs a cheaper sample layout first, or stays as it is.
- Sun cascade fit unpadded for rotation (from presinterp).
