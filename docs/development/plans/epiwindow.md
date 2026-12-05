# epiwindow: the epilogue read window and skipped plugin hooks

Lead epiwindow, 2026-12-04, base 9040685d6 (decision 428), branch feat/epilogue-window. Follows chainhooks.md, whose open
questions 1 and 2 the user decided on 2026-12-04.

## 1. The epilogue read window

**Cause.** Immersive Equipment Displays and Simple Dual Sheath jump from Main::Update's epilogue (AE 36564 +0xC3C, SE 35565
+0x759; 8 bytes over `lea r11, [rsp+0x130]`) into code that writes actor 3D. The epilogue comes after CS's capture and after the
frame-job wait, so with the lane decoupled those writes ran beside the tail's NPC world pass with no read window.

**Fix** (src/Simulation/Lane.cpp):
- `WindowSite::Epilogue`. `Plugins()` turns it on while `ImmersiveEquipmentDisplays.dll` or `SimpleDualSheath.dll` is loaded
  (`Compat::IsLoaded`, as for CBPC and HDT-SMP), and the startup line names it.
- `Tail::LastCall`: a chained thunk on Main::Update's last call (AE +0xC37, id 107306; SE +0x754, id 100571; checked with
  `RequireChainedCall`). It calls on, then opens the window. `MainUpdate` (the entry detour) closes it when Main::Update returns.
  The window covers only the epilogue hooks; the rest of the pass keeps its overlap.
- Nothing opens without a tail (guest, lockstep, or a joined step). Join already closes any open window before it waits.
- The exit report's tail line gains "read windows by site": windows per site, the main thread's waits for writers in flight,
  and the writers that waited for the window (attributed through `g_openSite`).

AE disassembly of the end of Main::Update (BethesdaGhidraScripts exes/skyrim/ae): `+0xC30 mov rcx, [global]; +0xC37 call
0x1414dea40; +0xC3C lea r11, [rsp+0x130]; ...; ret`. SE: `+0x74D mov rcx, [global]; +0x754 call 0x1412f3db0; +0x759 mov rbx, ...`.

## 2. Hooks skipped with CS's skipped calls

A plugin that hooked a call site before CS's thunk was written sits inside the thunk's call, so a skip skips the hook too. The
user's call: skip it, and log once per site with the module's name. `CodeCheck::NoteSkippedHook` logs at install (a warning):
`[port] <site> at <offset> is hooked by <module>; CS skips that call <when>, so the hook <effect>`.
- Lane sites skipped on main-only passes (the lists' clear, StartFrameJobs, trees, WaitForJobTask, projectiles, hazards, casters,
  the ImageSpace block, splatter, interface effects, grid, temp effects, pending projectiles, temp nodes, the process-list
  group): "runs at the simulation rate rather than every pass".
- The player's parts in the frame jobs (Player animation's tail jump, movement queue, NRS player 3D and equips): decoupled
  passes run the engine's functions directly on the main thread, so the hook "runs only in lockstep".
- Native skip sites: DCLF's opcode-only (chained) sites whose thunks skip on some path now use
  `HookSites::RequireSkippingCall` with the condition: Main::Draw's depth pass (native), Main::Draw's first call (native water
  effects), ClearMasks (native), the three shadow mask calls (native / frames DCLF draws them), the shadow caster lights call
  (native), the three screen splatter calls (render graph modes). "does not run then".

Not changed: the skipping sites whose check needs the engine's own target (DCLF `RequireCallTo` sites: group insertions, fades,
room visibility, LOD add-roots, sun registration; CodeCheck/Access exact checks in StealthLights, SideEffects, RenderScene,
WaterEffects; EngineJobs). A hook there is still a conflict (DCLF off, fatal in native and guest). Making those accept a hook
and skip it would be a separate change per site.

## Evidence

- Build: build\Opt (warnings as errors). Stage epiwindow, AE 1.6.1170, with CBPC, HDT-SMP and SSE Display Tweaks (the profile's).
- `1204-201805-epiwindow-native-vulkan-quick-epi-nvk`: native-vulkan+quick with IED and SDS on (`game.mods_on`) and
  `cs.test_chain_hook=true`. Passed; the shot looks right.
  - `[Lane] read windows: CBPC's at Main::Update's entry; HDT-SMP's from the temp effects call to the capture; Immersive
    Equipment Displays' and Simple Dual Sheath's at Main::Update's epilogue`.
  - Exit report, read windows by site: entry 93 (main waited 85 times, 5.1 ms in all; writers waited 515 times, 110 ms),
    temp effects 1, **epilogue 93 (main waited for writers in flight 86 times, 46.0 ms in all; writers waited 360 times,
    31.9 ms in all)**. Writers inside a window: 0. 111 overlapped steps over 112 passes.
  - Item 2: `[simulation lane] the temp effects at 0x646786 is hooked by CommunityShaders.dll; CS skips that call on main-only
    passes, so the hook runs at the simulation rate rather than every pass` (the chain test's hook stands in for a plugin that
    loads first). The run had 1 main-only pass.
- `1204-202106-epiwindow-guest-quick-epi-guest`: guest+quick, same mods and switch. Passed; the shot looks right. Guest has no
  tail, so no window opens (and LastCall is not installed); the skip line is logged as above.
- The epilogue window costs the main thread about 0.5 ms an update in this scene (it opens just after the frame-job wait
  released the tail, while its world pass is running). The entry window costs about 0.05 ms.

## Left

- The epilogue window waits on every update with a tail beside it, whether or not the mods queued work. An API that runs their
  work at the join, or a writer span around it, would remove the window (external-mod-requirements.md).
- The `RequireCallTo` / exact-check skip sites above.
