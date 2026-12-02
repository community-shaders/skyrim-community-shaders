# focusshadow: a working focus shadows switch

User decision (2026-12-02): "Fix the switch." Follows [rb.md](rb.md) section 2.

## Cause

There never was a user-facing control. `BSShaderRenderTargets_Create` wrote 0 to the INI Setting `iNumFocusShadow:Display`
(added with volumetric shadows, 0f79d567a, removed in rb 48d8fe98a). The engine reads that Setting only in two CRT initializers
before WinMain:

| copy | AE | SE | reader |
| --- | --- | --- | --- |
| focus target limit | `0x14332a47c` (id 414621) | `0x1431d0f9c` (id 527699) | the focus target loop, AE 36589 `0x140647a20`, SE 35583 `0x1405b4500` |
| target array capacity | `0x14332a480` (id 414622) | `0x1431d0fa0` (id 527700) | `BSShaderManager::InitializeResources`, a reserve only |

The loop (called from Main::SetupSunAndSky on the game thread, behind the byte `0x142032fd0`, id 390932, which nothing writes)
releases last frame's targets, sets the count (`0x14332a498`, id 414625 / SE 527703) to 0, then adds targets while the count is
below the limit. Its adder (`FUN_14064f9f0`) has no other caller. Every focus shadow reader tests that count: the engine's
`CalculateActiveShadowCasterLights`, `ResetCalculatedShadowCasterLights`, `NiCamera::CalculateAndDrawShadowCasterLights`,
`Main::RenderDepth`, the shadow lights' `Render`, `BSUtilityShader::SetupTechnique` (the shadow mask), and in CS
`LightSelection`, `NativeCasters` (`SelectSun`, `drawFocusShadows`), `ShadowMapsNative`, `ShadowViews`, `FocusViews`,
`LocalCameras` and `LightSet`, through `kFocusTargetCount`. `ShadowMaskNative` sets the focus mask bits from `drawFocusShadows`,
which those set from the same count.

## Change

Volumetric Shadows gets a `Focus Shadows` setting (default on, version 2-1-2 to 2-2-0). At DataLoaded it saves the limit the
engine set from the INI; the setting writes that value (on) or 0 (off) to the limit, at load, on reset and when the checkbox
changes. The next frame's loop then adds no targets, so every mode sees a zero count. Runtime, no restart. The capacity copy is
left alone. If Volumetric Shadows is not loaded, focus shadows stay on.

## Why focus shadows were never visible

The engine marks focus target pixels in Main::RenderDepth: after the world's depth draws it renders each target again into the
main depth with stencil reference index + 1 (AE `0x1414ccb30`, the loop over `0x14332a498`). The shadow mask's FOCUS_SHADOW
technique (Utility.hlsl) loads that stencil through an X24_TYPELESS_G8_UINT view (t5). That view returns the stencil in green, in
D3D11 and DXVK alike, but CS's Utility.hlsl read `.x`, which is 0. So with CS's Utility shader the focus branch never ran, in
any mode: a vanilla look CS lost when it replaced the shader, not something DXVK took away. The maps were still drawn.

Change: Utility.hlsl reads `.y`, and treats a value above 4 as no focus target, since only four slots index
`FocusShadowMapProj`.

## State per mode

- **d3d11 (DXVK, graph off): works.** The focus branch runs, and the switch toggles it live. Run 1202-114158 (fs-d3d11c), with
  animation frozen (`sgtm 0.0001`). On/off mean diff on the player is 2.24, against 0.92 for on/on-again (noise). The diff image
  lights up only on the two focus targets (the player and the guard): their self-shadowing. Target count from the log: 3, then 0,
  then 3.
- **guest: intermittent.** fs-guest (1202-114551): on vs off differs on the actors (4.16), but on-again matches off (0.76),
  although the count is back at 3. fs-guest2: no shot differs (0.58 to 1.5). Likely cause, not proven: the stencil marks are the
  engine's re-draws of the targets into the depth accumulator (`FUN_1414b2280` + `StartAccumulating`). When DCLF draws the actors
  itself, those re-draws are filtered out, so the stencil stays 0. The engine draws them only while the actors are not yet
  admitted. To check: guest with DCLF's actors off should show a steady difference.
- **native-vulkan / native-d3d12: not done.** `RenderGraph/Engine/Native/RenderDepth.cpp` skips the stencil marks, and the ORG
  build of Utility.hlsl keeps `stencilValue` 0 (no stencil view in BasicRHI).

## What full focus shadows need (guest and native)

1. **The stencil marks drawn by DCLF.** In guest and native, DCLF draws the actors. It needs a "focus mark" view after the
   Z-prepass, one per focus target, drawing only the target's members (the focus views' `FocusRoot` test in BuildDrawsCS). The
   view uses depth test EQUAL (or LESS_EQUAL), no depth or colour writes, and stencil REPLACE with reference index + 1. Then
   the engine's mark draws can stay filtered in guest, and native's RenderDepth gets them where its comment says they are skipped.
   This needs a DCLF pipeline variant with stencil state (DCLF's depth pipelines are keyed by raster and depth state today).
2. **The stencil read in the ORG mask program.**
   - **Option A, a BasicRHI stencil view:** a `planeSlice` = 1 SRV. Vulkan would need `VK_IMAGE_ASPECT_STENCIL_BIT`, and returns
     the value in red, so it needs a swizzle to green, or the ORG build reads `.x`. D3D12 would use DXGI X24_TYPELESS_G8_UINT
     (green). GpuTextures then imports the main depth's stencil (guest: DXVK's view; native: the graph's depth). This is a
     BasicRHI branch plus a pin bump, and both backends.
   - **Option B, no stencil view:** the focus mark draws (1) also write index + 1 into a small R8_UINT target the graph owns,
     and the mask program reads that. No BasicRHI change, but it needs a colour attachment in the mark views, one more target,
     and a d3d11 path that differs.

   Option A matches the engine and the d3d11 shader.
3. **ShadowMaskNative:** bind t5 to the imported stencil; the focus bits (`0x400100`) already follow `drawFocusShadows`.

No main-thread waits are involved: the marks are render-thread draws in the depth epoch, and the mask reads them later in the same
frame.

## Tooltips

- Plain, used now: "Gives the player and nearby actors their own high-resolution shadow maps, so their shadows stay sharp. When
  off, they cast shadows from the regular shadow maps only. Applies immediately."
- Honest, while guest and native do not show them yet: "... Applies immediately. With the render graph on (guest and native),
  focus shadows are drawn but not yet shown, so turning this off only saves their cost."

## Runs

- d3d11+focus-shadow: 1202-113238 (animation not frozen, unusable), 1202-113531 (`.x` read: no difference, 0.88 vs 0.97),
  1202-114158 (`.y`: difference on the targets only).
- guest+focus-shadow: 1202-114551, fs-guest2 (intermittent, see above).
- quick in four modes with the default: see the report.

## Proposed decision line

focusshadow: Volumetric Shadows' Focus Shadows (default on, live) writes the engine's focus target limit (AE 414621 / SE 527699;
the copy iNumFocusShadow:Display gets before WinMain), so every reader sees zero targets when off. Utility.hlsl reads the focus
stencil from green (`.y`): CS's `.x` read 0, so focus shadows never showed with CS's shaders. Visible in d3d11; guest
intermittent (DCLF-drawn actors skip the engine's stencil marks); native needs DCLF focus-mark draws and a BasicRHI stencil view.
