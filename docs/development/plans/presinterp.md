# presinterp: presentation interpolation, user decisions of 2026-12-04

Lead presinterp, branch `feat/pres-interp`, base f373594d2 (decision 413). Survey: `org-port-worktrees/_notes/survey-interpsurvey.md`.

## Decisions implemented

1. Input-driven rotation when late look does not supply it (off, auto-disabled, locked) stays stepped: the drawn rotation is the
   newest snapshot's, turned back only by the game-driven part. No code change was needed beyond keeping that rule.
2. Game-driven tilt blends like game-driven pan, with one formula for both axes.
3. Time-driven shader values use game time at presentation time.
4. The first-person pass draws with the drawn camera.
5. Consolidation onto `Snapshot::Presented<T, Traits>`.

## 1-2. Game-driven turn (heading and elevation)

- `LateLook::SplitTurn` (was SplitHeading) splits each capture's change of heading **and** elevation into the look input's part
  (counts consumed since the last capture times the gains) and the game's part. One run, one step vector, one break
  (`kMaxGameTurnBlend`, 0.2 rad over both axes). The block carries `gameTurnRun`, `gameTurn{yaw, pitch}`, `gameTurnStep`,
  `gameTurnPrevious`.
- Pitch's input part uses the elevation per count learned before this capture. Pitch input with no learned gain starts a new
  run (the split is unknown, so the newest is drawn). A pitch limit that cut the input short adds no game turn.
- `LateLook::Turn(rotation, yaw, elevation)`: elevation about the camera's right axis, then heading about world up. Late look's
  correction and the presentation blend's turn-back both use it, so the axes are handled one way.
- `FrameCamera::Place` turns the newest rotation back by `newest.gameTurn - lerp(pa, pb)` on both axes.
- Culls: `GuardAngle` is angular and `WidenFrustum` widens all four sides, so the portal walk already covered pitch; the side
  effects pre-cull measures the view direction's turn, which includes pitch. Comments updated, no code change.
- Sun cascade fit: not padded, for late look or the blend (rel-camfix.md already lists it). The blend adds at most one main
  pass of game-driven turn at the frustum edges; late look's correction (up to its limit) is larger and has the same gap. Left as
  is: padding the fit lowers shadow resolution.

## 3. Game time at presentation time

- `PresentationClock::Frame::gameTime`: the snapshots' game seconds lerped on the main clock between the adopted snapshot's
  previous capture and its own (a 4-sample `Presented` ring), clamped so it never runs back within an epoch and never passes the
  newest. Inactive frames (pause, break, Motion Interpolation off, guest, D3D11) use the snapshot's own game time.
- `State::Timer` (SharedData::Timer: caustics, volumetric fog noise, stars, Dynamic Cubemaps, scene settings) reads it.
- `PresentationClock::AtGameTime(track, ticketTime, value)`: a ticket's time-driven value placed on the game-time axis and taken
  at the render's game time. The ticket's game time is captured into `FrameGlobals::gameTime` and the sky ticket.
  - Grass wind timer (`GrassTables::WindTimeBase`); previous time base = the last render's.
  - Tree wind: the tickets' frame seconds are summed per scene, taken at the render's game time, and each render steps the GPU
    clocks by the difference from the last render (the sum stays the game's).
  - Cloud layer texture offsets (`SkyNative::TicketGlobals`, wrapped lerp).
- Not done: water normal scroll and the water reflection timer. The water material rows are evaluated on the game half from
  material bytes (`CaptureGameFrame`), so they need a render-side override of those fields first.

## 4. First-person pass on the drawn camera

- `FirstPersonEpochs::CaptureCamera` (native): rotation and eye from `FrameCamera::View()`, frustum and port from the engine's
  first-person camera.
- FrameValues places the first-person members by the same drawn camera: each upload's job carries the render's drawn camera, and
  first-person entries are evaluated in their sample's camera space and put at it (also for one sample, and with Motion
  Interpolation off). First-person entries never leave the blend as still, since the drawn camera can move without a new sample
  (late look). The members keep their place on screen, and their world position, lights and eye agree with the world pass.

## 5. Consolidation

`Snapshot::Presented<T, Traits, N>` (Snapshot/Presented.h) holds up to N timed samples and the last drawn value, with
`PairStart` / `PairAlpha` as the one pair rule (pair whose start is at or before the presentation time, factor clamped to [0, 1]).
Traits give `Lerp(a, b, t, out)` and `Discontinuous(a, b)`. The blend factor comes only from PresentationClock's times.
- Camera: `FrameCamera::Place` holds a `Presented<Pose, PoseTraits, 4>` on the main clock (a mode change or a 1024-unit step
  breaks; rotation slerps, used for locked states). Samples go in by snapshot id.
- `PresentationTrack` (Light Limit Fix, Grass Collision): each key is a `Presented<std::vector<float>>` with the 1024-unit jump
  trait; the API is unchanged.
- `TextureTransformsPool`: the reads stay the game half's shared rings (one per read, not per entry); the pair is picked with the
  shared rule.
- `PresentationClock::Frame::Alpha` uses `PairAlpha`; game time and the time-driven values use `Presented` (part 3).
- FrameValues: **not moved** this round. Its entries have run-time widths, first-person camera spaces, the "hold until the
  clock's previous time" rule and the still/erase bookkeeping on the hot upload path; moving them needs its own round with a
  crowd-anim measurement. Its pair selection now calls `PairStart`, so the rule itself is shared.

## Evidence

Native Vulkan, `pres-interp` config (this branch's tools/cs-test/configs), cap30 + camfix, stall probe on; stall-renders.csv's
drawn yaw and pitch per Present.
- presinterp-c (interpolation on). The game-driven pitch sweep: the drawn pitch moves inside every pair whose snapshot pitch
  changed (snapshot 4.5 -> 2.5 deg: Presents draw 4.415, 3.386, then 2.5) and holds where the source holds (the harness applies a
  setangle every few updates). 60 Presents over 30 snapshots, 24 with a pitch change; the yaw sweep (the blend that existed before)
  reads the same, 31 of 70. Same in first person.
- presinterp-off (`cs.motion_interp=false`, the stepped reference): the same sweep changes pitch on 9 of 139 Presents.
- Input look (third person, mouse rate 60,20, late look on): drawn yaw leads the snapshot and moves every Present; drawn pitch
  equals the snapshot's (late look's pitch gain was never learned at 20 counts/s, "pitch 0.000000 rad a count" in the log): input
  pitch without late look steps, as decided, and this is unchanged from before.
- First person, sword and shield drawn: bursts f-pitch, f-yaw, f-look look right (arms in place, lit like the world; no swing
  between consecutive frames beyond the idle animation).
- Wind (still burst, camera still, grass and trees): mean cell change on repeat renders 31.2 against 33.4 on first renders with
  interpolation on; 20.0 against 76.1 with it off. Wind moves on every render.
- Water (river-flicker + cap30): repeat/first change 67/164 (on) against 53/209 (off), and 192/383 against 82/453 east: better, still
  uneven, because the water normal scroll is not presented yet (Left).

## Left

- Water normal scroll and the water reflection timer (material rows evaluated on the game half).
- FrameValues onto `Presented` (above).
- Sun cascade fit unpadded for rotation (late look and the blend).
- Late look's pitch gain is learned only from captures with 2 or more counts of y; at slow pitch input it stays 0 and input pitch
  then steps. Pre-existing.
