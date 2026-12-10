# guest-menu: the startup loading screen's menu scene drew with TAA on

Lead `guestmenu`, 2026-12-10, branch `fix/guest-menu` from 0bfd50cd29 (`feat/render-camera`).

## Defect

`guest+flight-mem` on a stage based on "CS AB panflick2" stopped twice (memflight's `mf-gst`, `mf-gs2`) at frame 167 with a
fatal tap error: "ISSimpleColor (variant 0x0) in a menu's 3D scene (t0 none, into rt85) outside the world chain has no CS pass",
raised at `MenuSteps.cpp:426`. A third run (`mf-gs3`, mismatches non-fatal) did not reach the error at all.

## What differs

Not the config and not a recent commit: timing at startup. In both failing runs the first frame after the intro movie was a
loading screen (`frame kind: kind Bink movie -> loading screen (frame 167)`), and CS's kDataLoaded handling had not run yet
(no `sweep (data loaded)` line before the error). The game's startup data load outlasted the intro, so the engine showed the
loading screen and its model while still loading the data files. Every run that passed (`mf-gs3`, round 1's quick and cellfly
runs) went `Bink movie -> main menu (frame 167)`, with the data loaded about a second before. `guest+taa-ui` on the base build
(`gm-taaui-base`) took the same early-loading path by chance and stopped the same way.

## Cause

Two defects, one under the other.

1.  **The TAA flag was out of CS's reach before kDataLoaded.** CS keeps the engine's TAA flag (ImageSpaceManager +0x1F0 +0x18)
    off while menus draw: the DrawInterface hook in `Hooks.cpp` (the UI point in native mode) calls `Util::SetTemporal(false)`
    around the UI. `SetTemporal` found the TAA shader through `globals::game::imageSpaceManager`, which `globals::OnDataLoaded`
    sets. Before that it was null, `SetTemporal` changed nothing, and the startup loading screen's model drew with the engine's
    flag on (vanilla's value from its INI). UI3DSceneManager::Render (AE 52727) with TAA on fills the TAA mask with
    ISSimpleColor through ImageSpaceFill (AE 0x1414d8190, into render target 0x55, `kTEMPORAL_AA_MASK`) and runs the TAA
    helper (AE 0x1414d88b0). Menus after kDataLoaded never draw these: the flag is off.
2.  **An explicit Render's native step read the wrong targets.** MenuSteps registers the mask step (`taa.ui.mask`, key
    `InOut(0, kTEMPORAL_AA_MASK)`), but `UiSceneKeyOf` keys the draw from `StepSource::DrawTargets`, which for an armed native
    step read the effect's texture list, as base Render binds it. ImageSpaceFill and the TAA helper call the explicit-target
    Render (AE 0x1414f8b00): they set the render target (and the helper's t0) in the shadow state first, and ISSimpleColor's
    texture list is empty. The lookup read no target, the key stayed unknown (variant 0x0), and the step had "no CS pass".

## Fix

-   `Util::TemporalShader` (`Utils/Game.cpp`) reads the engine's `RE::ImageSpaceManager::GetSingleton()`, which the engine makes
    at renderer setup, so the UI's "TAA off" works from the first UI draw. The startup loading screen's menu scene now draws as
    every later menu does: no TAA mask, no TAA forms. This is the cause fix.
-   `ArmedStep` takes `a_boundTargets`, set by `RenderOrNative` for the explicit Render, and `StepSource::DrawTargets` reads such
    a step's targets from the shadow state, as for a captured draw. The menu scene TAA steps can then find their keys when the
    engine draws them.

Native modes share both paths: the UI point calls the same `SetTemporal`, and MenuSteps and StepSource are mode-independent.

Decisions taken without the user: the check stays strict (a menu draw CS cannot key is still a tap error); the fix routes the
loading screen the way CS already draws every other menu (TAA off) rather than adding passes for a state CS never intends.

## Evidence

Stage `guestmenu` (base "CS AB panflick2", 4K: configs with 1080p reference shots "fail" on size only). `run.affinity=2`
makes the startup data load outlast the intro every time, so it forces the failing path.

| Run | Build | Result |
|---|---|---|
| `gm-taaui-base` | base | Bink -> loading screen at 167, data not loaded: the same fatal ISSimpleColor tap error |
| `gm-bonly-aff2` (guest+quick, affinity 2) | key fix only | the mask now finds its step; the next draw, the mask's clear of rt85, has no place: "not declared" fatal. The menu TAA path is not ported past the mask, so the key fix alone does not cure it |
| `gm-quick-aff2` (guest+quick, affinity 2) | both fixes | Bink -> loading screen at 167, data loaded 2.4 s later; no tap error, world reached (size-only fail) |
| `gm-fm3-aff2` (guest+flight-mem, affinity 2) | both fixes | startup loading screen at 167 passed, main menu, world. Crashed 575 frames into the flight in an engine cell-load job (TESWaterForm dtor under BGSNamedNodeAttach via EngineJobs, null read): not this defect |
| `gm-fm1`, `gm-fm4` (guest+flight-mem) | both fixes | passed (both took the main-menu path) |
| `gm-gquick` (guest+quick) | both fixes | size-only fail; the shot looks normal |
| `gm-nvk-quick` (native-vulkan+quick) | both fixes | size-only fail; the shot looks normal |
| `gm-nvk-quick-aff2` (native-vulkan+quick, affinity 2) | both fixes | startup loading screen at 167 drew without a tap error, main menu at 201; the process then ended silently at load-start with no crash log (resolved before f0eb579485, RTSS layer loaded). Unexplained |
| `gm-fm2-aff2` (guest+flight-mem, affinity 2) | both fixes | hung at frame 2 during the intro, RTSS layer loaded: vkDestroySwapchainKHR in RTSSVkLayer64 stuck in the kernel, a kDataLoaded buffer allocation waiting on an NVIDIA driver lock. Stacks in the run folder (`hang-41424-stacks.txt`); reported to the director |

## What is left

-   With TAA on in a loading screen's model (scheme 4), the engine runs the world TAA form, not the UI form, after the mask:
    through the TAA helper with `kMAIN` into the framebuffer, or inside the menu's RenderEndOfFrameEffects when the scene has
    its HDR override (+0xB0). MenuSteps has no step for either. CS keeps TAA off in menus, so neither runs; a mode that wants
    menu TAA would need them.
-   `taa-ui.toml` expects "first ISTemporalAA_UI taken by its step", but the DrawInterface hook turns TAA off while menus draw
    (with or without Upscaling), so the inventory never draws the UI form: the config does not exercise what it describes.
-   Other `globals::game` pointers set at kDataLoaded are null on the startup loading screen as well; none was seen to matter
    here.
