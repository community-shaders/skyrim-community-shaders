# shadowslots: far cascade slab from a stale shadow shape

Decision 407. Branch `diag/shadow-trace`.

## The report

After some play, looking in some directions, a large part of the world was shadowed; turning the camera put it right until
the camera looked that way again. Seen in native Vulkan; the user thought every graph mode. The user's DCLF capture
(`DCLF-Capture-20261203-220729.zip`) was taken while it showed, but held nothing about the shadow maps.

## Cause

A shadow caster whose (vertex layout, technique) pair was new took a new shadow key slot. When that slot's pipeline was one
already bound, `ShadowFrame::SameShape` called the frame's shape unchanged, because it did not compare `rows` or
`slotLayouts`. The held latch tables were then not rewritten, so the new slot's draws read the bucket's pushed vertex
layout. The case caught: `FemaleHeadArgonian` (layout `0x44200010000044`, technique 6, no vertex colours) drawn with a human
head's layout (`0x46200021000045`, technique 7). Its bone weights and indices came from the wrong offsets, the head became
giant stretched geometry, and the clamped sun cascade flattened it to depth 0 (pancaking), so everything below it in the far
cascade read as shadowed. The geometry moved with the head, which is why it looked like a skinned object reading junk.

**Fix:** `SameShape` compares `rows` and `slotLayouts` by value (`ShadowShape.cpp`; `ShadowSlotEntry` gained `operator==`).
Two unattended runs that showed the slab before (a long guard fight, about 12,000 frames) showed none after, and the user
confirmed in play.

## How it was found

-   The sun trace (`CS_DCLF_SHADOW_TRACE`, `SunWatch.cpp`): per world render, the cascades as fitted, as snapshotted and as
    drawn, each cascade's coverage, and the draws against the mask. It ruled out the camera fit (only transient mismatches
    while turning) and stale objects.
-   Mask debug channels (`Utility.hlsl`, `DebugColor.x` at -1 on the trace's shot frames): green is the map's depth at the
    pixel's texel, blue the receiver's depth less the map's, alpha the cascade. Map thumbnails of cascades 0 and 1 over the
    mask's top left corner showed a flat region at depth 0 in the far cascade.
-   Slot bits in flattened depth (`DCLFEyeDelta.w` 1-3): a vertex above the near plane leaves five bits of its object slot
    in its depth instead of 0, over three shots, so the thumbnails name the flattened caster's slot. The slot table
    (`FrameAudit::WriteSlotTable`) maps it to the object: the Argonian head.
-   Palette and face-row audits (`AuditFramePalettes`) showed the head's bones and rows sane on the CPU, which pointed at the
    vertex layout the draw read.

## Capture changes

A DCLF capture in native modes now holds a `shadows/` folder: `sun.csv` (the sun trace for the capture window),
`mask-slots-{low,mid,high}.png` (the mask with debug channels and thumbnails, one shot per slot-bit set), `slots.txt` (the
slot table) and `audit.txt` (palettes and face rows). `tools/dclf-capture-shadows.py <zip>` summarises it, decodes a
flattened caster's slot from the three shots and prints its object (`--sheet` writes a contact sheet). A user's capture
taken while the defect shows is enough to name the object; the trace needs no switch for a capture.

## Side findings (not fixed)

-   Drawn against fitted cascade camera: transient differences while turning or moving (late look, presentation blend). The
    far plane's margin is small. Not a visible defect in these runs.
-   Tracked-set parity's `ValidateSlice` saw missed detaches (`EditorMarker` under `CritterMarkerSmall`, LOD land and objects,
    `Flow:0`). The framework reports them; DCLF erases them later. Already listed under "Tracked-set parity reports missed
    detaches".
-   A dev fatal "uncovered epoch" tap error about 160 s into the user's first run (run with `CS_ORG_MISMATCH_FATAL=0` after).
-   Access violations at exit in two runs, on worker threads in engine code. Looked like a shutdown race; not verified.
-   Hidden focus-only head parts have all-zero palette blocks (harmless: they are not drawn).

## Lab note

Worktree stages copied only the DLL and shaders, not the features' `SKSE` folders (the default presets). A stage first made
from a base AIO without them started on other lighting features, and every reference shot failed on lightness (124 against
158, no direct sun). `cs_test.py stage` now copies every `features/*/SKSE` into the stage.
