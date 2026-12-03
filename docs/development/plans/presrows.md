# presrows: presentation interpolation, phase 3 (rows and palettes)

Lead notes for phase 3 of `presentation-interpolation.md` (section 4). Branch `feat/presentation-rows`, from org_integration 205c90870
(phases 0-2 merged). Uses the clock API of `presclock.md`.

## What changed

All in DCLF's `Core/Gpu/FrameValues.cpp` (plus its header, the report line, and the two diagnostics):

- **Clock per row and block.** `rowClock` (by slot, beside `rowPrevious`, moved into `Staged::rowClocks` and cleared with it) and
  `StagedBlock::clock`. Set where the sampling job writes the row: from `ActorRecord::clock` / `ObjectRecord::clock` (Main or Lane); a
  row or palette read live, a class item's row and LOD/billboards have none. The first-person members' rows and palettes
  (`ApplyRootViewSamples`) are Main with a first-person flag.
- **Times.** `Job::times` / `Staged::times` (`SampleTimes`): the snapshot's capture time on Main (`PresentationClock::MainTime`), the
  step's lane time on Lane (`LaneTime`), and the snapshot's main camera (rotation, eye) for first person. Set in `KickSample` from
  `Snapshot::Building()`. The upload job copies `PresentationClock::Current()` at `Kick` (it calls `FrameCamera::View()` first so the
  render's clock has begun).
- **Blend entries.** `rowBlends` (by slot) and `blockBlends` (by palette block offset): up to three timed samples plus the value the
  last upload drew. `ApplyOne` makes or feeds an entry only for a row applied `kDrawnPrevious` (a block with `drawnPrevious`) whose
  clock has a time, which already leaves out new objects, billboards, LOD and particle rows. A new entry is seeded with what was drawn,
  timed at the clock's previous applied sample (a still value holds until then and then moves). A gap in an entry's samples gets the
  same hold sample. A same-time sample replaces the newest. Anything else on the slot erases the entry: `kSampledPrevious` (a new
  owner, a new geometry set in the block), no clock (the record went), a block without a drawn previous.
- **Blend step.** `BlendDrawn`, in `RunUpload` after `DrawStill`, before `MeasureDrawnBodies` and `StoreLiveSpheres`: for each entry,
  the pair whose start is at or before the clock's presentation time, `Frame::Alpha`, then current = the lerp, previous = the last
  drawn value. Rows lerp the 3x4 world and the bound centre (radius the larger of the two; a hidden bound is not lerped, the newest
  is kept). Blocks lerp the current half; the previous half is the last drawn. Blending slots never go into `drawn.moving` /
  `movingBlocks`, so `DrawStill` leaves them alone. An entry leaves once its newest sample was drawn and an upload sent previous ==
  current. An epoch change (HistoryBreak, Teleport, CameraCut, loads, pause, non-world) collapses every entry to its newest sample,
  so they draw it and leave. The settle logic of the game half is unchanged.
- **Lerp.** Element-wise per 3x4 matrix, with each rotation row's length set to the lerp of the two rows' lengths (a 60-degree step
  would otherwise shrink the part by an eighth at mid-pair). Discontinuities draw the newest sample unblended: a translation jump over
  1024 units between consecutive samples, a rotation element change over 1.2 (about 75 degrees), or a hidden/shown change of the
  bound. The check is per mover (any bone of the block breaks the whole block).
- **First person.** `camB x lerp(camA^-1 MA, camB^-1 MB)` per matrix (and the bound centre), with camA/camB each sample's snapshot
  camera and camB the newest applied ticket's camera, which the first-person view draws with (`FirstPersonEpochs` builds its view from
  the ticket's first-person camera). The discontinuity check compares in camera space, so a flick is not a break. The first-person
  camera itself is not blended (decision 1: rotation immediate, and the arms are locked to it).
- **Rule 10's wording.** The comments on `Staged`, `BlendDrawn` and the class now say: a render draws its ticket's row set, with values
  blended to presentation time. Rule 9 holds: previous is what the last upload drew.
- **Diagnostics.** `FrameValues::NewestWorld(slot)` and `NewestPalette(offset, rows)` give the newest sample of a blended slot/block
  (made by uploads only while asked); `CaptureParity` compares the current palette half and the world against it (and skips the
  previous-half check for blended blocks), `FrameAudit`'s row audit likewise. The `[DCLF] frame values` line (CS_DCLF_STATS) gains
  "presentation blend: rows and palette blocks a frame, entries made, discontinuities, us a frame".
- **Switch.** Gated on `PresentationClock::Enabled()` (native, `CS_MOTION_INTERP`), and on native's drawn previous (guest never makes
  entries).

Shared files touched: none outside DCLF (FrameCamera is only read: `FrameCamera::View()` and `PresentationClock::Current()`).
WriterPublish is unchanged (the clock tags from phase 2 were enough).

## Results

Stage `presrows` (runs under C:/Modding/CS-AB/runs, prefix 1202-23 / 1203-00), native Vulkan unless named. The blend is on unless
the label says off (`--set cs.motion_interp=false`), back to back on one stage.

### interp-walk + smooth.py

| Run | Rates | cam d2 / still | player d2 / still | npc d2 / still | player-cam d2 / saw | npc-cam d2 / saw |
|---|---|---|---|---|---|---|
| presclock (phase 2) on, 1202-230144 | defaults | 0.43 / 0.0% | 5.53 / 59% | 5.05 / 59% | 5.53 / 11.3 | 5.05 / 8.7 |
| 1203-002724 pr-iw-def-on-2 | defaults | 0.54 / 0.2% | **0.60 / 0.2%** | **0.36 / 0.3%** | **0.28** / 12.4 | **0.57** / 8.5 |
| 1203-002816 pr-iw-def-off-2 | defaults | 4.89 / 42% | 5.28 / 42% | 4.76 / 42% | 2.11 / 20.6 | 4.25 / 10.2 |
| presclock on, 1202-230331 | cap 30, lane 20, uncapped | 9.93 / 1.7% | 7.43 / 80% | - | 12.95 / 68.1 | 12.74 / 61.3 |
| 1202-235615 pr-iw-l20-on2 | cap 30, lane 20, uncapped | 9.95 / 1.6% | **1.92 / 0.9%** | **1.20 / 2.2%** | 10.62 / 64.9 | 10.02 / 59.1 |
| 1202-235026 pr-iw-l20-off | cap 30, lane 20, uncapped | 11.82 / 80% | 7.39 / 80% | 7.43 / 87% | 10.16 / 59.2 | 12.20 / 57.5 |

(The off-2 run drew 99 presents/s against 145 for the others: CPUs busy with other leads' builds. The first build's runs, 1202-234659 /
234814 / 234916, read the same within noise: defaults player-cam 0.27, npc-cam 1.03.)

- Player and NPC bodies now move evenly at both rates: the still share falls from 59-87% to 0.2-2.2%, d2 by 4-15x.
- Body minus eye at defaults: player 5.53 -> 0.28, NPC 5.05 -> 0.57 (phase 2's numbers). Body and camera blend on the same Main times.
- At cap 30 the body-minus-eye d2 stays near 10: it is the camera's own d2 (9.95), the yaw steps presclock described (third person's
  eye swings round the pivot with each 30 Hz game-driven heading change; rotation is immediate by decision 1). That is presrot's lane.
- saw does not move: it is the 99th percentile of body minus eye against a straight line over 200 ms, which the third-person camera's
  own lag and collision moves dominate (off reads the same). It is not a stepping measure at these rates.
- Remaining spikes (p99 player 1.6, NPC 1.3 units at lane 20) are the presentation clock's single-render resets: four renders in
  the l20 walk had the clock inactive (blank alpha columns, `[PresClock]` 5 resets), each drawing the newest samples (20-60 units).
  One NPC jump of 44 units (1202-235615 row 2676, then 11 still renders) matches the largest lane steps of the off run (35-39 units),
  so it is the bandit's own motion (a lunge), not the blend.

### Journal volume and CPU (crowd-anim, CS_DCLF_STATS)

Per render, at update cap 60 (`saved_settings.Advanced={"Update Rate Cap"=60}`, about 138 renders/s in both), steady segment means:

| Segment | blended blocks / rows | KB sent on / off | upload send us on / off | blend step us | sampling us on / off |
|---|---|---|---|---|---|
| n0 (about 190 skins) | 265 / 530 | 1170 / 1100 | 560 / 380 | 112 | 360 / 360 |
| n40 (about 440) | 725 / 1060 | 1740 / 1580 | 950 / 520 | 270 | 650 / 600 |
| n80 (about 690) | 1150 / 1580 | 2350 / 2100 | 1230 / 670 | 420 | 820 / 810 |

Runs 1203-000544 (on), 1203-000728 (off). With uncapped updates (the config's default, 1202-235926 / 1203-000235) the difference is
smaller (n80: 2.2 vs 2.0 MB, send 1.6 vs 0.9 ms, blend 0.5 ms), since nearly every render brings new samples anyway.

So at 80 placed bandits the blend costs about 1 ms of producer time a render (0.42 ms blend step + 0.56 ms more sending) on the
frame values job (a pool thread, not the render thread) and 12% more upload bytes (2.35 MB against the plan's 3.8 MB estimate at
500 skins). The frame rate is the same on and off. No GPU blend pass is needed at this scale.

About 300-500 rows a frame blend even in the walk: skinned geometries' rows change every step with their animated bound, so their
bound centres blend. Cheap (they are 16 floats each).

### Other configs (all passed)

| Run | Result |
|---|---|
| first-person-switch (1203-000927) | passed, shots and bursts (pov-first spike 1.76, 0 flickering tiles) |
| camfix-turn+camfix+cap30, lane 20 (1203-001932 on, 1203-002147 off) | passed both. First-person turn burst: on 1.79 / off 0.5 spike, 0 flickering tiles in both; the weapon and hands hold the same screen place across the burst in both (strips compared by eye). third-turn spike 68.6 on / 57.2 off at the known (40,160)/(1640,0) spot (presclock: 9-68 in every build) |
| mvec-turn (1203-001114) | passed, all four shots (no smear on repeats) |
| cadence-still (1203-001205) | passed |
| cadence-drop-cells (1203-001259) | passed, no streaks after the three cocs |
| lane-combat (1203-001516) | passed (fight, ragdolls) |
| native-interior (1203-001618) | passed |
| guest+quick, d3d11+quick (1203-002324, 1203-002646) | passed (unchanged modes) |

Each changed .cpp (FrameValues, DrawsFrameValues, CaptureParity, FrameAudit) compiles on its own with the build's flags.

## What is left

- **SWF SetPosition / MoveTo hook** (follow-up, as the plan says): an explicit discontinuity flag from SceneWriterFramework for
  `SetPosition`, `MoveTo` and similar writers. Until then the 1024-unit jump threshold catches teleports, and a short scripted move
  (under 1024 units) slides over one period instead of popping.
- **Camera rotation at low update rates**: body minus eye at cap 30 is the camera's yaw swing (presrot's lead).
- **Single-render clock resets** during a walk at lane 20 (presclock's clock): each draws newest everywhere for a render. Worth a look
  at what sets HistoryBreak or a non-world frame there.
- The first-person camera itself is not blended (its view and the arms stay on the newest ticket's camera, so the arms are screen
  locked). If the world through a first-person view ever needs it, it should come from FrameCamera's blend, not here.
- Lights, grass collision bodies, wetness and shadow caster selection now lead the drawn bodies by one period (phase 4).

## Proposed decision line

Presentation interpolation phase 3: DCLF's frame values blend rows and palette blocks to presentation time. Written rows and blocks
carry a Main/Lane clock (from their record) and their ticket's sample times; ApplyOne keeps a sparse entry (three timed samples plus
the last drawn value) only where previous is what was drawn; the upload's blend step, after DrawStill, draws the pair around the
render's presentation time with the last drawn value as previous, and an entry leaves once its newest sample was drawn twice.
Element-wise lerp keeping row lengths; a 1024-unit jump, a rotation element change over 1.2, a hidden-root change, a new owner, a
lost record or a clock reset draws the newest sample. First-person members blend in the first-person camera's space. Rule 10 reads:
a render draws its ticket's row set, with values blended to presentation time. CS_MOTION_INTERP=0 turns it off.
