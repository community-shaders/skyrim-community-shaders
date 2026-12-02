# Mod compatibility

Which SKSE mods work with Community Shaders in each mode, why the ones that break do, and what fixes them. The work is phase 5
of [plans/continuation-2026-12-01.md](plans/continuation-2026-12-01.md). Behaviour already found and described in depth goes
in [known-mod-issues.md](known-mod-issues.md). What a mod would need to add so a CS workaround can go goes in
[external-mod-requirements.md](external-mod-requirements.md).

## Categories

Each mod is placed in one of:

- works everywhere with no change (must work in native);
- works in guest, broken in native;
- broken in guest and native.

Each broken mod also gets one of:

- fixable on CS's side with reasonable work (for example a small lock while the mod is loaded), plus what the mod would need
  to add (such as SceneWriterFramework integration) so the workaround can go;
- fixable that way in guest only, because native's async work would degrade too much (mods doing their own D3D11 work, such
  as SmoothCam's arrow line and Precision's trails);
- not fixable in either mode without degrading CS's render path substantially or an API integration with the mod.

A mod that does not load without CS is "doesn't load on this setup". It is not a CS issue and gets no category.

## Setup

- **Instance:** the AE test instance `C:\Modding\MO2`, game 1.6.1170, profile Default. The archives are in
  `C:\Users\matth\Downloads\mods`.
- **Mods:** each one has its own MO2 folder named `Compat - <mod>`. They are disabled in the Default profile, so the normal
  tests' mod list and plugins.txt do not change. A run turns them on with `game.mods_on`. Their plugins go into the lab slot's
  plugins.txt after the profile's own, for that run only, with masters first (tools/cs-test/README.md, "Lab").
- **Already installed (not duplicated):**
  - Address Library (AE all-in-one, with 1.6.1170), PapyrusUtil, ConsoleUtilSSE NG, CBPC, HDT-SMP, RaceMenu, Improved
    Camera, Start On Save, Engine Fixes and SSE Display Tweaks are enabled in the profile.
  - SkyUI 6.11 is a disabled MO2 mod, "SkyUI", from the same archive. The batches use that folder.
  - SmoothCam 1.8.1 is also a disabled MO2 mod, "SmoothCam". **Trap:** that folder holds the 1.7.99+ build. On 1.6.1170 it
    stops the game at load with a message box ("Unsupported address library format: 2"). Use "Compat - SmoothCam" (the
    FOMOD's "AE, Pre-1.7.99" build); no cs-test config turns on the old folder.
- **Configs:** each batch's config turns its mods on and exercises them. Compose it with a mode: `guest+compat-render`,
  `native-vulkan+compat-actors`, `d3d11+compat-menus`, `native-d3d12+compat-render`.
  - `compat-render`: bandits, an iron sword swung, a bow drawn, aimed and shot, a coc into Dragonsreach.
  - `compat-actors`: a sword sheathed and drawn, a walk forward and back, bandits, faces, swings, Dragonsreach.
  - `compat-menus`: the inventory, magic, map, journal and console menus with bandits fighting, Dragonsreach, the wait menu.
  The `attack` step (`<left|right>[,<hold seconds>]`) presses the hand's attack button for what it holds.
- **Load check without CS:** `run compat-<batch> --stage <any stage> --set build.cs_off=true`. The slot gets no Community
  Shaders and no DXVK. The run passes when the game is still running 60 s after data-loaded. It names any message box the
  game shows before that. Every plugin's log goes into `<run>\skse\`. SKSE's own `skse64.log` is shared by runs that start
  together, so run load checks one at a time.
- **Not run:** Nemesis or Pandora. Precision, True Directional Movement and Animated Armoury ship behaviour files that
  need one. The plugins load and run without them, but some animations (Precision's colliders, TDM's directional sets, the
  whips) are missing. Nothing here was downloaded.

## Mods

Load check: with CS off, the 2026-12-02 runs (`C:\Modding\CS-AB\runs\1202-0528*-csoff*`, `*-csoff2`, `*-nojc*`, `*-bis-*`).
"Loads" means SKSE's "loaded correctly", the mod's own log written, and the game alive 60 s into the save.

| Mod | Version | Archive | MO2 folder | Plugins | Load check, CS off | Batch |
|---|---|---|---|---|---|---|
| SmoothCam | 1.8.1 (AE, Pre-1.7.99 build) | SmoothCam 41252 1.8.1 | Compat - SmoothCam | SmoothCam.esp | loads | render |
| Precision | 2.0.6 | Precision 72347 2.0.6 | Compat - Precision | Precision.esp | loads | render |
| TrueHUD | 1.1.10 | TrueHUD 62775 1.1.10 | Compat - TrueHUD | TrueHUD.esl | loads | render, actors |
| Detection Meter | 1.11 + AE support 1.11AE | Detection Meter-v1.11, Detection Meter AE Support | Compat - Detection Meter | - | loads | render |
| Compass Navigation Overhaul | 2.2.0 | Compass Navigation Overhaul-74484-2-2-0 | Compat - Compass Navigation Overhaul | - | loads | render |
| Infinity UI | 2.0.3 | Infinity UI-74483-2-0-3 | Compat - Infinity UI | - | loads | render |
| moreHUD | 5.4.9.0 | moreHUD for SE and AE 12688 5.4.9.0 | Compat - moreHUD | AHZmoreHUD.esp | loads (needs SkyUI) | render |
| dMenu | 1.2.1 | dMenu-97221-1-2-1 | Compat - dMenu | - | loads | render |
| imGui Icons | 1.2.0 | imGui Icons-114790-1-2-0 | Compat - imGui Icons | - | files only | render |
| Better Third Person Selection | 0.9.0 | Better Third Person Selection 64339 0.9.0 | Compat - Better Third Person Selection | BetterThirdPersonSelection.esp | loads (warns: no MCM settings file) | render |
| FLICK | 1.4.0 | FLICK NG 181603 1.4.0 | Compat - FLICK | - | loads | render |
| Simple Wearable Lanterns | Remastered v1 | Simple Wearable Lanterns - Remastered-132196 | Compat - Simple Wearable Lanterns | QwibNewLanterns.esp | plugin loads | render |
| DynDOLOD DLL | 2.45 (SKSE plugin for 1.6.1170) + scripts 2.82 | DynDOLOD DLL SE - SKSE64 Plugin - SSE 1.6.1170, DynDOLOD DLL SE - Scripts | Compat - DynDOLOD DLL | - | loads (idle: no DynDOLOD output installed) | render |
| Immersive Equipment Displays | 1.7.4 | Immersive Equipment Displays for 1.6.629 and newer | Compat - Immersive Equipment Displays | - | loads (logs no FNIS_aa2.pex) | actors |
| Simple Dual Sheath | 1.5.9 | Simple Dual Sheath for 1.6.629 and newer 50049 1.5.9 | Compat - Simple Dual Sheath | - | loads | actors |
| Animated Armoury | 2.3 (DAR version) | Animated Armoury-35978-2-3 | Compat - Animated Armoury | NewArmoury.esp | plugin loads; DAR animations through OAR | actors |
| Open Animation Replacer | 3.2.1 | Open Animation Replacer 92109 3.2.1 | Compat - Open Animation Replacer | - | loads | actors |
| Animation Motion Revolution | 1.5.3 | Animation Motion Revolution-50258-1-5-3 | Compat - Animation Motion Revolution | - | loads | actors |
| Animation Queue Fix | 1.0.2 | Animation Queue Fix 82395 1.0.2 | Compat - Animation Queue Fix | - | loads | actors |
| True Directional Movement | 2.3.1 | True Directional Movement 51614 2.3.1 | Compat - True Directional Movement | TrueDirectionalMovement.esp | loads (optional APIs absent) | actors |
| Expressive Facegen Morphs | 1.0 | Expressive Facegen Morphs SE-35785-1-0 | Compat - Expressive Facegen Morphs | Expressive Facegen Morphs.esl | plugin loads | actors |
| High Poly Head | 1.4 | High Poly Head v1.4 (SE) | Compat - High Poly Head | High Poly Head.esm | plugin loads | actors |
| NPC AI Process Position Fix | 1.1.3 | NPC AI Process Position Fix - NG 69326 1.1.3 | Compat - NPC AI Process Position Fix | - | loads | actors |
| Actor Limit Fix | 9 (AE) | Actor Limit Fix - Anniversary Edition-32349-9 | Compat - Actor Limit Fix | - | loads | actors |
| Skyrim Souls RE | 3.2.0 | Skyrim Souls RE - Unpaused Menus 27859 3.2.0 | Compat - Skyrim Souls RE | - | **crashes on this setup** (below) | menus |
| Papyrus Tweaks | 4.2.1 | Papyrus Tweaks 4.2.1 77779 | Compat - Papyrus Tweaks | - | loads | menus |
| powerofthree's Tweaks | 1.18.0 (1.6.1170 build) | powerofthree's Tweaks 51073 1.18.0 | Compat - powerofthree's Tweaks | - | loads | menus |
| Scrambled Bugs | 21 (AE) | Scrambled Bugs - Anniversary Edition-43532-21 | Compat - Scrambled Bugs | - | loads | menus |
| JContainers | 4.3.2 | JContainers SE 16495 4.3.2 | Compat - JContainers | - | **not loadable on this setup: needs a 1.6.1170 build (4.2.x)** | menus (left out) |
| MCM Helper | 1.6.3 | MCM Helper 53000 1.6.3 | Compat - MCM Helper | MCMHelper.esp | loads (needs SkyUI) | menus |
| SkyUI | 6.11 | SkyUI-12604-6-11 | SkyUI (existing) | SkyUI_SE.esp | loads | render, menus |
| Keyword Item Distributor | 4.1.0 (1.6.1170 build) | Keyword Item Distributor (SE AE) 55728 4.1.0 | Compat - Keyword Item Distributor | - | loads | menus |
| Spell Perk Item Distributor | 7.3.3 | Spell Perk Item Distributor 36869 7.3.3 | Compat - Spell Perk Item Distributor | - | loads | menus |
| SkyPatcher | 8.0.1 | SkyPatcher 106659 8.0.1 | Compat - SkyPatcher | - | loads (no patch folder: idle) | menus |
| MergeMapper | 1.6.2 | MergeMapper 74689 1.6.2 | Compat - MergeMapper | - | loads (no zMerge merges: idle) | menus |

PLANCK (VR only) is left out.

**FOMOD choices.** The minimal set for AE 1.6.1170:

- SmoothCam: "SmoothCam AE, Pre-1.7.99" (1.6.629 to 1.6.1179) and the ESP.
- KID, powerofthree's Tweaks: "SSE/AE v1.6.1170" and Required.
- MCM Helper: "Skyrim Special Edition" (the SE/AE DLL), ESL and loose files.
- Precision: compatibility "None".
- High Poly Head: "BSA Only", "Special Edition", face morphs "Expressive Facegen Morphs" (the batch has EFM). No facial
  animations, hair or fixes.
- NPC AI Process Position Fix: the DLL and INI, no patches.
- Detection Meter: the v1.11 archive with the AE support archive's DLL over it.
- DynDOLOD DLL: the 1.6.1170 SKSE plugin and the scripts archive in one folder.
- The archives' stale `.log` files (Actor Limit Fix, Scrambled Bugs) are left out.

**JContainers.** SKSE disables JContainers64.dll ("incompatible with current version of the game") and shows a message box
that stops the game. The menus batch runs without it until a 1.6.1170 build is installed.

**Skyrim Souls RE.** With CS off and only Skyrim Souls RE on, the game crashes about 11 s after start. This happens on every
run (`*-bis-souls`, `*-nojc*`). The game calls into unmapped memory (0x7FF5D98D6F7D) from SkyrimSE.exe+0646995 (AE 36564
+0xAF5, under 36774 and Main::Update). HDT-SMP's `MainHooks::Update` is on the stack. The other menus mods load without it
(`*-bis-rest`, `*-bis-b`). The menus lead should find which profile mod it clashes with (HDT-SMP, Engine Fixes, SSE Display
Tweaks and Improved Camera are the likely ones) before any CS verdict.

## CS's side: src/Compat

`src/Compat/Compat.h` is the registry. `Compat::Detect()` runs at SKSE's kPostLoad and records which known mods are loaded,
by DLL. `Compat::IsLoaded(Compat::Mod::...)` answers from any thread. The log line is `[Compat] known mods loaded: ...`. Each
mod's workaround goes in its own file in `src/Compat/` and reads `IsLoaded` there.

### Candidates to move into src/Compat

These mod checks are spread across CS today. The batch leads move the ones their mods touch:

- `src/Simulation/Lane.cpp` (`Free()`): the free publication's read windows for CBPC (`cbp.dll`) and HDT-SMP (`hdtSMP64.dll`).
- `src/Features/DrawcallLimitFix/Core/Gpu/WriterPublish.cpp`: the same two DLLs, logged at install.
- `src/Simulation/Physics.cpp` (data loaded): the Havok async block list, `cs.havok_async_block` / `CS_HAVOK_ASYNC_BLOCK`,
  default `Precision.dll;activeragdoll.dll;SmoothCam.dll;TrueDirectionalMovement.dll`. While one is loaded, async acts as
  queue.
- `src/Simulation/PhysicsCost.cpp`: Improved Camera (`ImprovedCameraSE.dll`) for the lease wait.
- `src/Features/DrawcallLimitFix/Integrations/ImprovedCamera/`: DCLF's Improved Camera integration (late poses, hidden
  parts), and its native-mode issues in [known-mod-issues.md](known-mod-issues.md).
- `src/Features/SkySync.cpp`: EVLaS (`EVLaS.dll`).
- `src/Features/TreeWind.cpp`: K747's LOD wind (`K747_LodWind.dll`).
- `src/Features/Upscaling/ExternalLimits.cpp`: SSE Display Tweaks (`SSEDisplayTweaks.dll`), its frame-rate limit.
- `src/Features/WetnessEffects.cpp`: Splashes of Storms (`po3_SplashesOfStorms.dll`).
- `src/Utils/Moon.h`: po3's Moon mod (`po3_MoonMod.dll`).
- `src/XSEPlugin.cpp` (kPostPostLoad): Flat Map Markers (`FlatMapMarkersSSE.dll`).
- `src/Features/Effects11/ENBExtender.cpp`: KiENBExtender and KiLoader.

Not candidates: checks for tools rather than mods (RenderDoc, usvfs, Steam, dxcompiler, NVPerf), and HorizonFix's check for
its own companion DLL.

## Findings

None yet. Each batch lead adds a section per mod: modes tested, category, cause, approach, and the decision-log line.
