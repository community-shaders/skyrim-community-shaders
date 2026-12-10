# fly-jitter: the fly command's camera stepping back and forth in native

Lead notes (flyjitter). Branch `fix/flyjitter`, from `feat/render-camera` at bf235fc7ab.

## Symptom

On the random camera flights (`fly` test command; `cellfly.toml`, `cellfly-d3d11.toml`) the camera jitters backwards and
forwards.

## Measurement

`tools/cs-test/configs/flyjitter.toml`: cellfly's flight (seed 1, 2500 units a second, 1500 over the ground, first person,
`tcl`) with the stall probe on, 60 s of flight, exit. `tools/cs-test/flyjitter.py <run>` projects each step on the flight's
direction, per update at each stall-probe hop (the player's `data.location`, character controller and world camera) and per
Present (the drawn camera eye, native), and counts backward steps, repeats ("still") and unevenness.

Before the fix (stage flyjitter at bf235fc7ab):

| Run | location per update | world camera per update | drawn eye per Present |
|---|---|---|---|
| d3d11 (`fj-d11`) | 31.4 units a step, 0 back, 0 still | 0 back | 0 back |
| native-vulkan (`fj-nvk`) | 84% of updates still, 250 units every ~6.5 updates | 50% back, worst -216 | 46% back, worst -167 |
| native-d3d12 (`fj-d12`) | 84% still | 52% back, worst -214 | 34% back, worst -164 |

The per-update table of `fj-nvk` shows it plainly: the location jumps 250 units (2500 x the 0.1 s dt cap) on one update in
six or seven and stands still between. On the update of each jump the world camera steps back about 130 units, then +345,
+40, +7, then -4 a few times as it settles on the new location: the engine's first-person camera reacting to a 250-unit
teleport. The drawn eye follows the game camera (its blend only interpolates between captures), so the native presentation
adds nothing: the jitter is in the game half's input.

## Cause

The fly step ran as a game-thread task (`GameThread::Post`), which runs in MainTick's idle callbacks. Those are skipped at
a tick where the simulation lane's overlapped tail still runs beside the main thread, and forced (the tail joined) only after
`kIdleStarvedMs` = 100 ms. During the flight every pass has a tail beside it (native only: d3d11 and guest join the lane step
inside the pass), so the step ran at about 10 Hz (the `fj-nvk` lane line: 562 joins "for idle callbacks" in the run). Each
step then moved the player by the capped 0.1 s: a 250-unit teleport every ~110 ms, which the engine's camera answers with the
back-and-forth above. d3d11 runs every idle callback every pass, so its flight stepped once an update and was smooth.

Not a product defect: in play the engine moves the player itself, every pass; nothing the user drives goes through the
game-thread queue per frame.

## Fix

The flight steps in `PlayerCharacter::Update` (vtable slot 0xAD, from Main::UpdatePlayer), hooked by
`Testing::InstallCommandHooks` in test runs only (not VR; `fly` refuses to start without the hook). That is the player phase
of every pass: decoupled, the lane runs it with the physics front open (`Physics::FrontBegin`), so the step proper never runs
beside it, and the engine moves the player's character controller there itself, so `SetPosition(..., true)` is safe. The step
uses the update's game seconds (the call's delta) instead of a steady-clock dt with a 0.1 s cap, so the flight moves like
engine movement. The step task, its `posted` flag and `TickCommands`' post are gone. Cell-load stress is unchanged: the same
points and speed. The old flight lost distance to the cap (11,475 units in its first 5 s against 12,542 now), so it
now keeps its 2500 units a second.

## Evidence after the fix (stage flyjitter, the fix)

| Run | location per update | world camera per update | drawn eye per Present |
|---|---|---|---|
| native-vulkan (`fj-nvk-fix2`) | 42.5 units a step, 0 back, 0 still | 0 back, uneven 0.30 | 1602 Presents: 0 back, 2.7% still, uneven 0.32 |
| native-d3d12 (`fj-d12-fix`) | 42.5 units a step, 0 back, 0 still | 0 back | 0 back, 0 still |

Speeds read 2518 units a second at the game half and 2496-2505 at the drawn eye. The world camera now moves exactly with the
location (42.5 units an update, worst step +12.5). Run folders: `C:\Modding\CS-AB\runs\1210-13*-flyjitter-*`.

## Decisions (user away)

- Fixed in the harness, not in the game-thread queue: the idle callbacks' cadence beside the tail is the lane's design (engine
  writes off the overlapped tail), and a per-pass hook in the player phase is where the engine moves the player itself.
- The hook is a test-run hook (installed only when a test configuration was read), like the stall probe's look hooks.
- Guest was not run: it joins the lane step inside the pass like d3d11 (`[Lane] tail: not native`), so its idle callbacks ran
  every pass already.

## Left

- `move` (MovePlayer), `turn` and the route's steering still go through the game-thread queue, so in native they too step at
  ~10 Hz while the tail overlaps. `move` over several frames jitters the same way; `route` steers the engine's own movement, so
  only its heading updates are coarse. Move them into the player update hook if a config needs them smooth in native.
- The engine's first-person camera overshoots and settles back after a large teleport (any SetPosition jump): engine
  behaviour, seen only with jumps of hundreds of units.
- The lab's native render rate in these runs was GPU-bound and varied with the other slot's game (Streamline "Exceeded VRAM"
  warnings, Pacing waits of 85-370 ms in both the before and after runs); it does not bear on the step measurements.
