# test4: six user reports (2026-12-10)

Lead `test4`, branch `fix/test4-issues`. Every report comes from build `v2.0.0-2759-g696cd7684b` (696cd7684, "default to native
Vulkan", a dirty tree), 149 commits behind `ea0671d4e6`. Stacks were resolved against that build's own PDB, from the AIO 7z of
2026-12-09 21:51Z: the offsets land just after their calls. `build/Release-NoTracy` at the same commit is a different binary,
off by about 0x10. No report reproduced in the lab: the plugins involved (BobbingFramework, CinematicDoFStandalone,
HitchHunter) are not installed here, and the swap chain failure is on AMD. No fix is committed: none has its cause shown.

## colorgrading_crash: ColorGrading's curve SRV fails, uncaught exception

-   **Build/mode:** native Vulkan, RTX 5080, Steam install on `C:\Steam`, 3840x2160.
-   **What happens:** an uncaught `DX::com_exception` from `ColorGrading::SetupResources`
    (`ColorGrading.cpp:897`, `texCurveInput->CreateSRV(curveSrvDesc)`, `CommunityShaders.dll+0x2124e96`). It happens on the
    first world frame after a load (11:19:32, render thread 6028), when the post-processing sub-feature is first set up. The
    tripwire logs `ID3D11Device::CreateShaderResourceView from ...+0x2124e96, failed (handle "Engine::Device (native)")`: the
    texture `CreateTexture2D` returned just before it is not a tripwire handle, so `MakeNativeView` refuses it.
-   **Same signature earlier in the session, same thread:** the icon reload in `Menu::DrawOverlay`
    (`Util::LoadTextureFromFile`, `+0x24941fa`, 11:17:10) loaded 0/23 icons, and the first load at 11:17:01 on thread 21804
    loaded 23/23. `UiResources::Make` (`+0x268ddbe`, 11:18:59) failed the same way. Each one is CS's own `CreateTexture2D`
    followed by `CreateShaderResourceView` on the device handle.
-   **Cause (hypothesis, not confirmed):** on thread 6028, `DeviceHandle::CreateTexture2D` judged CS's own call foreign
    (`ForeignDraws::NativeDevice(_ReturnAddress())`) and made a plain texture on the side device (DXVK). The SRV call was
    judged CS's own, so it took the native path with a resource that is not a handle. The likeliest route is another plugin
    patching the handle's `CreateTexture2D` vtable slot after 11:17:01: its thunk becomes the return address, so it is foreign.
    Game textures are not affected, because native creates them through CS's engine texture hooks and not through the device
    vtable. That fits a failure limited to CS's direct callers. `HitchHunter.dll` (a hitch profiler, which hooks
    `Main::RenderScene` in this session) is the first suspect; SKSEMenuFramework and a module-less trampoline at
    `0x7ffdb21c0120` hook Present/PostDisplay on the same thread. A stale `t_outerCaller` is ruled out: every `OuterCaller` is
    scoped to a single device call. The Scaleform `ScopedCreateTexture2DHook` is not installed in native.
-   **Unchanged since the build:** ColorGrading, `Buffer.h`, Tripwire and ForeignDraws have no commits since 696cd7684.
-   **What a fix needs:** the module list of that session (the CS log names only the hooks it found). With HitchHunter, check
    whether it patches `ID3D11Device` slot 5 on the engine's device. If it does, judge CS's own creates by their real
    origin: through the hook chain, a call that reaches the handle from a foreign thunk with a CS return address below it on
    the stack. Alternatively, make the device handle's vtable copy-on-write per caller. Separately, `SetupResources` throws
    through to the crash handler; the post-processing feature should fail its own setup instead of taking the game down.
-   **Confidence:** cause of the crash high (the exact frame and tripwire line); the route to a foreign judgement medium-low.

## crash_coc_whiterun: BobbingFramework runs Havok on CS's render thread

-   **Build/mode:** native Vulkan, RTX 5090 (Hyper-V), install on `M:\`.
-   **What happens:** access violation at `SkyrimSE+0xA89826` (AE 57066+0x16, a read of null+0x58) on CS's native render
    thread during `coc whiterun`. Stack: `RenderThread::Render` (line 540, Renderer::End's present call) -> PrismaUI D3DPresent
    -> wheeler -> SkyPrompt -> QuickArmorRebalance -> PhotoMode -> OAR `UIHooks::Present` -> IED -> BobbingFramework
    `Hooks::DrawHook::thunk` -> `Bobbing::Manager::Update` -> game 70306/70539/78179/78082/60918/80432/61804/61812/57205/57066
    (`hkpContinuousSimulation`, `hkContainerHeapAllocator`).
-   **Cause:** in native mode, Renderer::End (AE 77246 / SE 75461) runs on CS's render thread, so every plugin hooking its
    present call runs there too, concurrently with the main thread. BobbingFramework does game and Havok work from that hook,
    which races the cell load. Decision 512 moved CS's own game writes to `GameThread::Write`; foreign hooks are not covered.
    `RenderThread::Render` is unchanged since the build.
-   **What a fix needs:** the plugin chain at Renderer::End's present call must run on the main thread at the main tick (where
    plain D3D11 runs it), with the plugins' D3D11 work recorded through foreign draws. The render thread then calls the original
    present directly, bypassing the chain. This is an architectural change, not a one-site fix.
-   **Also in the log:** a hang at 12:54:06 ("render thread has not presented for 15.3 s"); its report is in the blackscreen
    captures' `logs` folders and was not analysed further.
-   **Confidence:** high (a clean stack, the thread is CS's render thread).

## dxvk_game_blackscreen: world black in guest, HUD drawn

-   **Build/mode:** guest (DXVK), the same RTX 5090 user, Russian setup. Captures `DCLF-Capture-20261210-131132/-131225/-131513`.
-   **What happens:** the world is black, and the HUD shows (in 131513 everything is black). Every epoch and post pass runs
    (`cs.pp.*`, DLSS, `cs.hdr.*`), and DCLF draws about 11k objects a frame; "drawn by nobody" is 0 in the window.
-   **Lead (not confirmed):** `CinematicDoFStandalone.dll` calls `CopySubresourceRegion` with `Engine::kMAIN` from `+0x2640e`
    and `+0x24f59`. In guest, `DeviceContextHandle::CopySubresourceRegion` forwards a foreign copy straight to DXVK's
    immediate context (`TW_CONTEXT_FORWARD`), while the same plugin's draws on the engine context go to a per-thread deferred
    context that runs at the present. The forwards are logged exactly when the world first renders (13:08:40 and 13:14:45).
    So its copy back into `kMAIN` runs before its DoF draws and out of step with the graph's own `kMAIN` timeline, which leaves
    `kMAIN` black. The direction of each copy is unconfirmed without the DLL. The plugin is not installed locally.
-   **What a fix needs:** a foreign copy whose destination is an engine or graph target must keep its order with the plugin's
    draws: record it on the same deferred context as its draws (`ForeignDraws::For`), or drop it with a once-per-site error as
    native does (`TW_FOREIGN_IMMEDIATE` drops calls naming engine handles). Confirm first with the plugin and a guest run:
    `[ORG] tripwire: ... CopySubresourceRegion ... forwarded` naming it, then a black world.
-   **Confidence:** medium-high that the copy order is the cause; medium on which way the copies go.

## invisible_npc: Idolaf Battle-Born invisible, still pickable

-   **Build/mode:** native Vulkan, RTX 4060 laptop (8 GB), Wabbajack list, WhiterunPlainsDistrict03, capture
    `DCLF-Capture-20261210-222845`.
-   **What happens:** Idolaf's 3D and collision exist (the crosshair picks him), and he is not drawn.
-   **Evidence:** VRAM 7.01 of 7.02 GB. VRAM Budget unloaded cells at 22:27:35, WhiterunSkyforge among them; this is before
    decision 509's grid ring and lookahead. `end/fades.json` lists 21 actors, Idolaf included (formId 0001A689, distance 115),
    all with node `currentFade` 0.0 and `appliedFrame` 71 (stuck all session), row `seedCurrentFade` 1.0, bits
    Owned/Written/SeedOdd. Other captures (hands_pop) also show actors at node `currentFade` 0, so the node value is not proof
    of what DCLF draws with. `end/drawn-audit.txt` has 55 all-zero and 4 collapsed placements, a count other captures share.
-   **Cause:** unconfirmed. The candidates are fade state carried wrong across a scene-buffer growth (fixed by decision 488,
    `c1648c2e62`, after the build) and the cell unload under VRAM pressure (changed by decision 509, `991469cf96`).
-   **What a fix needs:** a repeat on a current build. If he is invisible there, take a capture standing next to him and
    compare his row's GPU fade with `fades.json`.
-   **Confidence:** low.

## lowfps_after_unfocused_for_a_while: GPU 120 ms a frame, VRAM over budget

-   **Build/mode:** the same session as invisible_npc (started 22:22), capture `DCLF-Capture-20261210-224048`, interior
    WhiterunDragonsreach.
-   **What happens:** the GPU takes about 120 ms a frame against 26 ms at 22:28. Of that, `cs.shadow-mask.world.draws` takes
    88 ms (1.6 ms on average over the 18000 frames before the capture, 0.15 ms outdoors at 22:28).
    `cs.dclf.shadow.frame-values-scatter` takes 8.1 ms (0.009 ms at 22:28), and `cs.dclf.shadow.direct` 5.5 ms. Small,
    bandwidth-light passes became 100-1000 times slower, which points at memory and not at the passes' work.
-   **Evidence:** `end/memory.json`: driver usage 7.93 GB local against a 7.54 GB budget (`usageAtBudget` true); at 22:28
    it was 7.52 GB, under the budget. CS's allocator blocks grew from 4.54 to 4.94 GB while their used bytes fell from
    4.31 to 3.71 GB, so 1.2 GB of the blocks is empty and still held. Live resources are smaller indoors (TriShape VB/IB and
    game textures fell). VRAM Budget logs "over the threshold with no cached cells left to unload". Five game textures
    (`trellis.dds`, `malehead_msn.dds`, ...) already sit in system memory, and `vram.json` counts 8 failed engine texture
    creates.
-   **Cause (hypothesis):** the process is over its local budget, so the OS demotes some allocations to system memory and
    the GPU reads them over PCIe. The empty space CS keeps in its heap blocks is enough to bring it back under. Losing focus
    while another application used VRAM likely lowered the budget or demoted the allocations, and they stay demoted because
    usage never drops under the budget again.
-   **What a fix needs:** give empty allocator blocks back when the process is over budget (the memory leads' area: the heap
    allocator's block trim, not a pass). Confirm with an 8 GB run: fill VRAM from another process while unfocused, then
    refocus and watch `cs.shadow-mask.world.draws` and `usageAtBudget`.
-   **Confidence:** medium (paging fits every slow pass; which allocation was demoted is not visible from the dumps).

## swapchain_create_fail: the startup swap chain replacement fails on an RX 9070 XT

-   **Build/mode:** AE 1.7.104, AMD RX 9070 XT. Native Vulkan (`CommunityShaders.log`, 00:47) and native D3D12
    (`CommunityShaders-dx12.log`, 00:50).
-   **What happens:** at the main menu, `FrameGen::Controller::StepLoadState` asks for a presentation replacement to unload the
    frame generation runtime (request 0 -> 1, same SDR/vsync/tearing config, "DLSS-G load=false FSR-FG load=false").
    `NativeState::ReplacePresentation` releases the swap chain and creates the new one, which fails: Vulkan
    `BasicRHI result 13` (`Failed`, the default mapping, which includes `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`), D3D12
    `result 16` (`AccessDenied`, DXGI's error for a window that already has a swap chain). The D3D12 log has Streamline's
    `We are releasing the SL SwapChain, but the native swap chain still has refcount 3` just before.
-   **Cause (hypothesis):** the old swap chain is still alive when the new one is made. The lab (NVIDIA, the same startup
    replacement in every native run) logs the same Streamline warning with refcount 2 and succeeds, so the remaining refs alone
    are not fatal. One more reference on this machine (an AMD or third-party overlay holding back-buffer refs, or Streamline's
    non-NVIDIA path with only Reflex/PCL loaded) is the likely difference. Not reproducible without the hardware.
-   **Also:** `Upscaling::ApplyHardwareDefaults` logs "XeSS selected (Intel GPU detected via Streamline)" on this AMD card: the
    XeSS branch does not check the vendor.
-   **The hang dump (`CommunityShaders-Hang-20261210-004303`) is a different, earlier session:** the main thread is in the
    CommonLib message box "Failed to find the id within the address library: 106384" from
    `BloodSplatter::CaptureBlock` (`BloodSplatterNative.cpp:172`, `kFlarePoint`) on 1.7.104. **Already fixed by decision 492**
    (`e38c0396e1`, the flare point's 1.7.104 id).
-   **What a fix needs:** on an AMD machine, log the native swap chain's refcount after the release, and the raw
    `VkResult`/`HRESULT` (BasicRHI folds them). Then release whatever holds it before `CreateSwapchain`. Or, if Streamline
    holds it, skip Streamline's swap chain proxy where no frame generation plugin can load (no DLSS-G hardware, FSR-FG off).
-   **Confidence:** low-medium on the mechanism; high that the failure is the second swap chain on the window.

## Runs

No lab runs were made: none of the defects reproduces with the plugins and hardware here.
