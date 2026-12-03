# presrot: game-driven rotation blend, and the lane-20 third-turn spike

Lead notes. Branch `feat/presentation-rotation`, from org_integration 205c90870 (phases 0-2 merged). Plan:
`presentation-interpolation.md`; phase 2's notes: `presclock.md`.

## 1. Game-driven rotation blends (user call 2026-12-02, amends decision 1)

The camera's rotation in each published pass is split into the part the look input supplied and the game's remainder. Only the
remainder blends on the main clock, one pass late; late look then adds the input that came after the snapshot, as before.

- **Split (game thread, `LateLook::Capture`).** The heading change since the previous capture, less the consumed counts between
  their latches times the previous capture's yaw gain (the residual monitor's prediction), is the game's part. It is summed into
  `LookCamera::gameYaw` over a run of captures (`gameYawRun`, `gameYawStep`, `gameYawPrevious`). A run ends when the camera stops
  following look input (any lock, a first/third or free-rotation change) or when one capture's game-driven turn is over
  `kMaxGameYawBlend` (0.2 rad): that turn is drawn at once. The gains are now taken whenever the camera follows look input, so the
  split also works with Late Look off (`block.lock` is still Off then, and nothing else reads the gains).
- **Blend (render thread, `FrameCamera::Place`).** Each held camera sample carries its game yaw (the newest from its snapshot's
  block, its previous sample as the newest's less the step when `gameYawPrevious` names it). With the pair and the newest in one
  run, the newest rotation turns back about world up by `newest - lerp(a, b, alpha)`. That happens before third person places the
  eye, so the orbit follows the blended heading. Pitch is not split (a pitch limit would read as game-driven pitch); locked states
  keep their slerp.
- **Portal walk.** `LateLook::GuardAngle` returns at least `kMaxGameYawBlend` while the blend runs, also with Late Look off.
- Nothing changes with `CS_MOTION_INTERP=0` (the clock is inactive, `Place` returns early) or outside native.

## 2. camfix-turn+cap30 third-turn spike at lane 20

**Cause: late look's latch in third person after a simulation lane main-only pass. Not the input thread, not the blend.**

- Every lane-20 run, before and after the input thread, logs late look's residual at mean 0.60, max 0.90 deg, window 67%, and
  late look **turns itself off** by the residual monitor (presclock-oi c1a963629 runs oi-ct/oi-ct2, presclock m2ct/m2ctoff/ct3*,
  and the pre-input-thread stage dir2 0a3f02f74, run 1202-233602 pr-b1: third-turn 22.1, the same residual and auto-disable).
  At lane 60 the residual is 0.000.
- A per-capture trace (temporary) at cap 30, lane 20: passes run lane, lane, main-only. In third person the captured yaw changes
  by 0.9, 0.0, 1.8 deg (one poll is 0.9) on the main-only pass, the next and the one after: the main-only pass's poll reaches
  the chased camera one update late, two polls at once. In first person it changes 0.9 every update. The heading latch assumed
  one poll an update in both, so 2 of 3 third-person updates were off by a poll: late look over-turned on the last render before
  the next snapshot and snapped back (burst frame 26, renders_of_snapshot 5, a whole-view yaw flick).
- Fix: `UpdateChain` keeps `headingThird`, the counts through the last update that was not a main-only pass; late look uses it for
  third person's heading. No change without main-only passes (lane at or above the update rate, lockstep).

Third-turn spike and residual, camfix-turn+camfix+cap30, `cs.sim_lane_rate=20` (stage presrot):

| Run | interp | third-turn spike / tiles | residual mean / max | late look |
|---|---|---|---|---|
| before (9 runs, 4 builds incl. dir2) | on/off | 9.3-67.9 / 2-975 | 0.60 / 0.90 | turned off |
| 1203 tr3off, tr6off | off | 8.3 / 0, 8.1 / 1 | 0.020 / 7.3, 0.003 / 0.99 | on |
| 1203 tr3on, tr4on, tr5on | on | 6.0 / 0, 5.3 / 0, 8.2 / 1 | 0.000 / 0.001 (tr5on 0.028 / 12.1) | on |

Lane 60 cap 30 (ct60): third-turn 12.6 / 0 tiles, residual 0.000. camfix-device: residual 0.000 over 1009 updates; its bursts
read 14-28 with interp on and off alike (cdev, cdev2, cdevoff), as the input thread's own run did (17.4, 56 tiles).

Left: tr5on's first-turn burst (40, 457 tiles) is a one-frame pitch-like shift during a stretch where renders ran at 60/s (2 per
snapshot) and late look hit its 10 degree clamp once (a stall). First-turn spikes of that kind were seen before this work too
(presclock ctoff 1202-223520: 33.8, 576 tiles at lane 60). Not chased.

## Score (interp-walk + smooth.py), stage presrot, on/off back to back

| Run | Rates | cam d2 (smooth.py) | cam d2 without camera cuts / p99 | drawn yaw d2 (mrad) |
|---|---|---|---|---|
| presclock 1202-230331 on | cap 30, lane 20, uncapped | 9.93 | 1.54 / 7.11 | 15.3 |
| presclock 1202-230437 off | same | 11.68 | 6.90 / 21.9 | 15.3 |
| presrot 1203-002432 on | same | 9.71 | **0.84 / 1.62** | **5.4** |
| presrot 1203-002539 off | same | 11.90 | 6.91 / 21.2 | 15.0 |
| presrot 1203-002053 on | defaults | 0.41 | 0.41 / 1.52 | 0.37 |
| presrot 1203-002306 off | defaults | 5.39 | 5.39 / 11.6 | 0.60 |

smooth.py's cam d2 at lane 20 stays near 10 because 88% of its square sum is 8 renders where the game's camera heading jumps
2-4 rad in one update (the route re-aiming the player after the bandit pushes it; the same 8 events in every lane-20 run, on and
off, presclock's too). Those are camera cuts and are drawn at once by design. Leaving out renders next to a yaw step over
0.3 rad or a 60-unit move (`d2b.py` in the session scratchpad), the camera's d2 at cap 30 drops from 1.54 to 0.84 (p99 7.1 to
1.6), near the defaults' 0.41. Defaults are unchanged. smooth.py could exclude cuts the same way; left to the tooling owner.

## Clock resets at lane 20 (main's question)

interp-walk at cap 30, lane 20 logs 5 clock resets against 1 at defaults. The 4 extra are CameraCut events (HistoryBreak), not
spurious: the route driver gets stuck on the bandit three times near the route's end ("route: stuck ..., stepping right") and turns
the player 90 degrees with `SetHeading` for a second, then back. The camera's heading jumps 2-4 rad in one update (the cut), and
the chased camera catches up by another 0.34 rad over the next update or two (drawn at once: over the blend's 0.2 rad limit).
Blending a 90 degree scripted turn would be wrong, so the clock is left as it is. `smooth.py` now splits its series at a drawn
heading step over 0.3 rad (`CUT_YAW`) and prints the count, so these test-made cuts no longer dominate the score (12 cuts, the same
in every lane-20 run, on and off, presclock's too).

## Final score after merging org_integration ba05f62bc (phase 3), smooth.py with cut splits

| Run | Rates | cam d2 | player d2 | npc d2 | player-cam d2 / saw | npc-cam d2 / saw |
|---|---|---|---|---|---|---|
| 1203-003357 m-iw-def-on | defaults | 0.42 | 0.51 | 1.03 | 0.36 / 13.4 | 1.07 / 10.4 |
| 1203-003449 m-iw-def-off | defaults | 5.26 | 5.55 | 5.25 | 1.83 / 11.7 | 4.35 / 7.9 |
| 1203-003541 m-iw-l20-on | cap 30, lane 20, uncapped | **0.84** | 0.38 | 0.36 | **0.86** / 12.8 | 0.91 / 7.9 |
| 1203-003647 m-iw-l20-off | same | 6.95 | 7.24 | 8.00 | 3.17 / 15.3 | 7.97 / 14.0 |

Rescored with cut splits, the pre-merge lane-20 runs read cam d2 1.54 (presclock, position blend only), 0.84 (presrot) and 6.9
(off). Same build: camfix-turn+cap30 at lane 20 (m-ct) third-turn 4.3 / 0 tiles, residual 0.000 / 0.001 over 362 updates;
native-vulkan, guest and d3d11 quick passed.

## Runs

All native-vulkan, stage presrot unless named, C:/Modding/CS-AB/runs.

| Run | Result |
|---|---|
| 1202-233602 dir2 pr-b1 (pre-input-thread base) | camfix-turn lane 20: third-turn 22.1, residual 0.598/0.900, late look turned off |
| 1202-235152 tr1, 235454 tr2off (traced) | the 0.9/0.0/1.8 pattern above; tr2off was a wrong first fix (movement-agent flag; the agent runs on main-only passes) |
| 1203 tr3off, tr3on, tr4on, tr5on, tr6off, ct60 | table above, all passed |
| 1203 cdev, cdev2, cdevoff | camfix-device passed, residual 0.000 |
| 1203 ll, llp-on, llp-off | latency-look passed; see the report for latency |
| 1203 iw-* | score table |

## Proposed decision line

Game-driven camera rotation blends (amends 369's "rotation immediate"): late look's capture splits each pass's heading change into
the consumed look counts times the gain and the game's remainder, summed per run (a run breaks on any lock or mode change or a
game turn over 0.2 rad, drawn at once); the render side turns the newest rotation back by the remainder it holds beyond the blended
pair before placing the eye, then late look adds the newer input; pitch is not split. Late look's third-person heading latch skips
simulation lane main-only passes (the chased camera shows their poll one update late), which fixes the lane-20 auto-disable and the
camfix-turn third-turn spike.
