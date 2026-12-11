# Fade pop: new listings drawn opaque for one render (lead fadepop, 2026-12-11)

Branch `fix/fade-pop` from 9a8dbebf85 (decisions up to 527). Notes on the flight segments, the fade pop and the other flickers
FlickerScope found on the cellfly flight (`plans/flickerscope.md`).

## Flight segments

The cellfly flight is 270 s; a full run takes about 6 minutes with the load. `fly` now takes `:from=`, `:for=`, `:settle=` and
`:start=` (commit `feat(cs-test): replay a segment of a flight`), and cs-test's `[fly]` table sets them from the command line
(`--set fly.segment=N`, 20 s a segment by default). The camera warps to the planned path's point at the segment's flight time,
waits for land and 10 s more, and flies the segment; the scope starts with the flight (signal 2). `python -m cstest.flightpath
<run> [--events]` maps a run's events to flight time and segment by each frame's eye, so a crop from a full flight names the
segment to replay. A 20 s segment runs in about 90 s.

Decisions:

- Flight time is the distance along the planned path over the speed (what the fly command already counts), not wall time, so a
  segment and the full flight agree whatever the frame rate. A leg the border region cuts short shifts the later times of that run.
- The settle waits for the player's cell to be attached with land, then a fixed time. There is no engine-wide "streaming idle"
  signal to wait for; the first seconds of a segment still stream more than the full flight did at the same place (segment 2:
  82 events against 51 and 71 in the two full runs), so compare segment runs with segment runs.
- Runs went through the main checkout's `cs_test.py` (the lab helper lives there) with scratch copies of the configs whose fly
  arg carries the options, since the main checkout's `config.py` has no `[fly]` table until this branch merges.

## The fade pop

**What.** On a flight, a tree, rock or building entering by distance is drawn opaque for one render, then faint, fading in
from 0. FlickerScope's crops show the held frame opaque and the frames after it near clear.

**Cause.** On the first render of a new listing FadeStateCS has not stepped its generation, so the builds read its seed (the
node's bytes at the frame's start) or its row (the mirror's). A node no fade update has reached holds its constructor's fade, 1,
without kFadeFlagFadedIn. The engine runs OnVisible before such a node's first draw: the root is long unseen, so it snaps to 1 if
its fade value is above the fade-in threshold and to 0 otherwise, then fades in as the camera comes closer. Objects listed just
past their fade-in distance therefore drew at 1 for one render and at 0 the next.

**Fix** (`fix(dclf): hide new fade roots until stepped`). A seed or row fade of 1 with neither the faded-in nor the settled
flag reads as 0, in BuildDrawsCS's `SeedState` (with StampFrustum hiding the listing's draws), `DCLFAlphaFadeFrom` and
VisibilityEventsCS's `TrackFade`. The row's flags are the mirror's: `NodeRecord::fadeFlags` is taken and copied with
`currentFade`; OnVisible pushes an update when only the bits change (a snap in from the constructor's 1 changes no value), and
the fade reset event, which comes before the engine's store of bit 14, records the bit the store leaves. Settled nodes are drawn
at 1 by the engine with no update, so the settled flag keeps them drawn.

Decisions:

- Hide rather than predict the snap. The snap's test is FadeValue against the fade-in threshold with the frame's LOD divisors and
  the root's near and far distances; StampFrustum's distance test (`kObjectFadeTest`) is the fade-out cull distance, a different
  threshold. Porting FadeValue into BuildDraws would duplicate FadeStateCS; the snapped-in objects that are now one render late
  appear where nothing was drawn before, so the cost is a late appearance, not a flicker.
- An earlier version hid every unstepped listing whatever its flags. It dropped relisted roots for one render (StockadePike01)
  and was replaced by the flag test.
- The fade track counts a listing's first stepped fade after a seed read as 0 as the fade's start, not a jump. A "listing popped"
  kind was tried and removed: in the baseline it never saw the pop (the track does not sample the render it happens on) and its
  only hits were clouds snapping out at a weather change.

**Results** (native Vulkan, 20 s segments; "pops" are hold-1 local events whose held frame differs and whose after frame
returns toward the before frame, classified from the crops).

| run | events | pops | fade track |
|---|---|---|---|
| segment 2, base (`1211-025707-...-fp-seg2-base1`) | 82 | 20 | 0 dropped, 1431 snapped in |
| segment 2, fix (`1211-032629-...-fp-seg2-fix5`) | 29 | 0 | 83 dropped, 1452 snapped in |
| segment 6, base (`1211-032409-...-fp-seg6-base`) | 126 | 15 | 0 dropped, 1093 snapped in |
| segment 6, fix (`1211-032634-...-fp-seg6-fix5`) | 90 | 11 | 127 dropped, 1093 snapped in |
| segment 2, fix, native D3D12 (`1211-033002-...-fix5-d12`) | 44 | 5 | 53 dropped, 1436 snapped in |
| segment 2, fix, guest (`1211-033007-...-fix5-guest`) | 1 | 0 | 0 dropped, 24 snapped in |

Segment 6's remaining pops are mostly branches and trunks passing within a frame of the camera (physical), one rock drawn
without its snow for one render and one shadow pattern on snow (open defects). "Snapped in" did not drop: it counts every
LongUnseen snap of a stepped fade, which the fix does not change; the pop was never counted there.

**Object dropped.** About 80 to 130 a segment in native Vulkan and D3D12, nearly all at one frame each run, rocks of one cell
relisted under new root slots with "listing seen 1 frames ago". Their nodes hold 1 without the faded-in flag, so the rule hides
them for one render. None showed in the FlickerScope events at those frames (the nearest events are wind-blown foliage). Likely
nodes covered by an outer root before, whose own bytes nothing stepped. Open defect, not chased further.

## Full flight

`native-vulkan+flickerscope-cellfly` on the fix (`1211-033609-...-fp-cellfly`) against fs-cellfly-c and -d (decision 527's
build, `1211-014433`, `1211-014941`):

| run | events | pops | fade track |
|---|---|---|---|
| fs-cellfly-c | 1025 | 145 | 5 jumps, 17338 snapped in |
| fs-cellfly-d | 1130 | 167 | 2 jumps, 17241 snapped in |
| fix | 734 (65 near the camera) | 65 | 31 dropped, 16647 snapped in |

Fewer pops in every 20 s segment. The flight drops far fewer objects than a segment replay (31 against about 100): the drops come
mostly from the warp's mass relisting. The remaining pops: branches and trunks within a frame of the camera that the near label
misses (more than 600 units from the eye on the held frame, or a minority of the cells), a shadow pattern on snow for one render
(several), a rock or snow surface shaded differently for one render, and one rock drawn flat white around a detailed held frame.

## Remaining flickers

Not attributed; recorded in the open defects with the run and events.

- One-render shadow patterns on snow: segment 6 `eda2f26d9df5f382`, and several on the full flight. The near-trunk lighter or
  darker flips seen before the fix on segment 2 are gone with it.
- A rock drawn tan, without its snow, for one render while it stays in place: segment 6 `fe6e68c2c4e2d45d`, on the first render
  of a snapshot.
- The grey triangle, the dark rectangle on a cliff and the particle-like blob from the brief's list did not show again in the
  segments replayed here.

The hold frame of these falls on first and repeated renders of a snapshot alike, and the fade track sees nothing at them.

## FlickerScope near label

Detect.cs.hlsl marks a cell whose held frame has geometry within 600 units of the eye that is gone in the frame after (or more
than twice as far); an event whose cells are mostly near carries `near_hold`. The label does not gate.

| config | before (527's build) | after (the fix) |
|---|---|---|
| static | recall 0.968, 0 false (`fs-static7`) | recall 0.933, 0 false, 0 near (`fp-static`, at half the frame rate beside another run) |
| sweep | recall 0.935, 3 false (`fs-sweep8`) | recall 0.924, 3 false, 0 near (`fp-sweep2`) |
| cellfly-inject | recall 0.834, 874 false (`fs-flyinj2`) | recall 0.830, 597 false, 47 near (`fp-flyinj`) |

All 47 near events of the injected flight are false events; none matched an injection. The drop in false events is the fade
fix: the injected flight's real pops are counted as false. Recall moved within the run-to-run spread of the 8x8 blips.

Decisions:

- The label is a field, not a gate: whether a branch passing the camera is a flicker is a judgement for the reader, and gating
  would hide a real flicker on near geometry.
- Small blips missed while moving were not changed: 37 of 96 never pass the GPU threshold at analysis scale 0.5, and lowering it
  doubled the events before (`plans/flickerscope.md`).

## Follow-up: roots hidden for one render after relisting

After decision 530 the fade track counted about 80 to 130 "object dropped" a segment and 31 on the full flight.

**The guess was wrong.** Logging each dropped object's root before and after showed the same slot and node with a new generation
(a reseed after a placement snap, or a relisting at the same free slot), not an object moving from an outer root to a new one.
Logging the listing's first track word showed the hidden render read the seed at fade 0; the next render, FadeStateCS's first step,
had 1. The node's last visible frame is stale (the write-back does not store it), so the engine's next OnVisible would jump the
fade to its target, 1, with no step, and draw at 1. Rows and seeds with a fade of 1 and no faded-in flag (decision 530's rule) were
not involved: a log of every such row and seed found none.

**Fix** (`fix(dclf): seed fade roots with their jump`). At the frame start, where the seed copies the node, `FadeState::FirstUpdateSnap`
runs the CPU port of OnVisible on a copy of the node's state with the engine's fade inputs now (`FadeState::FrameNow`), when that
update jumps: the node was last visible more than a frame ago, and it is not a leaf or tree node, whose LOD step stamps the frame
first so its fade steps. The seed carries the resulting fade and faded-in flag. FadeStateCS's first step on that seed gives the
same result. Decision 530's faded-out rule now applies only to a row read without a seed.

Decisions:

- Carrying the previous listing's state was not needed: the slot and node were the same, and the node's own bytes plus the engine's
  update give the right fade.
- The jump applies at "last visible more than a frame ago", the engine's own test. A version gated on the 20-frame long-unseen test
  left the drops (17, 50 and 237 on segment 2, 6 and the flight). A version that also jumped leaf and tree nodes removed every drop
  but turned their fade-ins into jumps ("faded in" 846 to 63 on segment 2), where the engine steps them.
- The frame start's fade counter matches the ticket's that FadeStateCS uses (logged side by side), so the CPU and GPU tests agree.

**Results** (native Vulkan, after the merge into `feat/render-camera`)

| run | dropped | snapped in | faded in | events | pops |
|---|---|---|---|---|---|
| segment 2, decision 530 (`fp-seg2-diag2`) | 101 | 1463 | 865 | 41 | 4 |
| segment 2, fix (`fp-seg2-ov`) | 0 | 22 | 846 | 32 | 5 |
| segment 6, decision 530 (`fp-seg6-diag`) | 60 | 1073 | 759 | 95 | 10 |
| segment 6, fix (`fp-seg6-ov`) | 57 | 6 | 752 | 80 | 5 |
| full flight, decision 530 (`fp-cellfly`, before the merge) | 31 | 16647 | 12933 | 734 | 65 |
| full flight, fix (`fp-cellfly-ov`) | 17 | 73 | 11506 | 834 | 106 |
| segment 2, native D3D12, decision 530 (`fp-seg2-fix5-d12`, before the merge) | 53 | 1436 | 836 | 44 | 5 |
| segment 2, native D3D12, fix (`fp-seg2-ov-d12`) | 4 | 49 | 830 | 46 | 4 |

"Snapped in" now falls as the brief expected: seeds already carry the snap. The drops left are plants and their scene roots reseeded
while fading in (a fade near 0.02 before, 0 for one render, then 0.027), whose node bytes lag the write-back; at those fades the
render does not show. Pops on the full flight vary run to run (65 to 110 across this branch's runs; fs-cellfly-c/d 145/167), and are
mostly branches near the camera, tree shadows on snow and trunk lighting (open defects).
