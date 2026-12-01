# resize: window drags, display size changes and growth past the first set

Lead resize, branch `fix/resize` from org_integration `9681dcb43` (org_integration merged in again at `34e76fcb0` for the god-mode
base). Phase 1 lead A of [continuation-2026-12-01.md](continuation-2026-12-01.md), with the wdrag item. Build: /O2 (`build\Opt`
through `tools\lab-build.cmd`). Stage `resize` (base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE`
folder copied in), deleted at the end. Runs with `CS_TEST_KEEP_DISPLAY_ON=1` throughout (window sizes).

BasicRHI changed: branch `fix/swapchain-extent` in `extern/BasicRHI` (commit `e3ce6c8`, pinned by `05516f5d9`). It needs pushing.

## 1. Native Vulkan lost the device on a window drag

### Cause

Vulkan makes swapchain images at the surface's current extent, not at the size asked for. While a window is dragged, the surface
has moved on by the time the submission thread resizes the swap chain. In the first drag run on this branch, 21 of 42 resizes made
images of another size than asked (asked 1557x876, made 1578x888, and so on). `NativeDevice` kept the asked size as `swapWidth`,
and the present copy clamped only to that. When the images came out smaller than asked, the copy wrote past them. In the tabout
run that started this item, the engine asked for 1856x1044 at 25.814 and the images were 1835x1032; the device was lost 15 ms
later with `invalid write at 0x0`. D3D12 (DXGI keeps the asked size) and guest (DXVK's own swap chain) never had it.

### Fix

- BasicRHI: `Swapchain::Extent` (vtable `abi_version` 4) reports the images' size (Vulkan: the extent they were made at; D3D12: the
  DXGI size).
- `NativeDevice`: the present copy takes the size from `Extent` at every present, and `ResizeSwapchain` records the images' size.

`native-vulkan+window-drag` passes, and its log names each made size.

### The other drag losses (tabout-drag)

`tabout-drag` (a slow drag, 120 steps, with a shot during the drag) still lost the device in native Vulkan with FSR, DLSS and TAA,
and in guest with FSR, about 1.2 s after the mid-drag shot. D3D12 passed. Bisection:

- The same drag without the mid-drag shot passed (`zz-tabout-drag-noshot`, removed after).
- Instant resizes with DLSS and FSR passed (`window-resize`), and a drag that keeps the size passed (`drag-still`).
- DCLF frustum culling only (`dclf.cull=frustum`) and a GPU wait at every present (`CS_ORG_NATIVE_SYNC_PRESENT=1`) still lost it, so it
  was neither the HZB nor a cross-frame race.

Cause: the screenshot capture copy. A shot arms a capture at the adopted size of that moment (1918x1079), and the copy is made by a
later run, once a build that holds the copy is in. During a slow drag that run already had a smaller kFRAMEBUFFER version adopted
(1752x986), and `CopyTextureToBuffer` copied the armed extent, reading past the image. The crash markers name `cs.screenshot.copy`
as the last finished work. Fixes (`ORGScreenshot.cpp`, `ScreenshotFeature.cpp`):

- the commit clamps the request to the run's adopted shape of the source target, and the lane shrinks the crop to the readback (the
  shot is saved at the frame's size, logged `the frame was resized before its copy`);
- an engine target's copy reads its declared slot (kFRAMEBUFFER: UiTargets' back buffer). The field holds one version's object for a
  while after an adoption, and `Import` made a raw import of it, which would outlive the version. This one is defensive: the clamp
  alone stopped the losses.

After it, `tabout-drag` passes in native Vulkan with FSR, TAA and DLSS, and in native D3D12 and guest.

## 2. Display resolution changes, growth past the first set

### Cause

The first target set is made at the start size. A larger screen adds targets that set never made:
- a luminance step (2560x1440 adds `kHDR_DOWNSAMPLE8`);
- a twelfth SAO depth mip (`kSAO_CAMERAZ_MIP_LEVEL_11`, the 2026-11-23 report).

A guest later set stopped the game in `LaterSetTarget`. A native resize was fatal in `Resize`.

### Fix (`EngineTargetSet.cpp`)

- `AddChainTargets`, before `SortColours`, records the luminance chain's later steps (the last made step's properties at 1x1) and
  kSAO_CAMERAZ's later mip views (mip 0's properties at their level). They are declared like the rest, and the mip views are the
  engine's own as before.
- Every luminance target takes UAV when any made one has it. The chain's targets swap roles as its length changes: at 2560x1440,
  `kHDR_DOWNSAMPLE5` and 7 become the 2x2 pair the engine makes with UAV, and 6 the 1x1 one. A guest set at 2560x1440 was otherwise
  fatal in `Declare.cpp` ("description changed more than its extent").
- A guest later set keeps the first set's format and flags and takes only the extent, as native resizes do. It logs a target whose
  engine properties differ.
- Native `Resize` sizes the added targets instead of stopping.

A native resize writes the render target manager's sizes at once, while frames before the new revision run the old builds. The native
post chain counted the luminance levels from the manager, so at 2560x1440 a frame staged a fifth level that its build had no pass
for (a fatal tap error). `NativePost.inl` now reads the frame's target sizes from the adopted `EngineTargetShapes`.

New config `window-grow`: 2560x1440, then 1280x720 (a monitor sleep's shrink), then 1920x1080.

### Monitor sleep (open-defects ~470)

In graph modes the window procedure does not refuse the resize, so a sleeping monitor shrinking the window is a later set (guest) or
a native resize: the same path as `window-resize`, `window-grow` and the drags, which pass. The open-defects entry now applies to
plain D3D11 only, where the refusal stays.

### The one undrawn colour pass (~184) and the format change (~192)

- **~184.** `FollowDisplaySize` (in since `c16928f01`) makes the main resources' display-sized parts ahead of the frame, and `Setup`
  makes new resources only before DCLF draws. In every resize, drag, upscaler and HDR run on this branch (24 runs in three modes),
  `main resources made at frame`, `UNBUILT` and `would be made again after DCLF drew` appear 0 times. The last ones were in November
  20's runs. Closed as fixed by that change.
- **~192.** `SetTargetFormats` was removed in `c16928f01`: the main pass's formats are fixed for the session
  (`InitTargetFormats`, a second set is fatal), and an HDR toggle does not change them (`hdr-resize` passes in guest and native).
  The entry described code that no longer exists. Closed.

## 3. Found on the way

- **TAA during a drag was a fatal tap error in native.** The post chain's description drops TAA while the upscaler is suspended
  (size/move), but `Main_PostProcessing` still turned the engine's TAA on. TAA now follows the same suspension (`Upscaling.cpp`).
- **The native dynamic-resolution upsample read zeros** (tabout's leftover): `ISUpsampleDynamicResolution`'s constant table has no
  rows, so `SetId` wrote nothing. The step writes one explicit row when the table is empty. `drag-still`'s `dragging` shot shows the
  world, not the flat tan frame, though still not right (see "Left").
- **resize's expectation** (main's item): with Atmosphere and Fog on, its shared volume replaces Exponential Height Fog's own client
  once the world loads (`ORGViewAtmosphere.cpp`, "the medium with the shared volume"), so `cs.exp-height-fog` ran 24-34 frames. The
  code is right; `resize.toml` now counts `cs.view-atmosphere`.
- A `Vulkan BeginPass: 'cs.pp.output.main' asked for a 1915x1077 render area ... on 1768x995 attachments; clipped` warning appears for
  a few frames after a resize in native (Post Processing's output pass sized from a newer DisplaySize than its attachments). BasicRHI
  clips it, so it is harmless, but the pass reads a newer size than the version it draws into.
- One run crashed at the main menu in `BSWin32KeyboardDevice` (`SkyrimSE+0xCDE0AE`, a write at keyboard device + scan index,
  `C:\Modding\CS-AB\runs\1201-034044-resize-native-vulkan-zz-tabout-drag-noshot-noshot\crash-2026-12-01-03-41-15.log`). It matches
  none of the open-defects crash entries and did not repeat.
- One guest run crashed on the loading screen in DXVK (`dxvk_d3d11.dll+0x20C71B`, a write past a heap block; the crash log is cut
  short): `C:\Modding\CS-AB\runs\1201-040008-resize-guest-tabout-drag-r8`. Before the world, so not this item; no open-defects
  entry matches; it did not repeat (`1201-040705` passed).

## Left

- **The dynamic-resolution upsample during a drag with an SDK upscaler is still wrong**, now not flat. The `dragging` shots show the
  render-size image either magnified about 2.25x into the window (guest `1201-040705-resize-guest-tabout-drag-fin`, native
  `1201-031258-resize-native-vulkan-drag-still-r5`), or drawn unscaled into the top-left two thirds with grey around it (native
  `1201-035908-resize-native-vulkan-tabout-drag-r8`). 2.25 is the 1.5 ratio applied twice, so the source seems to hold the render-size
  image already scaled once, or the ratio rows read a render size that already includes the ratio. It lasts only while the window is
  sized or moved (the upscaler is suspended then). Next: dump the upsample's rows and its source's size for one dragging frame in
  each mode, against D3D11's.
- The `cs.pp.output` render-area warning above.

## Runs

All in `C:\Modding\CS-AB\runs`, stage `resize`.

- Before: `1201-011743-tabout-native-vulkan-window-drag-wdrag-fix` (tabout's loss), `1201-023331-...-tabout-drag-r3`,
  `1201-025929-...-tabout-drag-dlss`, `1201-032325-...-tabout-drag-r5-taa`, `1201-032230-resize-guest-tabout-drag-r5` (device lost),
  `1201-015420-...-window-grow-grow1` (native tap error), `1201-020721-resize-guest-window-grow-grow1` (guest description fatal),
  `1201-025845-...-tabout-drag-taa` (TAA tap error).
- Bisection: `1201-030547`/`030657` native window-resize DLSS/FSR (pass), `1201-031258` drag-still (pass), `1201-032838` frustum
  (lost), `1201-033552` sync present (lost), `1201-034515` drag without the mid-drag shot (pass), `1201-035908` r7 (no loss, shot not
  saved before the crop fix).
- After (label `fin`, and `r8` for the upscaler variants): window-drag in guest, native Vulkan, native D3D12; tabout-drag in guest
  and native Vulkan with FSR (`r8`), TAA (`r8-m1`), DLSS (`r8-m3`) and native D3D12; window-grow in the three graph modes; resize in
  the three; hdr-resize native Vulkan (guest in `r3`); upscale-burst guest (native in `r3`); window-resize native Vulkan, guest and
  d3d11; drag-still native Vulkan. All passed. Quick passes in the four modes: label `q`.

Shots looked at: window-grow `grown` (2560x1440, guest and native, normal exposure), the drag shots, and the `dragging` shots in "Left".

## Decisions

- Swapchain image size comes from the RHI (`Swapchain::Extent`), not the request.
- The set declares the screen-sized chains' later targets up front; flags are the union across roles (UAV for every luminance
  target); later sets change only extents.

Proposed decision-log line: `resize: native Vulkan drags lost the device because Vulkan made swapchain images at the surface's
extent and the present copy used the requested size (BasicRHI Swapchain::Extent, pin bump); a shot during a drag lost the device
because its copy ran at the armed size on a later, smaller kFRAMEBUFFER version (clamped to the run's adopted shape; slot, not version
object); growth past the first set declares the luminance steps and SAO
mips up front (window-grow); native post sizes from the adopted shapes; TAA suspends with the upscaler; the dynamic-res upsample
gets its row. Check: guest/native-vulkan/native-d3d12 + window-drag, tabout-drag, window-grow, window-resize, hdr-resize, upscale-burst.`
