# presstep: presentation interpolation, phase 4 (remaining steppers)

Lead notes for phase 4 of `presentation-interpolation.md` (section 5). Branch `feat/presentation-steppers`, from org_integration
ba05f62bc (phases 0-3 merged). Uses the clock API of `presclock.md` and matches the row blend of `presrows.md`.

## Cause

Since phase 3 the bodies draw blended to presentation time, one period late. Everything else that follows a body was still taken from
the newest sample, so it led its body by up to one period (one lane step for NPCs, one main pass for the player):

- Light Limit Fix's captured lights: the render half placed each light at its capture (a scene record of the lane's step, or a live
  read on the main pass).
- Grass Collision's bodies: the snapshot's block held each actor's newest bodies.
- The sun cascades' caster test: the row's sun entry (the listed root's sphere, `BindlessPlacement::sunEntry`, row 7) was not part of
  the row blend, so it stayed at the newest sample while the world and bound blended. A caster at a cascade edge entered or left by its
  newest place.
- Light Limit Fix's local shadow cache weighed shadow lights against actors at their newest places.

## Changes

- **`Snapshot::PresentationTrack`** (new, `src/Snapshot/PresentationTrack.{h,cpp}`): keyed values blended on the render side with the
  rows' rules. Up to three timed samples a key on its clock; the pair whose start is at or before the clock's presentation time;
  `Frame::Alpha`; element-wise lerp. A same-time sample replaces the newest; a point that moved over 1024 units, a time going back or a
  changed width or clock restarts the key; an epoch change keeps each key's newest sample; a key the newest set did not feed leaves.
  Fed once per adopted capture (`BeginFeed(id)`), evaluated per render.
- **Lights** (`LightLimitFix.{h,cpp}`, `RenderScene.cpp` one line): `CaptureLights(snapshot)` records the snapshot id and its sample
  times (`MainTime`, `LaneTime(snapshot.sim)`; the light records are `Publication::Newest()`, the step the snapshot took). Each
  `CapturedLight` carries its clock: Lane for a scene record, Main for a live read (the player's and projectiles' lights, and lights
  without a record). `UpdateLights` places each light at its blended position (the LOD fade distance too). The local shadow cache's
  tracking blends the shadow lights (same keys) and the actors (player Main, NPCs Lane) for its distance tests; each actor's speed stays
  the captured step's travel, as before. Shadow maps keep their own projection (`LocalShadowData::ShadowProj`), so a blended light
  position does not misplace its shadow.
- **Grass** (`GrassCollision.{h,cpp}`): the block names each box's actor and its record's clock (`Block::sources`; records path only,
  so lockstep without the publication blends nothing). `PresentedBlock` keeps each actor's shapes in world space (the shapes are
  relative to the snapshot's eye, which the per-frame constants use too), blends them on the actor's clock and rebuilds the box extents.
  Used by the ORG path (`EarlyPrepass`) and the D3D11 path (`Update`). Shapes within a box are now sorted stably, so the same bodies
  keep their order between captures.
- **Shadow caster selection** (`FrameValues.cpp`, small): the row blend's value is now 20 floats (`kRowBlendWidth`): world, bound and
  sun entry. The sun entry lerps its centre and takes the larger radius (camera space for first-person members), like the bound. The
  per-object culls already read the blended rows: the GPU cull reads the uploaded row, the CPU pipeline's live spheres are written after
  `BlendDrawn` (`StoreLiveSpheres`) and its sun entry copy comes from the same rows (`FadeCpuStage::CopyRows`). The engine's light-level
  selection (`CalculateAndDrawShadowCasterLights`, which shadow lights cast) stays on the main pass; it picks lights, not casters.
- **Texture transforms** (`TextureTransformsPool.cpp`): the controllers write TexcoordOffset and the frame variables once a lane step,
  so scrolling materials stepped at the lane rate (measured below). The game half keeps its last three reads with their lane times
  (`LaneTime(Building()->sim)`); the render's kick hands the upload its presentation values (`KickInput`), and the upload lerps the pair
  around the lane clock's presentation time (the rows' pair rule). A component that moved more than 0.25 in one step (a scroll looping
  back, a switched value) draws the newest. Natively only; guest's kick carries no blend.
- **Measurement** (`StallProbe`, `Commands.cpp`, `smooth.py`, `configs/interp-light.toml`): per Present, the drawn and the newest
  position of a light the player or the watched NPC carries (`plight*`, `nlight*`; the owner is found at the capture by the first
  reference up the light's tree) and the centre of each one's grass bodies (`pgrass*`, `ngrass*`). `watch <n>,<speed>,<item>` gives the
  NPC an item and equips it. `interp-light` is `interp-walk` with a torch in the player's hand and one in the bandit's. `smooth.py`
  scores each point against its body (`rel d2`, `saw`).

Same gate as phases 2-3: `PresentationClock::Enabled()` (native, `CS_MOTION_INTERP`) and `FrameCamera::Owned()`. No engine reads on
the render thread: the render side reads only the captured lists and the snapshot's block. Guest and D3D11 take none of the new paths.

Shared files touched: `RenderScene.cpp` (one argument), `FrameValues.cpp` (the row width), `StallProbe`, `Commands.cpp`.

## Results

Stage `presstep`, runs under C:/Modding/CS-AB/runs (prefix 1203-0), native Vulkan unless named.

### Light and grass body against the body (interp-light)

Second difference per Present of point minus body (units), renders within two of a clock reset left out (the four single-render resets
presrows noted draw the newest everywhere). The `0` series are the newest samples in the same run: what the render drew before this
change, with the body already blended.

| Run | Rates | plight / plight0 - player | nlight / nlight0 - npc | pgrass / pgrass0 - player | ngrass / ngrass0 - npc |
|---|---|---|---|---|---|
| 1203-005422 il-l20-on | cap 30, lane 20, uncapped | **1.28** / 7.77 (p90 0.29 / 12.0) | **2.20** / 8.38 (p90 0.22 / 13.7) | **0.88** / 6.83 | **2.18** / 7.58 |
| 1203-005729 il-def-on | defaults | **0.24** / 5.55 (p90 0.30 / 6.69) | **0.18** / 5.15 | **0.25** / 5.32 | **0.15** / 5.00 |

RMS of the second difference (units); p90 in brackets. Drawn points now move with their bodies: light minus body is as even as the
body itself (p50 0.10-0.14, p90 0.22-0.30, the same as the body's own d2), where the newest point sawtoothed against the blended body by
5-14 units per Present. The light's own series at lane 20: still share 0.3% (newest 80-87%), uneven 0.22-0.34 (newest 1.7-1.9).
The l20 RMS left (1.3-2.2) is a few renders: nlight's largest second difference is 7 units against 33 for the newest.

With CS_MOTION_INTERP=0 (1203-005625 il-l20-off) nothing blends and light minus body is 5.70 RMS (the player's; the bandit's torch was
not drawn in that run): body and light step together but the hand swings against the palette centroid in steps.

### Shadow caster selection

No separate measurement: the sun entry now blends in the same entry as the world and bound (`kRowBlendWidth`), which every cull
reads from the uploaded rows. Configs below pass with their shots (shadows-blend, first-person-switch's first-shadow and
interior-shadow, llf-local-shadows).

### Texture transforms and particle rows (item 4)

Measured with CS_DCLF_STATS (`frame values' texture transforms` line) in interp-light at cap 30, lane 20, uncapped: about 650 of
5200 material rows scroll. Off (1203-011413 tt-false) the upload changes 160-290 of them a render (one render in three gets a new lane
step; the rest repeat), on (1203-011309 tt-true) 490-800 a render (every render moves). So they stepped at the lane rate, and now
move every render.

Particle rows were not blended. A particle system's rows hold per-update particle state (positions generated by the simulation each
update, camera-facing class rows), with no correspondence between two updates, so there is no pair to lerp; presrows' entries already
leave them out (no drawn previous). The visible case would be an emitter attached to a moving body (a spell's hand effect) whose
particles are in the emitter's space: blending that row's world like any mover would fix it. Not measured here; a follow-up if a
spell-casting scene shows it.

### Cost (crowd-anim, update cap 60, CS_DCLF_STATS)

| Run | n0 / n40 / n80 fps | blend step |
|---|---|---|
| 1203-010617 ca-true | 142 / 137 / 137 | 360-375 us a frame (1500 rows, 1100 blocks) |
| 1203-010756 ca-false | 143 / 137 / 137 | - |

Same frame rate on and off; the blend step is where presrows measured it (420 us at n80), so the wider row (20 floats) costs nothing
measurable. The light and grass blends run on the render thread over a few hundred lights and at most 64 boxes.

### Other configs

| Run | Result |
|---|---|
| llf-local-shadows (1203-005843) | passed, six shots |
| lane-combat (1203-005953) | passed |
| forest-walk (1203-010053) | passed; walk bursts 57-143 spikes, inside the range earlier builds show (54-189) |
| first-person-switch (1203-010252) | passed, shots and bursts (pov-first 1.01, 0 tiles) |
| quick, shadows-blend (1203-010430, 1203-010502) | passed |
| guest+quick, d3d11+quick (before the texture transform commit) | passed |

| after the texture transform commit: quick, mvec-turn, cadence-still, native-river, guest+quick, d3d11+quick (ps2) | all passed with their shots (mvec-turn's four, cadence-still's two, river's two) |

Each changed .cpp compiles on its own with the build's flags.

## What is left

- Particle emitters attached to moving bodies (above).
- The single-render clock resets (presrows' note) still draw the newest everywhere for one render: the light and grass points jump with
  the bodies there.
- Wetness (Advanced Skin) is not blended: its row carries the actor's z for the waterline, sampled into the shading rows at the ticket.
  The band rides one period ahead only while the actor moves vertically out of water (a few units at lane 20); blending it needs a clock
  on shading rows in FrameValues. Left as a follow-up.
- The engine's light-level shadow selection (which shadow lights cast) stays on the main pass.

## Proposed decision line

Presentation interpolation phase 4: lights, grass collision bodies and the sun entry blend with their bodies. A render-side keyed
blend (PresentationTrack: three timed samples a key, the rows' pair and alpha, the 1024-unit break) places Light Limit Fix's captured
lights (Lane for a scene record, Main for a live read) and the local shadow cache's actors, and Grass Collision's bodies per actor (on
the record's clock), at presentation time. The row blend also lerps the sun entry, so the cascades' caster test follows the drawn body.
Texture transforms keep their last three lane-step reads and lerp on the lane clock (a 0.25 jump draws the newest). Particle rows and
Advanced Skin's wetness stay unblended.
CS_MOTION_INTERP=0 turns it off.
