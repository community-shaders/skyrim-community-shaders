# groundhold: why the player sank between lane steps

Leads `groundhold` and `groundhold2`, branch `fix/ground-hold` (org_integration d3ff70990), stage `groundhold`. /O2 build
(`build/Opt`), RTX 5080, AE 1.6.1170, runs with `CS_TEST_BACKGROUND=1`. Follows [shake.md](shake.md), whose ground hold this
replaces.

## 1. Cause

**The decoupled lane cleared the player's foot IK flag between the player's animation and its next movement.**

- The foot IK raycast DB (`BGSFootIkRaycastInterfaceDB`, pointer SE 514961 / AE 401101) keeps one entry per actor. Its byte at
  +0x30 says "foot IK holds the height". The foot IK's ground raycasts set it during the actor's animation update (stack:
  AE 0x140543447 < ... < hkbFootIk < `PlayerCharacter::UpdateAnimation`).
- Two readers decide the player's height with it:
  - the movement's `bhkCharacterMoveFinishEvent` handler (SE 0x140731a50 / AE 0x1407c8ca0): flag set, it keeps the location's z
    and takes only x and y from the controller; flag clear, it takes the controller's z;
  - the 3D update's root motion (SE 0x1407314a0 / AE 0x1407c8560, the call the hold hooked): flag set, it adds the animation's
    motion; flag clear, it eases the location toward the controller.
- The Player animation job (SE 38099 / AE 39055) clears every entry's flag (SE 0x1404e83d0 / AE 0x140542e40) and then runs the
  player's animation. So in the engine's order the player's movement and 3D update always read the flag its last animation set.
  Standing, that flag is set every update, and the location rests where foot IK puts it (lockstep: about 0.4 units below the
  controller's feet, moving about 0.001 a frame).
- Decoupled, the player's animation runs on the main thread every pass, but the clear stayed in the lane's job (rw-b5: "the reset
  is global, kept on the lane"). On a lane pass the clear runs after the player's animation. The next pass's movement then reads a
  clear flag and snaps the location's z up to the controller (+0.15 to +0.2). On the passes after, the flag is set again, and the
  root motion carries the location back down toward the foot IK rest height (about -0.025 a pass at 450-650 passes a second).
  That is the saw: up once a lane step (60/s), down on every main-only pass.
- The character controller does not drift. Standing, it stays at the same height on every pass. Its move notify runs on every pass
  too (measured with a hook on the dispatch call, AE 0x140ed2319). Only the handler's choice of z changes.
- Running is a different case: the flag is clear and the location equals the controller on every pass. The running saw (3.9-4.4)
  is the route's ground. Lockstep shows the same (3.9).

## 2. Fix

`Simulation/Lane.cpp`, namespace `FootIk`:

- `PlayerMovementAndAnimation` clears the player's flag right before the player's main-thread animation, as the job does before
  it.
- `FootIk::Clear` hooks the job's clear call (SE 38099 / AE 39055 +0xB). On decoupled passes it runs the clear and then puts the
  player's flag back, so the lane's clear no longer reaches the player. In lockstep it passes through.
- The ground hold is removed: `PlayerRootMotion`, its stats in `[Lane] totals`, `CS_SIM_LANE_GROUND` (`cs.sim_lane_ground`) in
  `SwitchRegistry.cpp` and `switches.json`.

## 3. Evidence (`tools/cs-test/shake.py`, saw in units)

| Run | Mode | stand location | stand camera | stand drawn camera |
|---|---|---|---|---|
| gh2-off (hold off, before the fix) | native Vulkan | 0.655, up 18.7/s down 22.5/s | 0.673 | 0.672 |
| gh2-fix | native Vulkan | 0.013, no jumps | 0.013 | 0.014 |
| gh2-fix-gu | guest (131 passes/s, 2,800 of 5,308 main-only) | 0.000, no jumps | 0.000 | 0.000 |

shake.md measured guest with the hold off at 0.21-0.35. The run and fast parts do not change: running follows the controller in
every build, and the run saw is the same in lockstep (gh2-ls, 3.9).

Diagnostics (removed before the commit): a hardware write watch on `data.location.z` with seven callers per write, a second one
on the player's foot IK flag, and hooks on the controller update call (AE 0x1406771a8) and the move notify's dispatch. They showed
the order in section 1 in the gh2-off2 to gh2-off7 runs and the lockstep run gh2-ls.

## 4. Left

- Nothing for this defect. The clear of the other actors' flags still runs on the lane step, before their animations, as before.
- `tools/cs-test/configs/ground-run.toml` stays: stand, run and fast parts with bursts, uncapped, for `shake.py`.
