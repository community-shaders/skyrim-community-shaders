# rel-resize: window resizes without the engine's Begin body

Lead `rel-resize`, round `rel`, branch `rel/resize` (base `org_integration` 6ed2ce702), stage `rel-resize`. Handoff section 7 item 3,
D-1 in section 6; continues `snap7-lock.md` (L-d), [snap7-thread.md](snap7-thread.md) (package R, TH-j),
`snap7-resizeui.md` (RU-a, the unchecked mouse) and `snap7-devloss4.md` (DV4-a, the clip).
Dev-Fast (/Od) throughout, RTX 5080.

Status: **done for native.** A window resize runs no engine code and takes no `Renderer::Lock` on the render side. The render thread
took the lock 0 times in the resize stress run (base: 8 and 12 renders per stats window, 68.9 and 99.0 ms held, at most 19.9 ms).
Menu mouse mapping after a resize was wrong and is fixed. The render-area clip stays: guest passes and the post chain's output
still need it.

## 1. Commits

CS branch `rel/resize` only; no submodule change (BasicRHI's clip is untouched).

| Commit | What |
|---|---|
| 1f5f84e04 | feat(native): resize without the engine's Begin |
| (this commit) | docs: rel-resize notes |

## 2. What the engine's resize did, and where each part went

Renderer::Begin (AE 77245, SE 75460) with a resize asked (+0x34): the resize callback (+0x8), then WindowSizeChanged (AE
0x140e43bc0), the window fields restored from the request, and the window apply (AE 77239). WindowSizeChanged: the context's
ClearState and Flush, the shadow state's reset, every target field and the swap chain's views released, ResizeBuffers(0, 0),
CreateSwapChainViews, the set callback (BSShaderRenderTargets::Create, SE 100458 / AE 107175), the shadow state's default
viewport, the full-screen and window size fields. Begin's tail writes the render target manager's kFRAMEBUFFER entry (SE 524970,
AE 411451; the manager is the global itself, CommonLib's GetSingleton reads it as a pointer) from the client area.

| Part | Native now | Thread |
|---|---|---|
| The client size | `RenderThread::NoteWindowResize` reads the client rect in the WindowProc hook (the request's size can be the outer size, WM_WINDOWPOSCHANGED). An empty client (minimized) is ignored; the old path resized everything to 1x1. | game |
| Render target manager entry 0 (SceneGraph::SetFOV reads it: the world camera's aspect) | written there | game |
| Swap chain | `Native::ResizeSwapChain` (the shim's ResizeBuffers path at the event's size) | render owner |
| Engine target shapes | `Targets::Resize`: `SizesFor` ports BSShaderRenderTargets::Create's sizes (full, half, quarter, iShadowMaskQuarter, iReflectionResolutionDivider, the 16x4/32x4/16x16 lens flare rows, the book H x H, the save screenshot's aspect choice, the luminance chain, kSAO_CAMERAZ's mips and level count). Formats and flags stay the first set's. The shape variables are raised; the next revision makes the versions as before. | render owner |
| The engine's own targets (kSAO_CAMERAZ and its mip views) | made again from the records (a port of CreateRenderTarget's mip-generating branch, named for RenderDoc); the SAO level count (SE 528105, AE 415050) written | render owner |
| The manager's property tables (the image-space ports size passes from them) | written for every resized target | render owner |
| State's screen size and frame buffer viewport (Scaleform layout, cursor bounds, the post-processing capture's aspect) | posted to the game thread at the revision's adoption (`GameThread::Run`); it was a render-thread write | game |
| Menu cursor bounds, position, speed | follow the new screen size in the same game-thread task (section 4) | game |
| ClearState, Flush, shadow-state viewport, window apply | left out: native draws nothing through the engine's context; native's swap chain is borderless (GetFullscreenState is always false, ResizeTarget does nothing), so the apply only re-shows the window | - |

`Bodies::BeginChanges` and the "window" lock reason are gone. The render thread takes the lock only for TVL volumetric lighting and
the inline interface. The WindowShow/WindowPosition hooks stay: Begin's body still runs for those two, and in full screen its
apply branch fires in every such render in native.

### The size port is checked against the engine every launch

`CheckSizes` (native, in DeclareSet, main thread, before the render thread exists) compares `SizesFor` with the first set as made,
then runs the engine's set again at 1280x720, 1366x768, 1024x768, 2560x1080, 3840x2160 and 801x451 with the create detours only
noting sizes (`Targets::Probing`; BSShaderRenderTargets::Create's hook then only calls the engine's function). The screen size,
the SAO level count and the manager's tables are put back. Any difference is fatal and names the targets. The first run (a-wrs)
missed the manager's tables: the probe left them at 801x451 and the native ISMinifyContrast tap failed at the first world frame.
The SE function was compared by hand (same calls and sizes); the check covers SE at each SE launch.

A target the first set did not make but a later size needs (the luminance chain grows by one step at 4K from a 1080p start) is
fatal, as it was at an engine set (LaterSetTarget). Unchanged behaviour, worth knowing.

## 3. Render areas (decision 239)

`cs.upscaling.copy-to-main` now draws the whole kMAIN version each preparation binds: the upscaled texture is display-sized and
changes in the same revision, so the two always match. Its clips are gone. Not changed:

- `cs.pp.output.main` / `main-copy`: the chain's output is a build-owned image at the build's shape. In the frames where the post
  stage's new graph runs with the new kMAIN but the chain's old build, drawing the whole target would read past the output when
  the window grows. The clip's minimum is right there. 24 clips each per stress run, all 1920x1080 on 1280x720.
- Guest's DCLF depth, first-person depth, Sky, ShadowMask, water surface (latched engine viewports).

So the clip stays in BasicRHI. Making the post chain's output display-sized (a twin) would let it go for native.

## 4. Mouse mapping after a resize (decision 238)

Checked with a new cs-test step, `cursor <x>,<y>` (fractions of the menu cursor's bounds; MenuCursor::SetPosition, SE 80430 /
AE 82542; logs the bounds and the engine's sizes), the Tween menu and shots. Before the fix (c-cursor): after a resize to
1280x720 the cursor kept its 1920x1080 bounds (the engine sets them only at startup and when the map opens or closes) while the
menu, opened after the resize, laid out at 1280x720: the cursor at 20% sat at x=384 and nothing was hovered. After (d-cursor):
bounds 1280x720; the cursor at (256, 360) highlights Magic and at (640, 144) Skills, as before the resize.

## 5. Decided by the agent, to confirm

- RZ-a. Target sizes come from a port of BSShaderRenderTargets::Create, checked against the engine at seven sizes each launch,
  rather than running the engine's set on either thread (its State and level count writes would race the render side).
- RZ-b. The engine's own mip-generating targets are made again at the resize event, as the engine did at Begin, not at adoption.
- RZ-c. Menus follow the new size (cursor bounds = screen, as MapMenu sets them) rather than the startup size everywhere. A menu
  open across a resize keeps its old layout, stretched by RU-a's mapping, until it is opened again. Guest has the same stale
  bounds; not changed, since guest behaviour must not change here.
- RZ-d. An empty client area (minimized) is not a resize.
- RZ-e. State's screen size is written on the game thread at adoption. Render-side readers of `BSGraphics::State::screenWidth`
  see it one game tick later than before; the adopted `DisplaySize` is the render side's size.

## 6. Runs (stage rel-resize, labels rel-resize-*)

| Label | Config | Result |
|---|---|---|
| a-wrs | native-vulkan+window-resize-stress-taa | fatal at the first world frame: the probe left the manager's tables (fixed) |
| b-wrs | same | passed, 13 shots against the references; lock 0 |
| c-cursor | native-vulkan, Tween menu and `cursor` steps, a resize | passed; shows the stale bounds |
| d-cursor | same, with the bounds fix | passed; the hover matches the cursor |
| e-wrs | native-vulkan+window-resize-stress-taa, final build | passed, 13 shots against the references; lock 0 in both stats windows; 12 native resizes |
| f-nvq | native-vulkan+quick | passed |
| g-d12q | native-d3d12-quick | passed |
| h-d12wrs | native-d3d12+window-resize-stress-taa | passed, 13 shots (looked at); lock 0; no clip logged |
| i-gq | guest+quick | passed (shared code: copy-to-main, the frame start) |

Skipped: update-cap30/240 and cadence (nothing changed on the per-update cross-thread path beyond the resize event, which the
stress runs cover), menu configs besides the cursor runs.

## 7. Open items

- The post chain's output and guest's latched-viewport passes still need BasicRHI's clip (section 3).
- A menu open across a resize keeps its old layout until reopened (section 4); guest's cursor bounds after a resize.
- Proposed handoff changes: section 3, the lock is taken only for TVL volumetric lighting and an inline interface; section 6 D-1,
  "Left: TVL volumetric lighting and the inline interface"; section 7 item 3 replaced by the items above.
