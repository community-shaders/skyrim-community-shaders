# focusshadow4: the focus shading flicker after menus and loads

Continues [focusshadow3.md](focusshadow3.md). Branch `fix/focus-shadow-flicker`, from `fix/focus-shadow-dclf-marks`.

## Cause

The frames that flickered drew no focus marks. With no marks the stencil reads 0 there, the mask takes the cascades for the
player, and the player's focus shading drops out for that frame (the spike frames are brighter on the belt and fur).

A temporary per-frame log (render frame; the focus board, the shadow capture's focus views, their latches, the marks, the
mask's focus inputs and the recorded mark lanes) over native-vulkan menu-scenes showed every other input the same on the spike
frame. Only the marks changed:

- `1202-152745-...-fs4-diag1`, spike exit-inventory f5 = render 2032: `marks gpu markFrame false marks 0 cullFrame 986`. The
  newest cull frame belonged to the previous view batch set, so the GPU-driven frame's marks were skipped (`frame->set ==
  slot->set`). The focus maps, projections, fades, targets and stencil view were those of every other frame.
- Sets change far more often than menus close: about one frame in 30 in menu-scenes (attaches, the player's equipment, loads).
  The flicker detector only looks at the bursts after menus and loads, so that is where it was seen.
- Allowing the old set's cull frame (`-fs4-fix1`) was not enough: its frame values never wrote the new set's live spheres, where
  a mover (every actor) starts with radius -1, the cull's hidden-row value, so the mark cull kept 0 lanes (render 3828).
- Guest (`-fs4-fix2`, guest+menu-scenes, spike exit-journal f23 = render 3076): the frame values that first write a new set's
  spheres often finish after the depth commit there (167 of 3882 frames had none), so the marks still had no usable frame.

Not the mask side and not cross-thread state: guest showed the same flicker with everything on one thread.

## Fix (DCLF, `Core/Render/Direct`)

- `MarkCullFrame` (Sites.cpp): a GPU-driven frame's marks take the newest cull frame when it is the slot's set's. Otherwise they
  take a frame of their own: the frame values seq that last wrote this set's live spheres (`NoteLiveSpheres` /
  `LiveSpheresSeq`, recorded by FrameValues' `StoreLiveSpheres`), no root words (each lane's LOD partitions as they are).
- With no such seq yet, the frame says `spheresUnknown`, and the mark cull keeps rows with a negative radius for it. The marks
  then also draw a target's rows its ticket hides for that frame; such marks only send pixels to the target's own focus map.
- No waits: the depth commit still takes whatever is published.

## Runs (Opt, stage fs4)

Run ids are `C:/Modding/CS-AB/runs/<id>`. Spikes are the bursts' largest, at the player tile (1000-1040, 920-960) unless said.

| run | config | result |
| --- | --- | --- |
| 1202-152745 fs4-diag1 | native-vulkan+menu-scenes, focus log | failed: spike 24.2 (exit-inventory f5): no marks that frame |
| 1202-153108 fs4-fix1 | same, old set's cull frame allowed | failed: spike 24.6: marks kept 0 lanes (unknown spheres) |
| 1202-1533..-1539 fs4-fix2 | native-vulkan+menu-scenes, native-interior, guest+menu-scenes | native passed; guest passed with spikes 11-16 at the player |
| 1202-155035 fs4-v2 | guest+menu-scenes, final fix | passed: 3.4 / 7.9 / 9.1, none at the player (fs3-b: 26.8) |
| 1202-155541 fs4-v3 | native-vulkan+menu-scenes | passed (fs3-b: 26.9 and 22.0) |
| 1202-155718 fs4-v3 | native-d3d12+menu-scenes | passed |
| 1202-160418 fs4-v3 (and fs4-v2) | native-interior | passed twice; load-save 1.5, load-out 0.96 (fs3-b: 40.8 load-save) |
| 1202-155832 / 155904 / 155950 / 160034 fs4-v3 | quick in d3d11, guest, native-vulkan, native-d3d12 | passed; shots looked at (d3d11's dark from eye adaptation, as before) |
| 1202-160112 / 160149 / 160238 / 160329 fs4-v3 | focus-shadow in the four modes | passed; on/off on the player 2.83 / 3.00 / 2.18 / 2.41 against on/on-again 1.01 / 1.41 / 0.77 / 0.97 |

One native-interior run between the fixes (`1202-154641 fs4-v`, the first fix alone) failed on a load-out spike of 20.5 at
200-240, 1000-1040: a post's shadow on the rocks missing for two frames, not the player. Earlier runs had 8-13 there
(`1129-013612-rel-camfix`, fs4-fix2); the two runs on the final build show 0.96 and under 1. Not chased.

Changed .cpp files (Sites.cpp, Cull.cpp, FrameValues.cpp) compile on their own (cl with the build's flags and PCH). No shader
changed.

## Cost

native-vulkan+crowd-anim (`1202-160740-...-fs4-cost`, GPU-driven frames, `cs.gpu_event_timers=600`): 3.7 mark views a
frame. CPU culls on DCLF's pool 26 us a frame (the report's main view, which only the marks use in GPU-driven frames); the depth
site's recording of the marks 51 us a frame on the recording thread; GPU `cs.dclf.z.focus-marks` 0.01 ms a frame of 6.75 ms in
graph ranges. Taken once; the run had the GPU event timers on.

## What is left

- Frames before a new set's first frame values with a ticket-hidden row of a focus target (the player's third-person body in
  first person) mark that row for one frame. Its pixels then read the target's own focus map, a valid map for any receiver in
  its frustum, so at most the shadow there sharpens for a frame. Not seen in the runs.
- Right after a load, about 19 frames where the marks' own cull frames keep no lanes of the targets (fs4-fix2 native-vulkan log, render
  1019-1037, before the bursts): the targets' rows are hidden then. The load hold covers them; no burst saw it.
- The marks' pipeline variant still doubles the pulled depth pipelines per main key (focusshadow3).

## Tooltip

"Gives the player and nearby actors their own high-resolution shadow maps, so their shadows stay sharp. When off, they cast
shadows from the regular shadow maps only. Applies immediately."

## Proposed decision line

focusshadow4: the post-menu focus flicker was frames without focus marks: GPU-driven frames culled the marks only with a cull
frame of the current view batch set, and sets change about once in 30 frames (menus, loads, attaches). The marks now take a
frame of their own after a set change (the set's newest live-sphere seq, no root words; with none yet, spheres marked unknown
and hidden rows kept for that frame). No waits; mask side unchanged.
