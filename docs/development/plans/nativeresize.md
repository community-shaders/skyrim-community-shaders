# nativeresize: native frames that lose the upscale after a size change

Lead nativeresize, branch `fix/native-resize-upsample` from org_integration `687d330de`. Build: /O2 (`build\Opt` through
`tools\lab-build.cmd`). Stage `nativeresize` (base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder
copied in), deleted at the end. Background runs only; the drag is the `window drag:` test command.

The item (dynresize's "Left", open-defects "Graph-mode port gaps"): `tabout-drag`'s `dragging` shot in native Vulkan and D3D12 showed
the render-size image in the top-left part with grey around it, the HUD at full size.

## Cause

Not the dynamic-resolution chain. A per-frame trace of the post chain (route, lock, ratios, the staged tonemap and upsample, each
gate and each pass's bound versions and extents) showed every drag frame right: unlocked, tonemap in the dynamic part, upsample and
copy back drawn, with the versions of kFRAMEBUFFER and the scratch the frame's revision names.

The bad frames come after the drag ends. The upscaler stops being suspended, so `Upscaling::Main_PostProcessing` runs
`PerformUpscaling`: it queues the SDK evaluate and the copy into kMAIN and locks dynamic resolution. The post chain then takes the
frame as full size (tonemap over the whole target, no upsample). But for some 40 to 80 frames the frame's schedule did not hold the
`cs.upscaling` client (copy into kMAIN and the commit that hands the evaluate its run): the evaluate pass skipped ("no run") and the
copy never opened. kMAIN kept the world at the render size in its top-left part, and the rest of kMAIN (the sky/fog clear) showed
as the grey. In run `nr-fix2` (first half of the fix only), 75 frames from 833 were locked with no copy into kMAIN.

The test's shots land in those frames because a shot waits for a run that holds its readback copy, which a resize makes again, so it
is taken right after the drag. Guest shows the same frames less often; TAA has no evaluate, so it is right.

## Change

- `ORGUpscaling::EvaluateScheduled()`: the frame's schedule holds the evaluate client and the Upscale client at the Upscale anchor
  (`FrameAnchors::Place(...).draws`), or the evaluate is not a graph pass.
- `Upscaling::Main_PostProcessing`: an SDK upscaler runs only when it is scheduled. Otherwise the frame draws as a suspended one:
  dynamic resolution stays unlocked and the post chain's dynamic-resolution upsample (always in its builds, gated) scales it, as in
  the drag. The first frame of each such run is logged ("the schedule has no upscaler passes yet").
- New config `tabout-drag-shots`: the drag with six shots and the settled shot, since one shot often misses the frames.

The frame follows the build it holds; nothing waits.

## Evidence

All runs in `C:\Modding\CS-AB\runs`, stage `nativeresize`.

- Before: `1203-193738-...-nr-shots1` (native Vulkan): `resizing0` is the grey frame (frame 1104: locked, tonemap whole, no upsample,
  FSR "evaluated" with no copy). dynresize's `1203-185253` and `1203-185812` show the same.
- Trace runs: `nr-trace1`, `nr-shots2`, `nr-fix1`, `nr-fix2` (half fix: evaluate only; 75 bad frames), `nr-fix3` (both clients: 0
  locked frames without the copy, all shots full frame), `nr-fix3-d3d12` (0, all shots full frame).
- Final build (`nr-fin`): native Vulkan `1203-200417` and D3D12 `1203-200457` `tabout-drag` dragging shots full frame (match guest);
  `tabout-drag-shots` native Vulkan `1203-200539`, D3D12 `1203-200625`, guest `1203-200708`, d3d11 `1203-200853`: every shot full frame
  (bottom-right detail sd 15-49; the grey frames read sd 3.8). drag-still native Vulkan `1203-201327` and D3D12 `1203-201411`, quick
  native Vulkan `1203-201448`, D3D12 `1203-201523`, guest `1203-201658`: passed, unchanged.

Every run also logs one to three such frames as the world first shows (before the first build with the upscaler's passes), which
before drew the same render-size image; d3d11 logs none.

## Left

- Why the post stage's schedule goes without `cs.upscaling` for tens of frames after a drag (it switches in with the next revision,
  e.g. revision 15 at frame 908 in `nr-fix2`). With this change those frames are upsampled by the engine's path, at the render
  size's sharpness, without FSR. A build that holds the client whatever the suspension would give FSR back sooner.

## Decisions

- An SDK upscaler runs in a frame only when the frame's schedule holds its passes; otherwise the frame takes the dynamic-resolution
  path, as a suspended one.

Proposed decision-log line: `nativeresize: after a window drag the upscaler resumed (PerformUpscaling locked the ratios) while the
frame's schedule still lacked cs.upscaling (copy into kMAIN, the evaluate's run), so kMAIN kept the render-size image and the post
chain drew it as full size (grey around); Upscaling now runs an SDK upscaler only when ORGUpscaling::EvaluateScheduled() (evaluate and
Upscale clients placed), else the frame takes the dynamic-resolution upsample. Check: native-vulkan/native-d3d12 + tabout-drag-shots.`
