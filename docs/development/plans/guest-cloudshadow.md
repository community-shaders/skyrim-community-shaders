# guest-cloudshadow: guest stopped on Cloud Shadows at Riverwood

Lead `cloudshadow`, 2026-12-10, branch `fix/guest-cloudshadow` from ae93cf97bf. Open defect "Guest stops on Cloud Shadows
at Riverwood in SkyrimOvercastWar".

## Finding

`guest+tree-sway` with Cloud Shadows on (run `cs-g-repro`, base build) stopped 205 frames after world-ready, frame 828:
"Cloud Shadows (cs.cloud-shadows) drew a cloud layer's occlusion on D3D11" (`ORGCloudShadows.cpp:703`, `NoteD3D11Work`).
The line before it names the cause:

    [DCLF] sky: the engine draws the cloud layers: a face cloud group, t0: format 77, dimension 4, 1024x1024x1, 10 mips:
    a streamed texture without its full window yet (asked for; a later batch takes it)

## Cause

The weather change and the coc bring SkyrimOvercastWar's cloud textures (BC7, 1024x1024, 10 mips) in through texture
streaming. The first reflection face that drew a cloud layer with one of them found it not yet resident:
`GpuTextures` refuses a streamed texture until its full window is loaded (`ResolveFailure::StreamedWindow`) and asks for
it. The sky family (`SkyNative.cpp`, `SlotsOf` in `BuildPass`) treated that like any unreadable texture: the pass failed,
`BuildClouds` failed, and the cloud group hook (`SkyHooks.cpp`, `CloudGroup`) handed the face's cloud layers to the engine.
The engine's D3D11 draw of a reflection face's cloud layer runs Cloud Shadows' `SkyShaderHacks` occlusion path, which graph
mode never takes, so `NoteD3D11Work` raised the fatal tap error. Nothing about the weather's layer kind or count is special:
any weather whose cloud texture is still streaming at a face's first cloud draw does it. It shows here because the config
changes the weather and cells in one go.

The family already had the rule for this case: a draw whose program still builds is left out (`PassResult::LeftOut`) so
the batch stays the graph's, and `Take`'s comment names exactly this cloud-layer hazard. A streaming texture is the same
kind of wait, and the menu scenes already leave such draws out (decision 446).

## Fix

`64bb52dfaf fix(dclf): leave out sky draws while textures stream`

-   `SlotsOf` says whether its failure is a texture still streaming in (`Pending` or `StreamedWindow`); `BuildPass` then
    returns `LeftOut`, not `Failed`. The draw is dropped for that frame and a later frame takes it once the window is in.
-   `Take` logs the left-out draw with why (program building or texture streaming), once per view and technique.
-   The sun and glare skips (which call `BuildPass` without `Take`) name both causes.

Decisions taken without the user:

-   Left out rather than drawn from the partial window (`GpuTextures::ResolveFollowingWindow`): left out is the rule every
    other family follows, the wait is a few frames at a load or weather change, and a face's cloud layer missing for those
    frames only means the occlusion propagates from the layer below (`PropagateToCompletion`), as for any face whose layer
    is not drawn.
-   The rule is applied to every sky view, not only to face cloud layers: a main-view batch refused for a streaming texture
    also went to the engine (in guest, its cloud draw reaches Cloud Shadows' `bindLayerSelfShadow` D3D11 path, the same tap
    error), and native's root-built views refused the whole batch.

Native Vulkan with the same config logs the same streaming waits (face and main, techniques 4 and 6); before the fix those
batches failed there too.

## Evidence

Stage `cloudshadow` (wt-b at 64bb52dfaf; the DLL was built from the same source before the commit). No fixed run has a
`tap error` line or a "the engine draws the cloud layers" line.

| Run | Result |
| --- | --- |
| `cs-g-repro` (guest+tree-sway, base) | failed: the tap error at frame 828 |
| `cs-g-fix1` (guest+tree-sway) | passed; logs one face and one main draw of technique 4 left out while the cloud texture streamed in |
| `cs-g-fix2` (guest+tree-sway) | passed; the same two left-out lines |
| `cs-nvk-fix1` (native-vulkan+tree-sway) | passed; four left-out lines (face and main, techniques 4 and 6), no error |
| `cs-g-cs` (guest+cloud-shadows) | passed against its reference shots; no left-out or refusal lines |
| `cs-g-quick` (guest+quick) | passed |

The tree shots of `cs-g-fix1` and `cs-nvk-fix1` match d3d11's (`ts3-d11`) by eye; the sun is high and the view shows little
cloud cover. Ground box (0,800)-(1300,1080) mean luma: d3d11 160.9, guest with Cloud Shadows 159.2, guest without it
(treesway's `ts3-guest-after`) 163.2. The shadow itself shows in `cs-g-cs`: under the locked storm the opacity step from the default 0.5 to
2.0 darkens the frame (mean luma 95.9 -> 93.7, the ground and walls in patches), and both shots pass their references.

## Left

-   `SlotsOf`'s refusal text repeats the slot ("t0: t0: ..."), since `DescribeFailure` already names it. Water's
    `WaterNative.cpp:611` does the same. Cosmetic, not changed.
-   Other refusals of a face cloud group (a program that cannot be built, a cloud layer out of order, geometry) still hand
    the layers to the engine and stop graph mode with the same tap error. They are real failures, and none was seen.
