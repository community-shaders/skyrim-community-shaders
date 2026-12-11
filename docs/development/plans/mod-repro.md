# mod-repro: three user reports tied to other plugins (2026-12-10)

Lead `modrepro`, branch `fix/mod-repro` from `1f3963580c` (decision 519). Follows `plans/test4-issues.md` (decision 518). The
mods came from the user (`Downloads\test_mods`), each extracted into its own scratch folder and copied into a lab-only MO2
folder (`Compat - Hitch Hunter`, `Compat - Bobbing Framework`, `Compat - CinematicDoF Standalone`). The user's profile never
enables them: runs turn them on with `game.mods_on`, cs-test's existing run-only mechanism. Config `tools/cs-test/configs/
mod-repro.toml`: one load, shots, `coc whiterun`, `coc riverwood`, `coc whiterun`, exit.

Baselines ran on stage `shaderblob` (f444a7b55b, the same code as this base); fixes on stage `modrepro`.

## colorgrading_crash: HitchHunter patches the device handle's vtable

- **Repro:** yes. `native-vulkan+mod-repro` with HitchHunter (`modrepro-hitch0`) crashed at the first load without a
  CrashLogger stack; before it, six `CreateShaderResourceView ... failed` tripwire lines from CS (`CreateResources` of
  LandscapeSeamsFix, ColorGrading-type setups) and from the game (AE 77538+0x2d7, 77299+0x160).
- **Cause (confirmed):** HitchHunter's render gate writes its own functions into slot 5 (`CreateTexture2D`,
  `HitchHunter.dll+0x600b0`) and slot 3 (`CreateBuffer`, `+0x5f8a0`) of CS's `DeviceHandle` vtable and forwards to the
  original. Every call through the slot then returns into HitchHunter, so `ForeignDraws::NativeDevice` judged CS's and the
  game's creates as HitchHunter's and made them on the side device (DXVK); the next view on the engine device got a non-handle
  and failed. CreateBuffer has a second layer: CS's own `EngineBuffers` detour sits on the method and names its return
  address (inside HitchHunter's patch) as the `OuterCaller`, which the first fix attempt missed (`modrepro-hitch1..4`, one
  LandscapeSeamsFix buffer SRV still failing; a stack dump showed the CS detour between the patch and the handle).
- **Fix (general):** the first registration of each handle class keeps a copy of its vtable. `Tripwire::Detail::
  ThroughPatches` checks whether a caller outside CS and the game lies inside the function that a patched device or context
  slot (or an inline detour on CS's method there) leads to; if so, the caller is the next frame up the stack, the patch's own
  caller. Handle methods (`TW_DEVICE_SITE`, `TW_CONTEXT_SITE`, `TW_FOREIGN`, `TW_TRIP_CONTEXT`, `CreateTexture2D`,
  `OMSetRenderTargets`, `ClearState`) and `OuterCaller` judge by it. A plugin's own call through its own patch stays its own
  (its caller frame is its own code). It applies to any plugin that vtable-patches or detours the handles; the stack walk only
  runs for a foreign caller inside a patch. Logged once per slot: `[ORG] tripwire: ID3D11Device vtable slot 5 leads to
  HitchHunter.dll+0x600b0 ...`.
- **Evidence:** `modrepro-hitch5` passed, four shots, no failed view, both slots logged (slot 3's first caller was the game's
  TriShapeFromMemory, so game geometry had been going to DXVK too).
- **Left:** `ColorGrading::SetupResources` (and every post-processing sub-feature using `Buffer.h` wrappers) still throws
  `DX::com_exception` through to the crash handler when a create fails; the fix removes this trigger, not that weakness.
  The patch scan walks the device and context slots (~150) for each foreign call from inside a function with unwind data;
  cheap, but could be cached if a profile shows it.

## dxvk_game_blackscreen: CinematicDoF's copy into kMAIN in guest

- **Repro:** yes. `guest+mod-repro` with CinematicDoF (`modrepro-cdof0`): every shot is black with the HUD drawn; the log has
  `CopySubresourceRegion(... "Engine::kMAIN" ...) from CinematicDoFStandalone.dll+0x24f59 ... forwarded`.
- **Cause (confirmed):** the call at `+0x24f59` (and `+0x2640e`, the same shape) is `CopySubresourceRegion(dst = an engine
  render target from the renderer's data, ..., src = the plugin's own texture [state+0x238])`: the DoF result copied back into
  `kMAIN`. In guest a foreign copy is forwarded to DXVK's immediate context at once, while the plugin's dispatches go to its
  deferred context and run at the present, so `kMAIN` received a texture the effect had not written yet (black).
- **Fix (general):** in guest, another plugin's `CopyResource`, `CopySubresourceRegion`, `UpdateSubresource` or
  `GenerateMips` whose destination is a tripwire handle (engine or CS) is dropped and logged once per site
  (`TW_FOREIGN_GUEST_WRITE`), matching guest's existing drop of such plugins' clears of handles and native's drop of any call
  naming a handle. Reads from handles stay forwarded. Recording the copy on the plugin's deferred context was considered: it
  would run at the present, after the graph's frame used `kMAIN`, so the effect would still not show and the write would land
  in the next frame's target. The DoF effect does not apply in guest (nor in native); the world renders.
- **Evidence:** `modrepro-cdof2` passed, shots normal (mean luma 92-105 against near 0 in `cdof0`), the drop logged.
- **DXVK:** no DXVK change.

## crash_coc_whiterun: BobbingFramework's present hook on the render thread

- **Repro:** not reproduced. `native-vulkan+mod-repro` with BobbingFramework (`modrepro-bob0`) passed: the lab has no Bobbing
  configs (`Loaded 0 Bobbing Configs`), so its update does little, and the race needs the user's load. The cause is confirmed
  from the user's stack and the plugin: its PDB names `Hooks::DrawHook::thunk(unsigned int)` at `+0x4ca0`, and
  `InstallHooks` writes a call at Address Library 75461/77246 + 0x9, Renderer::End's frame-timer call. In `bob0` CS logged that
  hook and called it through on the render thread.
- **Fix (general, no locks):** `RenderThread::PresentHooks`. Before each routed render's End the render owner takes the call
  at End+0x9: it goes to CS's `EndCall`, and whatever the site held (the chain of other plugins' hooks) is kept. On the render
  thread `EndCall` starts the timer only. The game thread runs the kept hooks at the routed update's end (`RunPresentHooks`,
  from `Publication`'s routed update, before the publish), where Main::DrawFrame calls End in plain D3D11; the timer's start
  is detoured to do nothing during that run, so it still runs once a frame on the render thread. Their D3D11 work goes to the
  game thread's deferred context (ForeignDraws), composited at a present, as the main-thread menus already are. An End on
  another thread (Main::DrawFrame when the render thread is parked, the loading screen, an inline interface render) runs the
  hooks in place. A plugin that hooks the site later is taken at the next render; its hook leads on to `EndCall`, which goes
  on to the target before it. The hook list is append-only atomics; the site is rewritten only by the render owner, the one
  thread running End.
- **Evidence:** `modrepro-bob2` passed: `Renderer::End's timer call is hooked by BobbingFramework.dll+0x4ca0 ...` and
  `1 hook target(s) run on the game thread (12400)`, the thread that started the render thread. Regression check
  `native-vulkan+compat-imgui` (`modrepro-imgui`) passed: Open Animation Replacer's hook moved to the game thread and its
  editor shows in the `oar` shot.
- **Left:** a repeat of the user's coc with Bobbing configs; the ImGui plugins' frames now follow the game update rate.

## Held for review (mod-specific)

Nothing. No module-name checks, per-mod hooks or settings were added.

## Runs kept

`1210-225611-shaderblob-native-vulkan-mod-repro-modrepro-hitch0`, `...-modrepro-hitch5`, `1210-225611-shaderblob-guest-
mod-repro-modrepro-cdof0`, `...-modrepro-cdof2`, `...-modrepro-bob0`, `...-modrepro-bob2`, `...-compat-imgui-modrepro-imgui`.
