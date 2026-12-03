# animvis: animated references' live bounds in S7

Branch `fix/animated-visibility-bounds`, from org_integration c3b6b608c. Defect entry: "Not a defect: animated references' live
bounds in native's S7" under "Accepted differences" in [dclf-open-defects.md](../dclf-open-defects.md).

## Question

crowdshadow (decision 377) found native's actor pre-cull (S6) read NPC fade-node bounds live while the simulation lane rebuilt
them: 5,985 of 6,246 verdict changes came with radius 0. S7 (`DecideAnimatedVisibility`, `src/Snapshot/SideEffects.cpp`) tests
the animated roots DCLF has no verdict for (about 320 of 1,120 an update in Riverwood) by their live `worldBound` the same way.
A torn read there would hold an animated object at the hidden animation rate for one update.

## Measurement

A temporary trace (removed, never committed) kept each S7 root's last verdict and bound and counted, per stats window: reads,
reads at radius 0, reads whose bound jumped (radius changed more than 5%, or the centre moved more than a quarter of the radius,
since the previous update), verdict changes, changes with a zero or jumped bound, and one-update flips (a change straight after a
change). Native Vulkan, defaults.

| run | reads | radius 0 | jumped | verdict changes | with zero / jumped | one-update flips |
| --- | --- | --- | --- | --- | --- | --- |
| `1203-105104` native-vulkan+river-flicker (water wheel, still camera) | 1,022,472 | 0 | 17 | 1,603 | 0 / 0 | 62 |
| `1203-105504` native-vulkan+lane-tour (Whiterun, Dragonsreach, first person) | 698,449 | 0 | 52 | 1,242 | 0 / 0 | 37 |

In the river run the changes all fall in the windows with the load and setpos/setangle steps (1,361) and the scripted 90 degree
turn (242); the still windows have none. The tour's 35 one-update flips are one update in which 35 roots left and came back, at a
camera switch; their bounds did not change. Both runs passed (river bursts 4.5 and 1.9, no flickering tiles).

## Conclusion

Not a defect: the animated roots S7 tests are never read at radius 0, and the few jumped bounds never change a verdict. Why they differ
from an NPC's fade node (whose bound read zero mid-update) was not traced. No code change. If an S7 verdict ever needs the published bound, the
object family's index (key to geometries) and records (bound at `transform + 24`) give it, as S6 uses the actor family.

## Proposed decision line

animvis: S7 (native's animated-reference visibility) reads live root bounds like S6 did before 377, but measured it is not torn:
river and Whiterun tour traces, 1.7M reads, 0 at radius 0, 2,845 verdict changes, none with a zero or jumped bound (changes only
at loads, turns and camera switches). No change; noted under Accepted differences.
