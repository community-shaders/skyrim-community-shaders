# shake: the vertical camera shake in NPC-heavy tests

Lead `shake`, branch `fix/camera-shake` (org_integration 27bdb6888), stage `shake`. /O2 build (`build/Opt`), RTX 5080, runs with
`CS_TEST_BACKGROUND=1`.

## 1. Cause

**The decoupled simulation lane lets the standing player's location sink between lane steps.** It is CS's, not the engine's.

- After a Havok step, the player's movement update sets `data.location` from the character controller. Then the 3D update's first
  call (SE 39446 / AE 40522 +0x21, AE 0x1407c8560) moves the location on by the animation's motion. Standing on the ground, that motion
  points slightly down, about 25 units a second. In the engine's own order the next step and movement update put the location back
  every frame, so the offset never grows past one frame.
- Decoupled, the lane steps at 60 Hz while the main iteration runs every pass. A standing player's controller does not move on
  main-only passes, so nothing puts the location back: it sinks on every main-only pass and jumps back up after the next lane step.
  The camera is built from the 3D root, so it follows: a 60 Hz sawtooth of 0.3-0.6 units.
- In the stall probe's trace: on main-only passes the location drops inside the player's 3D update (between `group_out` and
  `player_moved`), and on the lane pass it jumps back inside the movement update (between `agent_out` and `delta_in`). The
  controller's position stays fixed the whole time.
- It shows only where passes outrun the lane: uncapped runs (`crowd-anim` sets `Update Rate Cap` 0 and `game.uncapped`). That is why it
  looked tied to NPC-heavy tests. The NPCs do not cause it. `n0` shakes as much as `n80`, and lockstep never shakes. At the default
  update cap of 60, every pass is a lane pass and nothing sinks.
- Walking does not show it: the controller moves on every pass, and the location follows it exactly (probe, `judder-walk` uncapped).

## 2. Fix

`Simulation/Lane.cpp`, `PlayerRootMotion`: a call hook at SE 39446 / AE 40522 +0x21. On a decoupled pass, when the player's
controller is on the ground (state `kOnGround`, not `kNoSim`, support normal z at least 0.7), it puts the location's height back on the
controller's ground plane under the location's new x and y. That is where the next step puts it. It does nothing in lockstep, and it
leaves gaps over 4 units to the engine (teleports, steps not taken yet). `CS_SIM_LANE_GROUND=0` (`cs.sim_lane_ground`) turns it off. The
`[Lane] totals` exit line reports how many passes it held, how many it skipped, and the mean and largest lift.

Tools: `tools/cs-test/shake.py <run>` gives the vertical shake per segment, for captures and drawn frames. "saw" is the 1st-99th
percentile spread of height around a 100 ms straight-line fit. The `shake-crowd` config is crowd-anim with short segments, so that
the probe's hop ring (about 40 s at 600 updates a second) holds n0, n40 and n80.

## 3. Results (`shake.py`, camera saw in units, drawn camera in parentheses)

| Run | Mode | n0 | n40 | n80 |
|---|---|---|---|---|
| nv-off | native Vulkan, hold off | 0.33 (0.35) | 0.33 (0.37) | 0.32 (0.33) |
| nv-on | native Vulkan | 0.004 (0.004) | 0.000 (0.000) | 0.000 (0.000) |
| gu-off | guest, hold off | 0.26 | 0.35 | 0.21 |
| gu-on | guest | 0.000 | 0.000 | 0.000 |
| dx-off | d3d11, hold off (120-164 passes/s, so it is decoupled too) | 0.28 | 0.39 | 0.43 |
| dx-on | d3d11 | 0.000 | 0.000 | 0.000 |
| earlier lockstep run (snapact `nvls-off`) | native Vulkan, `CS_SIM_LANE=lockstep` | 0.010 | - | - |

- With the hold off, the camera jumps up at about 60/s (one per lane step), which is the lane's rate. With it on, there are none.
  - The jumps show in drawn frames too: about 45 a second in native, where the render thread draws about 130 snapshots a second.
- The hold's lift per pass: mean +0.04 (native) and -0.08 (guest, d3d11) units, largest 0.3-1.0. 1-35 passes per run were skipped (off the ground).
- Walking uncapped (`judder-walk`, native Vulkan, update cap 0): position residuals are the same with the hold on and off (location z
  median 0.080 / p99 1.47), and the controller moves every pass.
  - The bursts' frame-change metric fell, but that compares one run each: walk2 spike 6.31 → 0.67 and change 0.88 → 0.23; walk3 6.38
    → 0.64 and 0.92 → 0.23. The positions alone don't explain the drop, so treat it as a hint, not evidence.

## 4. lane-combat (not this cause)

`lane-combat` runs at 60 passes a second in native, so it has no main-only passes, and the location stays smooth (saw 0.05). The
camera jitters about 1 unit in x, y and z for about a second during the fight (16-17 s in `lc-on`). The body stays smooth then too:
the player is hit and pushed among the bandits, and is even lifted onto them (the controller rises 14 units in `lc-dx`). The
jitter is the same with the hold on (0.373) and off (0.376), and d3d11 shows it too (`lc-dx`, camera saw 0.75 against location 0.25).
So it is the engine's camera during hits and pushes, which CS leaves alone (decision 8). Not changed.

## 5. Runs (`C:\Modding\CS-AB\runs\1201-2*-shake-*`)

`nv-on` (crowd-anim; its long n0 filled the hop ring before n40), `shake-crowd` `nv-on`, `nv-off`, `gu-on`, `gu-off`, `dx-off`,
`dx-on`; `lane-combat` `lc-on`, `lc-off` (native, probe), `lc-dx` (d3d11, probe); `judder-walk` uncapped `walk-on`, `walk-off`;
`quick` in native Vulkan, native D3D12, guest and d3d11 (label `q`): all passed. Shots matched their references (correlation
0.96-0.97, no wrong tiles); d3d11 has no reference and its shot looks normal. One `nv-on` run shared the CPUs with a build: its
positions are not affected.

Lane.cpp and SwitchRegistry.cpp build as their own objects in this tree (not in a unity file), so they compiled on their own.

## 6. Decisions (by the agent, to confirm)

- S-1. The hold is in CS's lane, on by default in every mode where the lane is decoupled. The sinking comes from CS running more
  main passes than lane steps, so CS undoes it. It projects onto the ground plane instead of dropping the animation's motion, so that
  walking on slopes stays as the step will make it.
- S-2. lane-combat's camera jitter during hits is left to the engine (decision 8).

Proposed decision-log line: "**The vertical camera shake in uncapped runs was the decoupled lane** (shake.md). Between lane steps, a
standing player's location sank by the animation's motion (about 25 units a second), which the next step undid: a 60 Hz sawtooth of
0.3-0.6 units that the camera followed, in native, guest and d3d11 whenever passes outran the lane. It was not caused by the NPCs. On
decoupled passes CS now holds the player's height on the controller's ground plane (`CS_SIM_LANE_GROUND`, default on): saw
0.33 → 0.00 units. lane-combat's jitter during hits is the engine's camera."
