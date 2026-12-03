# presui: presentation interpolation, phase 5 (settings, Debug sections, docs)

Lead notes for phase 5 of [presentation-interpolation.md](presentation-interpolation.md) section 6. Branch
`feat/presentation-settings`, from org_integration f8b99392b (phases 0-4 and the rotation blend merged).

## What changed

- **Motion Interpolation setting** (Advanced, Simulation Lane card, below the NPC simulation rate; on by default; native only).
  `Snapshot::PresentationClock::Setting()` / `SetSetting()`, saved as `Advanced."Motion Interpolation"` (loaded only when it is a
  boolean). `CS_MOTION_INTERP` (cs-test `cs.motion_interp`) overrides it when set; the saved value is kept, and the checkbox is
  disabled with a note while the switch is set.
- **Adopted per snapshot.** Each capture (game update and frame-only) stores `PresentationClock::LatchCapture()` in
  `FrameSnapshot::motionInterp`. Render-side consumers follow the adopted snapshot through `Frame::enabled` (set in
  `BeginRender`); game-half readers (late look's guard angle, the portal walk's pad) read `Enabled()`, the newest capture's value.
  `Available()` is the old static "native" part. Consumers:
  - `BeginRender`: a snapshot with it off makes the frame inactive (one epoch step, as a pause does).
  - DCLF `FrameValues`: a ticket kicked from a snapshot with it off carries no sample times, so `ApplyOne` makes no entries and
    erases those it writes; held entries collapse at the epoch step and leave. `Kick` copies the frame whenever native.
  - Texture transforms: the game half keeps no reads while off (and drops the held ones, so turning on starts fresh).
  - `PresentationTrack` (lights, grass): `BeginRender` with a disabled frame drops every key; `BeginFeed` checks the frame.
- **Mouse source setting** in Camera Latency Fix: "Read the Mouse With Raw Input" (on by default, native only). inputthread.md
  removed the pre-thread DirectInput path, so off picks the input thread's DirectInput read at 1 kHz from the start (the fallback's
  read). The game's poll pushes the adopted value (`Input::Thread::SetRawInput`); the thread switches at its next wake: to
  DirectInput it removes its Raw Input registration (`RIDEV_REMOVE`); back to Raw Input it `Unacquire`s the DirectInput mouse it
  acquired (that removes DirectInput's registration) and registers again, clearing the loss count. The Debug section names
  "DirectInput (setting)" apart from the fallback. Camera Latency Fix's `.ini` 1-0-0 -> 1-1-0 (settings struct changed); its
  loaded `MaxCorrectionDegrees` is clamped to the slider's range.
- **Debug sections.** The Simulation Lane card has a `Util::DebugSection`: blending now and clock resets; per clock period, delay,
  margin, alpha, samples, anchors and late renders (`PresentationClock::GetStats`, now with the newest pair's alpha); the entries
  each blend holds (`PresentationClock::NoteHeld`: DCLF rows and palette blocks at each blend step, Light Limit Fix's and Grass
  Collision's keys after each feed, texture transforms lerped by the last upload). The input source stays in Camera Latency Fix's
  Debug section (inputthread's lines, reused); the card points there.
- **Docs.** render-thread-handoff.md: "Presentation interpolation" and "The input thread" under section 1, two rows in section 2,
  rule 10's new wording. mod-compatibility.md: "Native input and motion interpolation" (Raw Input ownership, mods registering Raw
  Input or reading the mouse through DirectInput, `ClipCursor`, what interpolation means for mods writing transforms).
  presentation-interpolation.md: phases marked done with decisions 368-373.
- `CS_MOTION_INTERP`'s switch-table description now says it overrides the setting.

Shared files touched (small): `Snapshot/FrameSnapshot.h` (one field), `Snapshot/Publication.cpp` (two lines), `State.cpp`
(save/load), `FrameValues.cpp`, `TextureTransformsPool.cpp`, `LightLimitFix.cpp`, `GrassCollision.cpp` (gates and a count each).

## Runs

(below)

## For the user (menu)

1. Settings, Advanced, "Simulation Lane" card: "Motion Interpolation" under "NPC Simulation Rate". Hover the hint. Turn it off
   and on while walking among NPCs: off, NPCs and your character step at their update rates under a faster display; on, they move
   evenly. Open the card's "Debug" heading: the two clocks and the blend counts (they drop to 0 when it is off).
2. Camera Latency Fix's page: "Read the Mouse With Raw Input" at the bottom. Turn it off: the Debug section's "Mouse source"
   reads "DirectInput (setting)"; mouse look, buttons, the wheel and the CS menu cursor still work. Turn it back on: "Raw Input",
   "registration lost" unchanged. Both settings save with the menu's Save.

## Proposed decision-log line

presui: presentation interpolation phase 5 (settings and docs). "Motion Interpolation" (Advanced, Simulation Lane card, on by
default, native) replaces CS_MOTION_INTERP as the control; the switch overrides it when set. Each capture stores the setting in
the snapshot and a render follows the snapshot it adopted (Frame::enabled), so a change never lands mid-frame; off, tickets carry
no sample times and held entries draw their newest sample and leave. Camera Latency Fix's "Read the Mouse With Raw Input" (on by
default) picks the input thread's DirectInput 1 kHz read when off (the pre-thread path is gone); .ini 1-1-0. Debug: the Simulation
Lane card shows both clocks and each blend's entries; the input source stays in Camera Latency Fix's. Handoff and mod
compatibility docs describe the model, rule 10's wording and the input thread.
