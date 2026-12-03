# crowdshadow: NPC self-shadowing flicker in the many-NPC scene

Branch `fix/crowd-focus-shadow`, from org_integration 9452b9403. Defect entry: "NPC self-shadowing flickers in the many-NPC scene
(focus shadows, 2026-12-02)" in [dclf-open-defects.md](../dclf-open-defects.md).

## Reproduction

New cs-test config `crowd-focus`: crowd-anim's 80 melee bandits around the player (combat AI off, no frame limit, no update cap),
third person in sunlight, 120-frame bursts with Focus Shadows on, off and on again while they animate, then with animation
stopped (`sgtm`). A temporary per-frame trace (removed) logged the focus targets the marks used, the targets, fades and focus
projections the mask used, and the engine's focus candidate list at each capture.

Native Vulkan, defaults, before the fix (run ids under `C:/Modding/CS-AB/runs/`):

| run | bursts | focus target membership changes / one-frame flips |
| --- | --- | --- |
| 1203-031727 cf-nvk2 | all under 3.5 | 30 / 9 in 18,614 frames |
| 1203-032710 cf-nvk3 | on-anim spike 31.6 (15 flickering tiles), on-anim2 30.2 (13); off and still bursts under 0.7 | 138 / 67 in 16,661 |
| 1203-034206 cf-nvk4 | on-anim2 16.3, on-still 18.1 | 42 / 18 in 15,221 |
| 1203-034738 cf-nvk4-noint (`cs.motion_interp=false`) | on-anim 20.2, on-anim2 21.0, on-still 16.6 | 31 / 11 in 16,783 |
| 1203-033552 cf-guest | all under 2.5 | 10 / 1 in 9,022 |

The spike frames show an NPC's back losing its hair's self-shadow for one frame (cf-nvk3 on-anim f12, x 640, y 280). At those
frames the focus target set changed for exactly one frame: one NPC left the four targets and came back the next frame, so for one
frame it took the cascades instead of its focus map. Marks, mask targets, fades and projections always agreed within a frame
(no mismatch in any run), so the focus pipeline itself is consistent; the input list flipped. Presentation interpolation is not
involved: the flicker shows with it off too.

## Cause

The engine's focus target loop (AE 36589, called from Main::Draw's pre-cull step 36561) takes the player and the nearest high
actors (AE 0x14064d3b0 collects them, sorted by squared distance less bound radius squared, clamped to 1) and skips any actor
whose 3D carries kNotVisible (NiAVObject flag bit 20). In native, kNotVisible is CS's (Snapshot/SideEffects.cpp, S6): a CPU
frustum test of each high actor's fade node world bound at the capture. Since the read windows were removed (lockremove), the
simulation lane updates NPC bounds on its job threads while the capture runs, and the live bound read sometimes sees radius 0
mid-update. A zero sphere fails the frustum test, the actor is marked kNotVisible for one update, drops out of the candidate list,
and the focus targets change for a frame (candidates 40 -> 38 at the cf-nvk3 flip; touching actors tie at distance 1, so the
order of the rest shifts too).

Trace over cf-nvk4: 6,246 verdict changes to "not in view", 5,985 of them with a live radius of exactly 0, none "in view" with
radius 0. The same torn reads also put actors in view at the hidden animation rate for an update (ActorRate reads kNotVisible).

## Fix

`Snapshot/SideEffects.cpp` `ActorSphere`: the pre-cull tests, for each actor, the union of the geometry bounds of its newest record
in the simulation publication's actor family (what the render draws), and only falls back to the live root bound for an actor
without a record (observe mode or a new actor); a live radius of 0 keeps the actor's last sphere. The `[Snapshot]` side effects line
reports where the spheres came from. Native only (the side effects are not installed in guest and d3d11).

## Runs after the fix

| run | result |
| --- | --- |
| 1203-035748 cf-fix1 (trace) | bursts under 1.1; 20 membership changes / 3 one-frame flips, all during the spawn (renders 595-975); 20 verdict changes to "not in view" (was 6,246), none at radius 0 |
| 1203-040603 cf-fix2 (trace) | bursts under 1.1; 15 / 3, all during the spawn; 12 verdict changes |
| 1203-041633 cf-final | passed, bursts under 0.8; spheres 138 published, 0 live, 0 held an update |
| 1203-042334 cf-final-noint | passed, bursts under 1.9 |
| 1203-042843 cf-final-guest | passed, bursts under 1.9 (guest has no change) |
| 1203-043257, 1203-043503 | native-vulkan and native-d3d12 quick passed, shots looked at |

`crowd-focus` now checks the bursts (`max_spike = 10`, `max_tiles = 4`): motion alone scores up to 3.5, the defect 16-32.
SideEffects.cpp is built outside the unity batches already (its own object in build.ninja), so the Opt build compiled it alone.

## What is left

- S7 (`DecideAnimatedVisibility`) reads animated references' live root bounds the same way; lane-driven roots could get the same
  torn verdict for an update (a reduced animation rate for an update, no focus effect). Not measured. Same fix shape: the objects
  family's published bounds.
- During a spawn the targets still change every few frames: new actors take a few frames to become scene roots (no marks, no
  focus map until then), and touching actors tie at distance 1, so their order follows the process list. The engine does the
  same in d3d11 and guest. A hysteresis on the target set would hide it; not done.

## Proposed decision line

crowdshadow: NPC focus shadows flickered in the crowd because native's actor pre-cull (S6) read NPC root bounds live while the
simulation lane rebuilt them (radius 0 mid-update), marked actors in view kNotVisible for an update, and the engine's focus loop
skips those, so an NPC switched to the cascades for a frame (crowd-focus bursts 16-32, 18-67 one-frame flips a run). The pre-cull
now tests the union of the geometry bounds of each actor's published record (live bound only without a record, last sphere over a
zero radius): flips only during spawns, bursts under 2, interpolation on and off. New config crowd-focus.
