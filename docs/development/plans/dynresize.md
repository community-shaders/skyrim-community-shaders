# dynresize: the dynamic-resolution upsample during a window drag

Lead dynresize, branch `fix/drag-dynres-upsample` from org_integration `cee657a5b`. Build: /O2 (`build\Opt` through
`tools\lab-build.cmd`). Stage `dynresize` (base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder
copied in), deleted at the end. Background runs only.

The item: while a window is sized or moved with an SDK upscaler, the upscaler is suspended and the engine's dynamic-resolution path
draws the frame: the world at the render size in the top-left part of each target, the end-of-frame effects, then
`ISUpsampleDynamicResolution` to the whole target. The graph's `dragging` shots showed the image magnified (resize's "Left").

## Cause

The upsample was right. Its row was `(0.667, 0.667, 0.666, 0.666)` and its source the full-size final target (a temporary trace
in `StageStep`, run `1203-182324-dynresize-guest-drag-still-before`). The steps before it were wrong.

Several end-of-frame shaders scale their UVs by the dynamic-resolution ratios (`FrameBuffer::GetDynamicResolutionAdjustedScreenPosition`):
the tonemap's blend, `ISCopy`, refraction, the world map, and the depth of field, radial blur and double vision when their selector
is on. On D3D11 they draw in the dynamic-resolution viewport (`RenderEndOfFrameEffects` calls `UpdateViewPort(0, 0, false)` and an
effect with `+0x88` keeps it), so the image stays in the top-left part until the upsample. The graph drew them in the whole target.
Each one then stretched the top-left part over the whole target, and the upsample stretched it once more. In the drag-still frame,
refraction, the tonemap and the distant blur each did it: 1.5^3 before, 1.5^2 with only the tonemap fixed, 1.5 with refraction
fixed too.

Fixing only the viewports gave black or blue-tinted frames in about half the runs. The scratch targets are transient, so a step that
draws only the top-left part leaves the rest undefined, and the copy back put that into kMAIN. The HDR downsample's taps and the
bloom then read it at the edge of the top-left part (NaN: black frame; other garbage: a blue haze at the right and bottom).

## Changes

- `StepArea::Dynamic`: a latch-viewport step (as `StepArea::Render`) whose viewport is the whole output while dynamic resolution
  is locked, as `UpdateViewPort(0, 0, false)` gives it. With an upscaler running, `PerformUpscaling` locks it, so ordinary frames
  draw as before.
- Dynamic steps: the tonemap (all forms) and the HDR copy, refraction, the world map, the depth of field's downsample (its Render
  sets `+0x88` on that child, and the compute blur already covers only the render part) and composites, the radial blur, get hit's
  double vision.
- Native steps: `NativeStep::dynamicViewport` follows the selector `SetLegacySelector` writes. A composite whose selector is off reads
  the image unscaled, so it draws the whole output. The world map's shader always scales.
- Guest steps that the engine draws (not native) take the engine's own viewport at the draw.
- `preCopy`: a copy of the image into the scratch target before a Dynamic writer of the scratch, opened only in a frame whose draw
  covers just the top-left part. The copy back then leaves the rest of the image as it was. Ordinary frames do not run it.

## Evidence

All runs in `C:\Modding\CS-AB\runs`, stage `dynresize`.

- D3D11 reference: `1203-182531-dynresize-d3d11-drag-still-ref`.
- Before (same build with the viewports switched off): guest `1203-182324-...-guest-drag-still-before`, native Vulkan
  `1203-183541`, `1203-184012`, `1203-184140` (`nofix*`): magnified.
- Viewports only: `1203-183358` and `1203-183858` (black world), `1203-183621`, `1203-184056`, `1203-184225` (blue haze).
- After: native Vulkan `1203-185007`, `1203-185048`, `1203-185125` (no magnification, no tint, alike in all three); guest
  `1203-185707-...-guest-drag-still-fix6`, guest tabout-drag `1203-185452` (with the size change); native D3D12
  `1203-185627-...-native-d3d12-drag-still-fix6`. Final build: guest `1203-190411`, native Vulkan `1203-190448`, native D3D12 `1203-190528` (label `fin`). Quick passes: `1203-190653` guest, `1203-190730` native Vulkan, `1203-190805` native D3D12 (label `q`).
  The `dragged` shots are unchanged.

## Left

- **Native, during a size change** (`tabout-drag`, Vulkan `1203-185253`, D3D12 `1203-185812`): the image is not upsampled. It is at
  the render size in the top-left part, with grey around and the HUD and blood splatter at full size. A trace showed the tonemap
  and upsample staged and made in those frames, with rows for the frame's new sizes. With TAA (no dynamic resolution) the same
  drag is right (`1203-185935-...-tabout-drag-taa`), and guest is right, so it is in the dynamic-resolution chain under native
  resizes: most likely the versions of kFRAMEBUFFER that the tonemap, the upsample's copy back and the present bind differ while
  the engine resizes every frame. Next: log the kFRAMEBUFFER version and extent each of those passes binds in one size-change
  frame.
- Not exercised by a test: the full-screen blur (`ISHDRDownSample4` down and up with their own selector) stays full-viewport; the
  radial blur, get hit and world map Dynamic paths had no run where they were active during a drag.

## Decisions

- An end-of-frame step draws in the dynamic-resolution part exactly when its shader scales its UVs (the selector for composites),
  so the image stays in the top-left part until the upsample, as on D3D11.
- A transient scratch written only in part is filled from the image first, gated to the frames that need it.

Proposed decision-log line: `dynresize: during a drag with an SDK upscaler the graph drew the end-of-frame effects whose shaders
scale UVs by the dynamic-resolution ratios (tonemap, refraction, DoF, radial blur, double vision, world map) over the whole target,
so each stretched the render-size image before the upsample stretched it again; they now draw in the dynamic-resolution part while
unlocked (StepArea::Dynamic, selector-driven for native composites), and a gated pre-copy fills the transient scratch around it. Native
resizes still lose the upsample (open). Check: guest/native-vulkan/native-d3d12 + drag-still, guest tabout-drag.`
