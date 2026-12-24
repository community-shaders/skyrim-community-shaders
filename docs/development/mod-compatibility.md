# Mod compatibility

Which SKSE mods work with Community Shaders in each mode, why the ones that break do, and what fixes them. Behaviour already found and described in depth goes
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

- **Instance:** the AE test instance (`CS_TEST_MO2`), game 1.6.1170, profile Default. The archives are kept
  outside the instance, in a downloads folder.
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

Load check: with CS off, the 2026-12-02 runs (`<root>\runs\1202-0528*-csoff*`, `*-csoff2`, `*-nojc*`, `*-bis-*`).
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
| FLICK | 1.10.1 (1.4.0 in the render batch) | FLICK NG 181603 1.10.1 | Compat - FLICK | - | loads | render, imgui |
| Feet of Skyrim | 6 (IK on FLICK) | Inverse Kinematics - Feet of Skyrim 184979 6 | Compat - Feet of Skyrim | - | not run with CS off | imgui |
| SKSE Menu Framework | 3.24 | SKSE Menu Framework 120352 3.24 | Compat - SKSE Menu Framework | - | not run with CS off | imgui |
| OBody NG | 5.3.1 | OBody NG 77016 5.3.1 | Compat - OBody NG | OBody.esp | not run with CS off | imgui |
| Wheeler | 1.2 | Wheeler-97345-1-2 | Compat - Wheeler | - | not run with CS off | imgui |
| Improved Alternate Conversation Camera | 1.2.0 (AE) | Improved Alternate Conversation Camera AE 68210 1.2.0 | Compat - Improved Alternate Conversation Camera | ImprovedAlternateConversationCamera.esp | not run with CS off | conversation-camera |
| Simple Wearable Lanterns | Remastered v1 | Simple Wearable Lanterns - Remastered-132196 | Compat - Simple Wearable Lanterns | QwibNewLanterns.esp | plugin loads | render |
| DynDOLOD DLL | 2.45 (SKSE plugin for 1.6.1170) + scripts 2.82 | DynDOLOD DLL SE - SKSE64 Plugin - SSE 1.6.1170, DynDOLOD DLL SE - Scripts | Compat - DynDOLOD DLL | - | loads (idle: no DynDOLOD output installed) | render |
| SkyLine | 1.5.1 | SkyLine 197611 1.5.1 | SkyLine (disabled; turned on by hand) | - | not run | render |
| Immersive Equipment Displays | 1.7.4 | Immersive Equipment Displays for 1.6.629 and newer | Compat - Immersive Equipment Displays | - | loads (logs no FNIS_aa2.pex) | actors |
| Simple Dual Sheath | 1.5.9 | Simple Dual Sheath for 1.6.629 and newer 50049 1.5.9 | Compat - Simple Dual Sheath | - | loads | actors |
| Animated Armoury | 2.3 (DAR version) | Animated Armoury-35978-2-3 | Compat - Animated Armoury | NewArmoury.esp | plugin loads; DAR animations through OAR | actors |
| Open Animation Replacer | 3.2.1 | Open Animation Replacer 92109 3.2.1 | Compat - Open Animation Replacer | - | loads | actors, imgui |
| PGLite | 2.5.0 | PGLite 195287 2.5.0 | Compat - PGLite | - | loads | imgui |
| Animation Motion Revolution | 1.5.3 | Animation Motion Revolution-50258-1-5-3 | Compat - Animation Motion Revolution | - | loads | actors |
| Animation Queue Fix | 1.0.2 | Animation Queue Fix 82395 1.0.2 | Compat - Animation Queue Fix | - | loads | actors |
| True Directional Movement | 2.3.1 | True Directional Movement 51614 2.3.1 | Compat - True Directional Movement | TrueDirectionalMovement.esp | loads (optional APIs absent) | actors |
| Expressive Facegen Morphs | 1.0 | Expressive Facegen Morphs SE-35785-1-0 | Compat - Expressive Facegen Morphs | Expressive Facegen Morphs.esl | plugin loads | actors |
| High Poly Head | 1.4 | High Poly Head v1.4 (SE) | Compat - High Poly Head | High Poly Head.esm | plugin loads | actors |
| NPC AI Process Position Fix | 1.1.3 | NPC AI Process Position Fix - NG 69326 1.1.3 | Compat - NPC AI Process Position Fix | - | loads | actors |
| Actor Limit Fix | 9 (AE) | Actor Limit Fix - Anniversary Edition-32349-9 | Compat - Actor Limit Fix | - | loads | actors |
| Skyrim Souls RE | 3.2.0 | Skyrim Souls RE - Unpaused Menus 27859 3.2.0 | Compat - Skyrim Souls RE | - | **doesn't load on this setup: its Main::Update hook is one byte off on 1.6.1170** (below) | menus (left out) |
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
| CinematicClash | 1.0.2 | CinematicClash 1.0.2 | Compat - CinematicClash | - | loads (needs Open Animation Replacer) | compat2 |
| FLICK | 1.11.1 | FLICK 181603 1.11.1 | Compat - FLICK 1.11.1 | - | loads | compat2 |
| Magelight UI | 1.12.5 | MagelightUI 1.12.5 | Compat - MagelightUI | - | loads | compat2 |
| Media Keys Fix | 1.0.2 | Media Keys Fix 92948 1.0.2 | Compat - Media Keys Fix | - | loads | compat2 |
| Prisma UI | 1.5.1 | Prisma UI 148718 1.5.1 | Compat - Prisma UI | - | loads (idle: no mod uses it) | compat2 |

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

**Skyrim Souls RE.** 3.2.0 crashes about 11 s after start with CS off, as the only added mod, on every run. The game calls
into unmapped memory from SkyrimSE.exe+0646995 (AE 36564+0xAF5, in Main::Update). The mod's own hook table
(`SkyrimSoulsRE.log`, "Call/branch hooks", `MenuProcessing.cpp:59`) writes its call at 36564+0xAF1 (0x140646991). The
`CALL UI::AdvanceMenus` there starts at +0xAF0, so the patch lands one byte inside it and the game jumps to a garbage target
at a fixed offset from the exe base. Nine more call hooks in that table log garbage "original" targets, so the build's offsets do
not match 1.6.1170. It is not a clash: the crash is the same with HDT-SMP off (`1202-071459-*-souls-nohdt`), with SSE Display
Tweaks off (`1202-071557-*-souls-nodt`), and with Skyrim Engine Telemetry on or off. Turning Engine Fixes off only adds the
mod's own warning box (`1202-071617-*-souls-noef`). It needs a Skyrim Souls build that supports 1.6.1170; until then the
menus batch runs without it.

## CS's side: src/Compat

`src/Compat/Compat.h` is the registry. `Compat::Detect()` runs at SKSE's kPostLoad and records which known mods are loaded,
by DLL. `Compat::IsLoaded(Compat::Mod::...)` answers from any thread. The log line is `[Compat] known mods loaded: ...`. Each
mod's workaround goes in its own file in `src/Compat/` and reads `IsLoaded` there.

### Candidates to move into src/Compat

These mod checks are spread across CS today. The batch leads move the ones their mods touch:

- Moved (actors batch), detection through the registry; the workarounds stay where they are:
  - `src/Simulation/Lane/Lane.cpp` (`Free()`): the free publication's read windows for CBPC (`cbp.dll`) and HDT-SMP (`hdtSMP64.dll`).
  - `src/SceneRenderer/Gpu/WriterPublish.cpp`: the same two, logged at install.
  - `src/Simulation/Lane/Physics.cpp` (data loaded): the mods whose use of the Havok world is not checked are `Compat::UncheckedHavokMods()` (PLANCK;
    SmoothCam, True Directional Movement and Precision left it, see the render and actors findings and `src/Compat/Precision.cpp`). While one is loaded,
    every lane step runs inside its pass: the main rate falls, and the combination is not tested.
  - `src/Simulation/Lane/PhysicsCost.cpp`: Improved Camera for the lease wait.
- Moved (render batch), now `Compat::IsLoaded`: Improved Camera in `src/Simulation/Lane/PhysicsCost.cpp` and in DCLF's
  `Integrations/ImprovedCamera/`, EVLaS in `src/Features/SkySync.cpp`, K747's LOD wind in `src/Features/TreeWind.cpp`, SSE
  Display Tweaks in `src/Features/Upscaling/ExternalLimits.cpp`, Splashes of Storms in `src/Features/WetnessEffects.cpp`, po3's
  Moon mod in `src/Utils/Moon.h`, Flat Map Markers in `src/XSEPlugin.cpp`. Their workarounds stay where they are: each is part
  of its feature.
- Left: `src/Features/Effects11/ENBExtender.cpp` (KiENBExtender and KiLoader). It needs their module handles to patch imports,
  and its KiLoader prompt hook must be in place before kPostLoad, when the registry is filled.

Not candidates: checks for tools rather than mods (RenderDoc, usvfs, Steam, dxcompiler, NVPerf).

## Native input and motion interpolation

What native mode changes for mods that read input or move objects ([render-thread.md](render-thread.md),
"Presentation interpolation" and "The input thread"). Guest and D3D11
are unchanged.

**The mouse.**
- Native reads the mouse on CS's input thread with Raw Input (a message-only window, `RIDEV_INPUTSINK`, without
  `RIDEV_NOLEGACY`, so `WM_MOUSEMOVE` and the cursor still work). The game's own mouse read is served from the thread's counts,
  so the engine never acquires its DirectInput mouse.
- A process has one Raw Input target per device class. A mod that calls `RegisterRawInputDevices` for the mouse takes it from
  CS's thread. The thread takes it back once a second (logged once per taker's window class); after 3 losses in a minute, or if
  registering fails, it switches to reading the game's DirectInput mouse at 1 kHz for the session. The mod then gets nothing
  between CS's retakes, or nothing at all once CS has fallen back and DirectInput's own acquire holds the registration.
- A mod that reads the mouse through its own DirectInput device: its `Acquire` registers DirectInput's hidden window and takes
  the registration the same way. Non-exclusive background devices still read while acquired; CS retakes and may fall back as
  above.
- A mod that hooks the game's mouse state (`BSWin32MouseDevice`'s `dInputNextState`, the input events built from it, or
  `PlayerControls` / `LookHandler`) sees the same counts, wheel and buttons as before: CS fills the state where DirectInput did.
  A hook on `BSDirectInputManager::GetDeviceState` for the mouse no longer runs for it (CS's call thunk replaces that call).
- Camera Latency Fix's "Read the Mouse With Raw Input" (on by default) turned off makes the thread read the DirectInput mouse
  from the start. That is the setting for a mod that needs the mouse's Raw Input for itself. Keyboard stays on DirectInput.
- The cursor: the thread confines it to the game window with `ClipCursor` while the game is in the foreground, the cursor is
  hidden and the game is not paused, as DirectInput's exclusive mode did. A mod that calls `ClipCursor` itself is overridden
  within 5 ms while those hold; it is released on focus loss, pause and exit.
- The gamepad: XInput is read every 1 ms with `XInputGetState`, which consumes nothing, so the game and other mods read it as
  before.

**Moving objects (Motion Interpolation, on by default).**
- A render draws each source one of its own periods late, blended between its last two completed samples: the player, the camera
  position and first person on the main passes, everything the simulation lane writes on lane steps. A mod that writes a
  transform (a node's local or world, an actor's position) is seen at its next capture and drawn blended toward it over one
  period. Its write is shown one period later than without interpolation.
- A move of more than 1024 units between two samples, a rotation step over about 75 degrees, or a new owner of the row draws the
  new place at once. A scripted move under 1024 units (`SetPosition`, `MoveTo`, a mod's own short teleport) slides over one period
  instead of popping. A SceneWriterFramework discontinuity flag for those writers is the planned fix.
- A mod that reads where something is drawn (world-to-screen markers, a 3D crosshair) and uses the newest engine transform is
  ahead of the drawn body by up to one period. HUD markers drawn by CS stay on the newest camera.
- Mods that draw with D3D11 or read the engine's camera matrices see the engine's newest camera, not the blended one.
- Turning Motion Interpolation off (Advanced, Simulation Lane) draws every source at its newest sample again.

## ImGui overlays of other plugins

Config `compat-imgui` (Open Animation Replacer's editor on Insert, PGLite's welcome text and its menu on F8). Both draw with
imgui_impl_dx11 on the engine's device and read their keys at the device poll's input dispatch (67315 / 68617 +0x7B), so the
config presses them with `dikey`, which calls that dispatch. In guest, `presentshot` saves the back buffer at the present, which
is what the window shows, and the ordinary `shot` reads the frame before the overlays. In native Vulkan, `shot` shows them (CS's
ImGui frame draws them) and `presentshot` saves the overlay texture alone.

- **Where they draw.** OAR (like dMenu) draws in its hook on Renderer::End's timer call (75461 / 77246 +0x9), on the render
  thread. PGLite draws from the main thread, in its redirect of Main::DrawFrame's interface draw. OAR takes the device and
  context in its hook on the device-creation call in Renderer::Init (77226 +0x275).
- **Guest (works).** `Tripwire::ForeignDraws` (src/EnginePorts/Tripwire/ForeignDraws.h) sends any context call from
  code outside CS and the game to a DXVK deferred context of the calling thread, with handles unwrapped, and keeps it out of
  the engine's binds. Each list starts on CS's overlay target; an engine render target bound by the plugin becomes the overlay.
  A thread's list ends at its frame boundary (its present, or the game update's end on the main thread). The present runs each
  thread's latest list into the overlay and blends it over the back buffer after the frame copy (SDR, PQ at the UI's nits when
  HDR is on, or scRGB). A main-thread menu stays on screen while the render thread presents faster than the game updates.
  `CS_FOREIGN_DRAWS=0` turns it off.
  - Guest wraps the device and context inside device creation (a detour on 75589 / 77396), so a plugin that reads them right
    after that call, as OAR does, gets the handles. Wrapped later, OAR drew on DXVK's own context, under the frame copy.
  - CS's detours on the handles' methods put CS's return address between the plugin and the handle. Each names the real caller
    (`ForeignDraws::OuterCaller`): EngineConstants' constant-buffer and ClearState detours, EngineHooks' shader, input layout and
    sampler creates, the CreateBuffer detours of EngineBuffers and Hooks.cpp, Globals' Map, Unmap and UpdateSubresource, the
    texture census and HDR Display's OMSetBlendState. Without it a plugin's constant buffers were not forwarded and nothing drew.
    A new CS detour on a handle method needs the same.
- **Native (works on Vulkan and D3D12).** Plugins get a side D3D11 device on native's own device and graphics queue, one file
  per backend under src/EnginePorts/Tripwire/ForeignDraws/ (`SideDevice.h`). No second GPU device and no cross-API
  interop.
  - Vulkan (`SideDeviceVulkan.cpp`): DXVK adopts native's VkDevice and graphics queue (`dxvkCreateDeviceOnVkDevice` in CS's DXVK
    fork, `Native::DescribeDeviceForDxvk`), under native's queue lock. No native D3D11, so it works the same under Proton.
  - D3D12 (`SideDeviceD3D12.cpp`): D3D11On12 on native's ID3D12Device and graphics queue (`Native::DescribeDeviceForD3D11On12`).
    It ships with Windows; vkd3d-proton has none, so on Linux this needs native Vulkan. The file builds outside unity batches:
    d3d11on12.h brings the Windows SDK's d3d12.h, which clashes with DirectX-Headers'.

  The device handle sends a plugin's
  creates there, and the context handle sends its binds and draws to ForeignDraws' deferred contexts on it. Its copies, updates,
  maps and queries go to the side immediate context, or into the plugin's list when work before them still waits for a present.
  A write into an engine texture is dropped. Draws into a plugin's own textures run exactly once. At native's present the lists
  run into the overlay target, which is copied with straight alpha into one of three ring textures. Ring textures stay in the
  state both sides use them in, so native reads them as they are: on Vulkan DXVK rests them in GENERAL (`ImportDxvkImage`); on
  D3D12 native makes them with simultaneous access in the common state and D3D11On12 wraps them, acquired only around the
  composite (`ImportD3D12Resource`). CS's ImGui frame draws the newest finished one
  full-screen on its background draw list, a frame or two behind the plugins. A ring texture is reused once the GPU has finished
  the frames that read it.
  - Engine textures reach the side device as mirrors (`ForeignDraws/EngineMirrors`). A plugin that makes a shader resource or
    depth-stencil view of an engine texture, or binds one of the engine's views, gets a view of a side-device texture of the
    same size and format. Native copies the engine texture into it, under the queue lock and in submission order, before
    running the lists that read it at its present, so a plugin reads that frame's scene (depth, main colour, any render
    target). A plugin's copy from an engine texture reads the mirror too, and its CPU read of that copy gets the last finished
    contents without waiting (`ForeignDraws/Readbacks`). The copy happens only in frames that bind a mirror (`[ORG] foreign draws: ... mirrored` in the log). Mirrors are
    copies, not the engine's memory: what a plugin writes to one does not reach the engine. Other native handles (constant
    buffers, samplers, shaders, geometry) still become null, and a list that binds a null shader, input layout or geometry
    buffer (objects a plugin made before the side device existed) is dropped rather than run. Config `compat-foreigndepth`
    draws a foreign full-screen triangle that samples the engine's depth and main colour.
  - A routed native frame runs no Main::DrawFrame, so PGLite's redirect of its interface call never ran. Native's GameFrame
    calls that redirect after the interface's record; Scaleform's DrawInterface hook returns at once inside it
    (`RenderThread::InInterfaceRedirect`). Frames that draw the interface inline call it through the redirect too.
  - PGLite's Apply shows its progress by calling the swap chain's Present in a loop from inside that redirect, on the main thread,
    while the render thread draws. Such a present ends no frame (`RenderThread::IsForeignPresent`): the thread's draws go to the
    render thread's next present, which the call waits for. Config `compat-foreignpresent` makes the same loop without PGLite.
  - A plugin that draws in a Present hook asks the swap chain for its back buffer and makes its own render target view. In
    native, a foreign caller's `GetBuffer` gets the overlay target (`ForeignDraws::NativeBackBuffer`), so its view is one the
    side device can bind. Before, FLICK passed native's back buffer to DXVK and crashed in `CreateRenderTargetView`.
  - The engine runs menus' PostDisplay, Renderer::End and the swap chain's Present on one thread, and plugins count on it: FLICK
    draws ImGui from PostDisplay or Present, whichever comes first each frame. Native presents on the render thread, so it calls
    plugins' Present hooks on the game thread instead, once at each routed update's end after the publish
    (`RenderGraph/Native/PluginPresents.h`). Such a call shows nothing and returns the last real present's result. The render
    thread's present goes past the hooks and waits for none of them. What a plugin sees there:
    - It runs once a game update, not once a rendered or generated frame. A frame counter shows the update rate, and a hook that
      sleeps slows the updates, not the presents.
    - The sync interval and flags it passes on are not used. `ResizeBuffers` to another size is refused and logged.
    - A frame another thread draws (menus that stop the world, loading screens, lockstep) presents through the hooks on that thread.
    - `CS_NATIVE_PRESENT_HOOKS=0` calls the hooks in the render thread's present instead, where they take turns with PostDisplay
      under one lock (`ForeignDraws::SerializeForeignHook`).
    - Configs `compat-presenthook`, `compat-presenthook-sleep` and `compat-presenthook-off` check the thread, the count and the
      present rate. The log's `plugins' Present hooks` line has the counts and times.
  - A plugin can render a scene of its own through the engine: Dragon's Eye Minimap submits a local map scene from
    HUDMenu::PreDisplay, on the game thread, while the render thread draws the world. The engine's functions for it hold CS's
    call sites of the main world pass, which act only on the thread that draws that pass (`State::inWorld`, one value per thread).
    The engine's draws are dropped in the graph modes, so the minimap's picture stays empty there; the log names the plugin
    (`[ORG] scene views: ... fell through`). Config `compat-foreignscene` submits such a scene without the plugin.
  - A plugin that calls the engine's `LocalMapRenderer::Render` instead gets its map in native, in `kLOCAL_MAP`, as the map menu
    does (engine/menus.md). The game thread copies the scene in the call and the render thread draws it, so the map is there in a
    later frame, not when the call returns. A call from a third thread draws nothing and is logged as a gap. Config
    `compat-localmap-plugin` makes such calls and reads the map back.

Config `compat-imgui2` (SKSE Menu Framework on F1, dMenu on Home, OBody NG on O, Wheeler held on CapsLock) and `compat-flick`
(FLICK on F7, with Feet of Skyrim). All of them show in d3d11, native Vulkan and native D3D12, as their windows in the shots
(2026-12-07: `1207-013247-nfg-native-vulkan-compat-imgui2`, `1207-014911-nfg-native-d3d12-compat-imgui2`, FLICK after the
two-thread fix `1207-0155*-compat-flick-s1` and `1207-0156*-compat-flick-s2` on both backends, d3d11 references
`1207-012716-*`, `1207-012940-*`). OAR and PGLite (`compat-imgui`) show in native D3D12 too
(`1207-015153-nfg-native-d3d12-compat-imgui`). FLICK also shows in guest (`1207-013242-nfg-guest-compat-flick`); its window was
missing from guest's shot in the render batch, before ForeignDraws. Where each draws:

- **SKSE Menu Framework:** after MenuManager::DrawInterface, at both its calls (Main::DrawFrame 35556 / 36555 +0x3AB / +0x371,
  and the loading screen's 38085 / 39039 +0x19A), on whatever target is bound. Native calls the DrawFrame site through its
  redirect (above). It hosts other mods' windows in its own ImGui context: OBody NG draws only through it.
- **dMenu and Wheeler:** Renderer::End's timer call (75461 / 77246 +0x9), like OAR, each with its own ImGui context.
- **FLICK:** its HUDMenu and CursorMenu PostDisplay hooks or its Present hook, on its own view of the back buffer (above).
- All of them read keys at the device poll's input dispatch (67315 / 68617 +0x7B), and take the device, context and swap chain
  from the renderer after the engine's D3D init (75595 / 77226).
- Detection Meter and SmoothCam's Present-hook draws were not rerun after ForeignDraws.

Config `compat-conversation-camera` (Improved Alternate Conversation Camera, a conversation with Belethor). The mod draws two black
letterbox bars from a hook inside Renderer::End, just before the Present call (77246 +0x95), with the device it asks the swap chain
for and the render target and viewport it asks the context for on its first frame. It shows a message box every frame when
`GetDevice` fails; `bLetterBox=0` in its INI turns the drawing off. The bars and the camera work in native Vulkan with and without
Reflex (2026-12-15: `1215-232416-*-reflex4`, `1215-232711-*-a-noreflex`). Native D3D12 and guest were not run.

- A plugin's `OMGetRenderTargets` and `RSGetViewports` answer from its thread's deferred context: the overlay target and its size,
  unless it bound others. In native its other state getters answer there too. The engine's own binds may be empty in native.
- Native always runs the engine's Renderer::End, so a plugin's hook anywhere inside it runs.
- A hook on Main::DrawFrame's call of Renderer::End (35556 +0x596 / 36555 +0x601) runs at each routed update's end
  (`RenderThread::RunEndCallHook`), with an End that returns at once. Hitch Hunter's frame count is there. Without it, its
  "Spread NPC rebuilds" puts the actors' 3D tasks back in the engine's queue forever, and each holds a reference to its actor.
  Config `actor-refs` watches the counts.
  A frame-rate limiter another plugin runs there (SSE Display Tweaks) would hold a frame that is already recorded. The render
  thread measures the time from End's entry to CS's Present hook and sleeps that long before the next frame instead
  (`EndWaitMover`; `CS_NATIVE_MOVE_END_WAIT=0` turns it off). It does not look for the limiter or read its rate.
- In guest, an SKSE plugin that asks DXVK's swap chain for its device gets the engine's handle (`InstallGuestSwapChain`).

## Findings

Each batch lead adds a section per mod: modes tested, category, cause, approach, and the decision-log line.

### Actors, animation and the scene graph (lead compat-actors, 2026-12-02)

Runs are `<root>\runs\1202-06*-cact-*` (stage `cact`, branch `test/compat-actors`), with the whole batch on unless the
label names one mod:

- `ca-d3d11`, `ca-guest`, `ca-nvk`, `ca-nd12`: the four modes, all passed.
- `ca-obs`, `ca-obs-nomods`: `cs.sim_snapshot=observe`, with and without the batch.
- `ca-par`, `ca-par-nomods`, `ca-par-sds`, `ca-par-ied`: DCLF's mirror parity and compatibility monitor (`dclf.parity`,
  `dclf.player_parity`, `org.mismatch_fatal=false`).
- `ca-sds`, `ca-sds-fix*`: Simple Dual Sheath alone.
- `ca-read` (`cs.sim_snapshot=read`), `ca-async`, `ca-async-nb`, `ca-async2` (`cs.havok_split=async`).

Shots were compared with d3d11's. Bursts through the draw, the walk, the fight and the interior face showed no one-frame
geometry; their flickering tiles are the fight's motion, as without the batch. The compatibility monitor and the observe records
were the checks for writes CS does not see.

| Mod | Category | What it hooks | Evidence | Approach |
|---|---|---|---|---|
| Immersive Equipment Displays | works everywhere (as tested) | Release3D, biped removal, weapon node creation, Load3D clones, armor update, lighting call sites, the behaviour graph update call sites (its own weapon graphs), D3D11 creation and Renderer::End's timer call (its ImGui window); a per-update task that updates actors on its own worker threads (node transforms, visibility) while the main thread waits | shots match d3d11 in every mode; alone it trips no monitor check; observe: 2 of 1.7M actor rows (a guard's `Shield:0` and `Symbol`, 1.4 and 2.1 units) moved after the actor job's publish, the only rows that differ from the run without the batch | its direct hidden stores are Simple Dual Sheath's gap, but none showed with its default configuration. Its window (Backspace) opens with the harness's `dikey` step (`compat-ied`); its blend writes alpha as a * (1 - a), so native's overlay gives it coverage (`ForeignDraws.cpp`). It draws with ImGui on the engine's D3D11 device, as dMenu does (render batch). For `read`/`free`, its node-override writes need `NotifyWritten(SWF_FIELD_TRANSFORM)` (external-mod-requirements.md) |
| Simple Dual Sheath | works everywhere with CS's workaround (fixed 2026-12-02, lead dclfvis) | the biped weapon attach (scabbard get, attach, detach, staff and shield nodes), `RemoveWeaponScabbard`, `SetEquipSlot`, shield hiding on sit, the left hand's graph variables; re-parents weapons from its own task on draw and sheathe | two swords sheathed: the left-hand sword on the right hip was in d3d11 and missing in guest and native (`ca-sds*` walk shots). The monitor flags a hidden change with no hook only with this mod (`ca-par-sds`); mirror parity names `'Weapon (00012EB7)': hidden` | the mod shows the weapon with a direct store, several updates after the engine attached it hidden. `src/Compat/SimpleDualSheath.cpp` watches each hidden attach until its bit changes and reports the show with `NotifyWritten(SWF_FIELD_HIDDEN)`, which DCLF takes as a hidden event. The earlier `Write` report fired nothing (the bit was already stored), and the next-tick check missed the late show. Mod side: `Write(SWF_WRITE_HIDDEN)` in place of `SetVisible` |
| Animated Armoury (DAR version) | works everywhere (as tested) | no DLL: a plugin, meshes and DAR animations that OAR loads | loads; its weapons were not equipped, and its behaviour animations need Nemesis or Pandora | none |
| Open Animation Replacer | works everywhere | clip generator, synchronized clip and behaviour graph vfuncs (on the engine's animation jobs), clip loading, the Havok heap size, Main::Update's nullsub call, input, D3D11 creation and Renderer::End's timer call (its ImGui editor) | no scene graph writes; shots and bursts match; observe shows no extra rows | none. Its editor (Insert) shows in d3d11, guest and native (Vulkan and D3D12); see "ImGui overlays of other plugins" |
| Animation Motion Revolution | works everywhere | clip generator activate and deactivate, motion and rotation data processing, `bhkCharacterStateOnGround::SimulateStatePhysics` (the character controller, in the movement jobs) | as above; no scene graph or render hooks | none |
| Animation Queue Fix | works everywhere | one call in the animation file database's load (the queue update under its lock) | no scene, render or Havok use | none |
| True Directional Movement | works everywhere | input, camera states and PlayerCamera, Character and PlayerCharacter Update, UpdateAnimation and ProcessTracking, rotation and head-track call sites, projectile vfuncs and init; Main::Update's nullsub call | shots and walk and fight bursts match. Its directional sets need Nemesis; target lock and bows were not exercised. `ca-async-nb` ran 4,729 Havok steps in the tail with the probes on: no TDM caller took the world lock beside a step (the only main-thread lock beside one was HDT-SMP's, 3 times) | none. **Removed from the Havok async block list:** its one world cast (projectile init, with target lock) takes the world's read lock, so it waits for a step; its controller writes (`acrobatics`, from Main::Update) and reads (`wantState`, `forwardVec`, `speedPct`) are fields the movement jobs use, not the step; its `hkpWorld::gravity` read is a constant |
| Expressive Facegen Morphs | works everywhere | no DLL: a plugin and tri morphs for the face morphs | the morphs run in the engine's face morph job, which DCLF's face snapshots copy from; face shots match | none |
| High Poly Head | works everywhere | no DLL: an ESM and head meshes | face and interior face shots match d3d11 | none |
| NPC AI Process Position Fix | works everywhere | no engine hooks: wait, sleep, fast travel and map menu event sinks that move NPCs with the engine's MoveTo functions | the fast travel to Riverwood and the shots after it match; its log shows the sinks registered and no move (the travel was under its 2-hour trigger) | none |
| Actor Limit Fix | works everywhere | closed source: raises the face morph (128) and mover (256) limits and the distance-ordered actor array (512) | face shots with bandits and in Dragonsreach match; DCLF copies morphs per head, with no fixed limit | none |

**Switches.** With the readers taking published records (`ca-read`) the batch passes with the same shots and bursts. With
`cs.havok_split=async` it passes; TDM's presence made async act as queue (`ca-async`), and now it runs (`ca-async2`).
Comparing the records with the engine (`ca-obs`), the batch differs from without it only in the two IED rows above.

**Proposed decision-log line:** "Phase 5 actors batch: True Directional Movement leaves the Havok async block list (its one world
cast is read-locked; no TDM world lock beside 4,729 tail steps). CBPC, HDT-SMP, Improved Camera and the block list are detected
through src/Compat. Simple Dual Sheath's direct hidden stores are reported through SWF's NotifyWritten from src/Compat
(fixed by lead dclfvis, 2026-12-02)."

### Rendering and HUD batch (compat-render)

Runs are in `<root>\runs\1202-*-crender-*` (stage `crender`: org_integration 6a2e34559 plus this batch's commits),
on AE 1.6.1170. Categories: A (works everywhere), B (works in guest, broken in native), C (broken in guest and native). The
number after B or C is the sub-category: 1 (fixable on CS's side), 2 (fixable in guest only), 3 (needs an API integration or a
substantial change).

| Mod | Category | Native | Runs |
|---|---|---|---|
| SmoothCam | B3 | arc and 3D crosshair not drawn, run passes | `r1-*`, `g-sc`, `d-sc`, `nv-rest`, `nv-sc-async` |
| Precision | A, as far as checkable | loads and runs; trails and debug draws not exercised | `r1-*`, `nv-rest` |
| TrueHUD | A | bars drawn | `r1-*`, `nv-rest` (`fight`) |
| Detection Meter | B3 | ImGui set up, draws nothing (meter never shown in a run) | `nv-dm` |
| Compass Navigation Overhaul + Infinity UI | A | compass drawn | every `start` shot |
| moreHUD | A | labels and version line drawn | every `start` and `bow-aim` shot |
| dMenu + imGui Icons | B3 | ImGui set up, never opened | `nv-dmenu` |
| Better Third Person Selection | A | loads; Scaleform only | `r1-*`, `nv-rest` |
| FLICK | A in guest and native since 2026-12-07 (was C3) | works on the side device ("ImGui overlays of other plugins") on Vulkan and D3D12 | main's `cr-nvk`, `nv-flick`, `nv-imgui`, `r1-native-vulkan`, `r3-*`, `r4-*` |
| Simple Wearable Lanterns | A expected (engine light on an armour) | see Lantern below | `r1-*` |
| DynDOLOD DLL | A (idle) | loads; nothing to do without DynDOLOD output | `r1-*` |
| SkyLine | A in guest (was C: guest crashed at the first loading frame) | not run | `1206-124437-nfg-guest-quick` (crash), `1206-125537-nfg-guest-quick` |

**What each hooks** (source where open, the binaries otherwise; ids are SE / AE):

- **SmoothCam 1.8.1:**
  - `TESCameraState::Update` (vfunc 3) on all twelve player camera states, `HandleLookInput`, the third-person states'
    `ProcessButton`.
  - `FactorCameraOffset` (49866 / 50799), GFx invoke and gotoAndStop (80233 / 82256, 80230 / 82253), three arrow functions
    (42998 / 44184, 43008 / 44199, 42928 / 44108), two patches in `CrosshairPickData::Pick` (25591 / 26127).
  - It writes the camera node's and `NiCamera`'s world transforms directly in its Update hook.
  - Havok: the engine's camera caster (32270 / 33007) and `bhkWorld::PickObject` with its own collector, only from those Update
    hooks, so only in the main thread's player phase.
  - It draws the arrow arc and the 3D crosshair with its own D3D11 shaders in a vtable hook on `IDXGISwapChain::Present`
    (installed after `RenderStartup`, 75827 / 77649), on whatever render target and depth are bound.
- **Precision 2.0.6:**
  - Main update (35565 / 36564), the pre-physics-step branch in the main loop (76018 / 77851), the ragdoll post-physics job
    (38112 / 39068), where it adds its own `bhkRigidBody` colliders and a contact listener under the world lock.
  - hkbRagdollDriver drive and post-physics, the hit and attack path, seven collision-filter call sites, camera shake in
    `TESCamera::Update`.
  - Trails are engine geometry: a `BSTempEffectParticle` with a skinned NIF, bone locals written from its main update.
  - Debug draws go through a Present vtable hook, only with `bDebug`.
- **SkyLine 1.5.1** (a startup loading bar):
  - Hooks `Present` in a private copy of the game swap chain's vtable, and DXGI's own `Present` when a wrapper presents
    another image. It draws with its own shaders on the immediate context of the swap chain's device, which is DXVK's own
    context, not the engine's Tripwire context.
  - Besides the back buffer it draws into "the game's UI layer": `renderTargets[kFRAMEBUFFER].RTV` from the renderer data,
    when that is not the back buffer (HDR Display lays it over the frame). In graph mode that RTV is a Tripwire handle.
  - DXVK cast the handle to its own view and crashed in `OMSetRenderTargets`. CS now registers a foreign object resolver
    with DXVK (`dxvkSetForeignObjectResolver`, src/DxvkLoader.cpp): DXVK's context entry points pass any object whose vtable
    is outside `dxvk_d3d11.dll` to `Tripwire::UnwrapObject`, and use the DXVK object it wraps, or null for a native handle.
    `SkyrimSE_d3d11.log` lists the first eight objects resolved or dropped.
- **TrueHUD, moreHUD, Compass Navigation Overhaul, Infinity UI, Better Third Person Selection:** Scaleform only, no D3D11.
  - TrueHUD and BTPS project world points with the engine's global world-to-camera matrix and viewport (519579 / 406126,
    519618 / 406160), from their menus' `AdvanceMovie`.
  - BTPS casts with `bhkWorld::PickObject` inside `CrosshairPickData::Pick`.
- **Detection Meter, dMenu, FLICK:** ImGui with imgui_impl_dx11 on the game's device, set up in a hook on the engine's D3D
  init (75595 / 77226).
  - Detection Meter draws in `HUDMenu::PostDisplay`.
  - dMenu draws at (75461 / 77246) +0x9.
  - FLICK draws in its HUDMenu and CursorMenu PostDisplay hooks or in its Present hook, once a frame, whichever comes first.
  - dMenu reads its keys from the device poll (67315 / 68617 +0x7B), so cs-test's `key` step cannot open it. FLICK opens with
    its `fuck` console command.
- **DynDOLOD DLL 2.45:** imports nothing graphical. Without DynDOLOD's output it stays idle, so its LOD and glow-window changes
  were not exercised.
- **Simple Wearable Lanterns:** an ESP and meshes. The lantern is an armour with an attached light.

**SmoothCam.**

- *Overlays (B3).*
  - In native its Present-hook draws reach tripwire handles and fail cleanly (`[ORG native] SmoothCam.dll calls
    ID3D11DeviceContext::Draw`, `nv-rest`): no crash, and the run passes. They work in d3d11 and guest.
  - Best approach: the overlay API in org-extension-api-notes.md ("An overlay pass after the UI"). SmoothCam would hand CS its
    arc and crosshair as world-space lines and a mesh, or register a raster pass on the overlay target with the frame's depth.
  - Drawing its D3D11 calls through a guest-style D3D11 device onto native's final image would need a second device and a copy
    each frame, which is what native removes.
- *Black patches on the player: not SmoothCam's.*
  - With SmoothCam's close camera, guest and native show black, hard-edged blobs on the player's skin and armour (`r1-guest`
    `bow-aim`, `nv-rest` `interior`, `g-sc`, and `g-sc-noic` with Improved Camera off).
  - They are the hit-blood decals from the fight. d3d11 draws the same decals as red wounds (`d-sc` `interior`). Without
    SmoothCam the camera is too far to see them (`g-nomods`).
  - This is a CS defect in the graph modes' actor decals, with or without SmoothCam. Native also logs `[DCLF] blood splatter: a
    native draw is left out ... a streamed texture without its full window yet`.
  - Fixed by lead dclfvis (2026-12-02): DCLF captured a skinned decal with its target's partitions; it now draws it from
    its own buffers as the engine does. The blood-splatter log line is the screen blood, unrelated.
- *Havok.*
  - Not an async-step risk: its casts run only in the player phase, which the async step never overlaps.
  - With `cs.havok_split=async` and SmoothCam alone, async ran (`[Physics] async on`, 1797 steps in the tail) and the run
    passed (`nv-sc-async`).
  - It is off the default block list now (`Compat::UncheckedHavokMods()`: PLANCK).

**FLICK.**

- Native crashed every run with FLICK loaded, a frame after its first ImGui draw:
  - a null read in `ImGui::ItemAdd` (FUCK.dll+0x10DF25, main's `1202-055336-dir3-native-vulkan-compat-render-cr-nvk`), or in
    `ImGui::End` (+0x10759E, `nv-flick`);
  - just after `[ORG native] FUCK.dll calls ID3D11DeviceContext::DrawIndexed`. Native's device makes its resources and maps
    its buffers, but its draws fail.
- Making its init fail does not help. FLICK's init (`Renderer::CreateD3DAndSwapChain`, from its PDB) bails when
  `IDXGISwapChain::GetDesc` fails, and its draws then stop. But its input hook still calls `ImGui::GetMousePos` with no ImGui
  context and crashes at the main menu (FUCK.dll+0x10AD17, `r3-native-vulkan`, `r3-native-d3d12`, both with that refusal).
- Native ran it until 2026-12-07 only to stop at device creation with a message naming FLICK (`r4-nv-flick`). Since then the
  side device runs it on both backends (FLICK 1.10.1), and the stop is gone.
- Guest, before ForeignDraws: FLICK's menu opens (its cursor shows) but its window is missing from guest's `flick` shot. d3d11 shows it
  (`r3-d3d11`, `r3-guest`). FLICK draws in the menus' PostDisplay on whatever D3D11 target is bound. Guest's shot reads the
  graph's framebuffer slot, so whether the window reaches the screen in guest is not checked. If it does not, the guest fix
  (sub-category 2) is to bind the target guest composites as the UI while foreign PostDisplay hooks run.
- Since ForeignDraws it shows in guest and native (`compat-flick`).

**Detection Meter and dMenu.**

- Native passes with each alone (`nv-dm`, `nv-dmenu`): ImGui sets up on native's device and draws nothing while the meter or
  the menu is hidden.
- Neither could be shown in the runs: sneaking and dMenu's Home key go through the device poll.
- Refusing them the swap chain's description does not work. Detection Meter's released build shows a message box when the
  read fails, and that stops the game at load (`r2-nv`, an earlier build of this batch).
- Detection Meter draws in `HUDMenu::PostDisplay` like FLICK, so in guest it may be missing like FLICK's window. It could not be
  shown to check.
- When one does show in native, its draws fail; whether that crashes like FLICK is not checked. Approach: the overlay API.

**Lantern.** QwibLantern is 27000d63 in this load order: "Iron Lantern was equipped" and the item shows in the `lantern`
shot (`r3-d3d11`, `r3-guest`). With SmoothCam the camera is too close to see the hip, so its light was not compared.

**SmoothCam's arc.** No arc shows in any mode's `bow-aim` shot, d3d11 included, so the arc was not compared across modes.

**Proposed decision-log line:** "SmoothCam leaves the async Havok block list (its casts run only in the player phase;
nv-sc-async ran async with it). Native stops at device creation with FLICK loaded, naming it (its ImGui crashes there
whether its init succeeds or not). D3D11 overlays (SmoothCam, Detection Meter, dMenu) draw nothing in native until the
overlay API."

### Menus, scripts and threading (lead compat-menus, 2026-12-02)

Runs are `<root>\runs\1202-07*-cmenus-*` and `1202-08*-cmenus-*` (stage `cmenus`, branch `test/compat-menus`), with
the whole batch on unless the label says otherwise:

- `cm-d3d11`, `cm-guest`, `cm-native-vulkan`, `cm-nd12`: the four modes, all passed. `cm-guest-nomods`: guest without the batch.
- `cm-read` (`cs.sim_snapshot=read`) and `cm-async` (`cs.havok_split=async`; 839 overlapped steps, none of these mods is on the
  async block list), both native-vulkan. The decoupled lane is native's default, so every native run has it.
- `cm-speedup`: Papyrus Tweaks' `bSpeedUpNativeCalls` on, with small KID, SPID and SkyPatcher configs so the distributors work.
  Both are MO2 folders that only hold configs: `Compat - Papyrus Tweaks speedup` and `Compat - distributor configs` (a keyword on
  every weapon, Flames for every NPC, a spell for the bandit faction). KID added the keyword to 3,959 weapons, SPID gave Flames to
  53 actors, and SkyPatcher read its file.
- `cm-ms-guest`, `cm-ms-nvk`: `menu-scenes` with the batch on.
- `cm-par`, `cm-par2`, `cm-par-skyui`, `cm-par-nomods`: DCLF's set parity and compatibility monitor (`dclf.parity`,
  `dclf.player_parity`, `org.mismatch_fatal=false`), native-vulkan.

The shots were compared with d3d11's and with guest without the batch. SkyUI's inventory and magic menus, the map, the journal,
the console and the wait menu look the same in every mode. The World Map tutorial box that stays up from the map shot onward
shows in guest without the batch too, and in every CS mode: d3d11's map was still loading when its shot was taken. CS's errors
are the same with and without the batch. The compatibility monitor names the same offender (a projected-UV material change on
no reference) with and without the batch. The claims parity counts jump at camera cuts (the map closing, the coc), with and
without the batch, and fall in different windows from run to run (`cm-par` 5,051 after the journal, `cm-par2` 0 there).

Patch sites: the AE IDs of the open sources (po3's Tweaks, Papyrus Tweaks, Scrambled Bugs) were matched against `src/`. The
only shared sites are po3's editor ID cache: `TESWeather::Load`+0x403 (AE 20396) and the `SetFormEditorID` vfuncs. Both CS's
`Util::EditorIDCache` and po3 write a call or vfunc that calls the previous one, so both caches fill. The other shared IDs are
functions Scrambled Bugs calls (the Havok world's locks, `AddMessage`), not hooks.

| Mod | Category | What it hooks | Evidence | Approach |
|---|---|---|---|---|
| Skyrim Souls RE 3.2.0 | doesn't load on this setup | its call hook on Main::Update's `UI::AdvanceMenus` call lands one byte off on 1.6.1170 (Setup, above) | `1202-071459-*-souls-nohdt`, `1202-071557-*-souls-nodt`, `1202-071617-*-souls-noef` | needs a build for 1.6.1170. Not judged: unpaused menus, the native path's paused/freezing menus and `menu-scenes` with it are still to test |
| JContainers 4.3.2 | doesn't load on this setup | - | SKSE disables it (Setup) | needs 4.2.x for 1.6.1170 |
| Papyrus Tweaks | works everywhere | the VM only: type-mismatch and validation logs, debug info on load, the delayed type cast and IsHostileToActor fixes, script page allocation, ToggleScripts, stack dumps and overflow, the ops-per-frame budget; with `bSpeedUpNativeCalls`, the VM's callable-from-tasklet check and a lock around native calls | all mode runs; `cm-speedup`, `cm-async`, `cm-read` | none. The speed-up runs native calls inside the VM's own processing instead of queueing them to the frame sync; that is still inside the engine's update (the VM jobs CS's lane runs at the join), so CS sees no new thread |
| powerofthree's Tweaks | works everywhere | engine fixes (log: distant ref load, map markers, projectiles, combat dialogue, light attach, toggle collision, the effect shader z-buffer flag, skinned decal delete, editor ID cache and more); tweaks off by default | all mode runs; parity runs: no monitor offender of its own | none. Its skinned decal fix detaches the decal node through `NiNode::DetachChild` from the temp effect update, a vfunc DCLF's mirror sees. Its editor ID hooks chain with CS's (above) |
| Scrambled Bugs | works everywhere | gameplay fixes and patches (hit effect race, projectile fade, terrain impact effects, perk entry points, training menu, paused-game hit effects); a 5-byte NOP in `TESObjectCELL::DetachHavok` | all mode runs, `cm-async` | none. Its DetachHavok NOP is inside the call CS's engine zones wrap (`GridCellArray::Detach`), not at the call site |
| MCM Helper | works everywhere | no engine hooks: Papyrus functions and SkyUI MCM registration | loads, registers SkyUI's config in every mode | none |
| SkyUI | works everywhere | no DLL: its menus' SWFs and scripts | its inventory, magic, map and journal in all modes and `menu-scenes`. With SkyUI the harness's Right selects a category, not an item, so `menu-scenes`' item model is not shown in any mode | none |
| Keyword Item Distributor | works everywhere | data load distribution, one `TESObjectBOOK` init hook | `cm-speedup`: 3,959 weapons keyworded | none |
| Spell Perk Item Distributor | works everywhere | data load and per-actor load distribution, outfit handling | `cm-speedup`: Flames on 53 actors, cast in the interior shots | none |
| SkyPatcher | works everywhere | data load form patching | `cm-speedup`: its NPC file read and applied | none |
| MergeMapper | works everywhere | none while idle (no zMerge merges installed) | loads in every mode | none |

**Not checked:** Skyrim Souls (does not load), JContainers, Papyrus Tweaks' other experimental options, po3's tweaks (off by
default), MCM menus opened by hand.

**Proposed decision-log line:** "Phase 5 menus batch: Papyrus Tweaks (also with bSpeedUpNativeCalls), po3's Tweaks, Scrambled
Bugs, MCM Helper, SkyUI, KID, SPID, SkyPatcher and MergeMapper work in d3d11, guest, native Vulkan and D3D12, and with
sim_snapshot=read and havok_split=async; no CS change. Skyrim Souls RE 3.2.0 does not load on 1.6.1170 (its Main::Update hook
is one byte off), so unpaused menus are untested."

### Plugins that draw a menu's 3D scene

Tested on AE 1.6.1170 with `compat-inventory-reforged` in native Vulkan, native D3D12 and guest, against D3D11.

| Mod | Result | What it does | How CS follows it |
|---|---|---|---|
| Inventory Reforged 1.7.0 (with SkyUI) | works, without its item pictures | puts a copy of the player in the inventory's 3D scene and renders the scene once before the movie and again after it, and leaves the menu's scene listed in the engine when the menu closes | the UI stage has several places for menu scenes, a listed scene that no menu draws does not keep the frames on the game thread, and menu draws take an actor's character light, face and hair (`docs/development/engine/menus.md`) |

Its item pictures fail and its list shows SkyUI's icons instead. It draws an item into the bound target on a loading screen and reads
the pixels back through D3D11 in the same frame. In graph mode the draw runs later in the frame, so there is nothing to read yet.

### HDT-SMP and hair plugins

Tested on AE 1.6.1170 with `hdt-smp` in native Vulkan, native D3D12 and guest, against D3D11.

| Mod | Result | What it does | How CS follows it |
|---|---|---|---|
| Faster HDT-SMP 4.1.1 (KS Hairdos SMP, KS Wigs SMP, Cloaks of Skyrim's HDT-SMP patch) | works | writes its bones' world transforms on the main thread after the actors' world pass | the capture compares every actor's bones with their record and publishes the changed actors again (`WriterPublish.cpp`, `PublishPhysicsActors`) |
| RaceMenu's hair slot tint (`bEnableTintHairSlot`) | works | stores the hair colour in a worn wig's material, with no engine writer | each actor record keeps its hair and skin tints; a changed one captures the material again (`TintWritten`) |
| Dynamic Helmet Hair 1.3.8 | hair over the helmet in native; back in full when the helmet comes off | shows hair under a helmet, swaps its buffers and rewrites its positions, from a cull hook native does not run | needs reports from the mod: [external-mod-requirements.md](external-mod-requirements.md#dynamic-helmet-hair) |
| Hair Suppression Fix 1.3.0 | works | replaces the hidden-bit stores in the engine's hair visibility function | the function is wrapped and every part's hidden bit is reported (`HiddenStores.cpp`) |

- **Cloth lifts further at 60 updates a second.** HDT-SMP's wind depends on its step length, so a cloak can blow aside and clip at
  60 where it hangs at 100 or more. Plain D3D11 limited to 60 does the same. Native mode runs the game at 60 updates a second by
  default (Update Rate Cap), whatever the frame rate.

### Plugins that give a mesh a buffer of their own

A plugin that reshapes a mesh makes a vertex or index buffer with `CreateBuffer` and stores it into the engine's `TriShape`. In native
mode that buffer belongs to the side device, and the graph cannot read it. So CS copies a static one into the geometry pool when it is
created and hangs the copy on the plugin's buffer (`EngineBuffers.cpp`, `AttachPluginCopy`). The plugin still has to report the store.

Responsive Foliage 2.1 does this each time a plant bends, and reports nothing, so its plants stand still in the graph modes
([external-mod-requirements.md](external-mod-requirements.md#responsive-foliage)).

The test command `unreported-writes <frames>,<player|radius>[,report]` finds such stores: it logs each hidden bit, buffer and position
that changed with no report, and with `report` it also reports them, which shows whether a report is all a mod needs.

### Render hooks in the graph modes

In guest and native CS runs the frame itself: it does the work of `Main::RenderPlayerView`, `RenderDepth`, `RenderShadowMasks`,
`RenderWorld` and `RenderFirstPersonView` and never enters them. It calls the hook chain at each place where
`RenderPlayerView` calls one of these functions, so a plugin's hook on such a call site runs around CS's version. A hook on a call
inside those functions, on the batches and passes they draw, or on the engine's shadow caster selection does not run. Plain d3d11
renders with the engine, and every hook runs there.

The call of `RenderShadowMaps` is the exception: the game half calls its chain on the game thread with CS's hook doing nothing,
and the render half calls CS's hook alone (`RenderScene.cpp`). Plugins hook it to change the player's scene graph (Improved Camera
shrinks the first-person body there and updates its nodes, which moves the player's collision objects in Havok), and that must
not run on the render thread beside the world's step.

| Plugin | Hook | In the graph modes |
| --- | --- | --- |
| Improved Camera SE | the call of `RenderShadowMaps` and the first-person view's shift | run |
| Terrain Blending (CS), ShadowBoost | the call of `RenderDepth` | run |
| PGLite, SKSE Menu Framework | the interface call in `DrawFrame` | run |
| Grass Optimizations | `NiNode::OnVisible`'s slot | runs where the engine still culls; DCLF's own slot comparison accepts it |
| .NET Script Framework | the shadow culling events | not raised |


### Present-hook and Ultralight UI mods (compat2, 2026-12-20)

CinematicClash 1.0.2, FLICK 1.11.1, Magelight UI 1.12.5, Media Keys Fix 1.0.2 and Prisma UI 1.5.1, on together with Open Animation
Replacer (CinematicClash's dependency), on AE 1.6.1170. Config `compat2`: Magelight's demo views toggled on PageUp, FLICK on F7,
bandits placed at the player and an iron sword swung at them (CinematicClash's clash and its meter), a coc to Whiterun. For runs,
the MO2 folders differ from the archives in two files: `Compat - CinematicClash`'s INI has `bForceClashOnHit = 1`, so each player
hit on a humanoid starts a clash, and `Compat - MagelightUI` has `SKSE/Plugins/Magelight/Magelight.json` with `"demoViews": true`
(its playground page and a click-through badge), since no installed mod registers a Magelight view. `compat2-menu` is `vram-menu`
with these mods. The load check without CS is `1220-031613-compat2-compat2-csoff`: all five load.

Guest and native draw a plugin's Present-time draws into an overlay that only `presentshot` captures in guest, so a guest `shot`
misses them; native's `shot` includes the overlay. Runs are in `<root>\runs\1220-*-compat2-*`.

| Mod | Category | d3d11 | Guest | Native Vulkan | Native D3D12 |
|---|---|---|---|---|---|
| CinematicClash | A on Vulkan; D3D12 see below | meter drawn | clash runs; meter not in `fight2-presented` taken 1.4 s into the clash (unconfirmed) | meter drawn (`e`, `final` `fight2`) | clash runs, meter not seen (UI-draw regression below) |
| FLICK 1.11.1 | A on Vulkan and guest; D3D12 broken by a CS regression | drawn | drawn | drawn | window missing, 1.10.1 too |
| Magelight UI | A in guest; B3 in native | views drawn | views drawn (`magelight-presented`) | no view drawn | no view drawn |
| Media Keys Fix | A | loads | loads | loads | loads |
| Prisma UI | A as far as checkable (idle) | loads | loads | loads | loads |

Runs: d3d11 `1220-040201-compat2-d3d11-compat2-b`, guest `1220-034810-*-guest-compat2-a`, `1220-040344-*-guest-compat2-b`, `1220-052020-*-guest-compat2-final`,
native Vulkan `1220-034026-*-b`, `-c`, `-d`, `-e`, `1220-052108-*-native-vulkan-compat2-final`, native D3D12 `1220-035054-*-a`, `1220-042723-*-b`, `-c`, FLICK alone on
D3D12 `1220-043509-*-compat-flick-f111` and `*-f110`, PGLite and OAR on D3D12 `*-native-d3d12-compat-imgui-chk`.

- **CinematicClash:** a Present vtable hook (installed at its first frame, chained before SmoothCam's) draws the clash meter with
  imgui_impl_dx11 into the bound target; game work goes through its PlayerCharacter, ThirdPersonState and hit hooks. Native gets
  the draws through ForeignDraws like FLICK's. No tripwire failures.
- **FLICK 1.11.1:** behaves as 1.10.1 (only `FUCK.dll` ships; same hooks). On native D3D12 neither version's window shows any more,
  and PGLite's menu and OAR's editor are missing there too, while their top-overlay draws (PGLite's welcome line) show. All
  three draw inside the UI pass, which became UI layers on 2026-12-19 (15328d7c2c); they showed on D3D12 on 2026-12-07.
  Handed to lead uid12, with cs-test's `presentshot` failing on D3D12 (0x80004003).
- **Media Keys Fix:** sets DirectInput's keyboard cooperative level (`SetCooperativeLevel` flags 0x16) and hooks ToUnicode. Nothing
  for CS to do.
- **Prisma UI:** loads Ultralight at start and does nothing more until a mod calls its API; no view was made. Its D3D11 work
  (a Present hook, DirectXTK, per-view textures with CPU-mapped pixels) was not exercised. The user's VRAM fill in the main menu
  (CinematicClash, Prisma UI, MeridianUI and SkyLine) did not show with these five: the native Vulkan main menu held 1.86 GB
  for five minutes (`1220-040642-*-compat2-menu-a`). MeridianUI, Prisma's consumer in that log, is not installed; it is the next
  candidate.
- **Magelight UI:** hosts Ultralight pages with its own D3D11 driver (MagelightGPU.dll). It hooks Present (here the vtable of CS's
  swap-chain handle) and Renderer::End's timer call, opens a carrier menu (`MagelightOverlay`) whose PostDisplay draws the views
  while a page has the cursor, and draws click-through views from End otherwise. With a deferred context it records pages on a
  thread of its own (`pageGpu async`); without one it runs them in its frame on the game's stack.
  - It binds its frames to the thread of the first frame after the world is ready and skips frames on every other thread
    ("frame on foreign thread ... skipping Ultralight work"), expecting End and Present on one thread as in the engine. In native
    the first world frames run inline on the main thread (the load hold), and its End and Present hooks run there afterwards too.
    The runs in the table are from before its Present hook did; it ran on the render thread, and no view was drawn.
  - Native refused `ID3D11Device::CreateDeferredContext` and `CheckMultisampleQualityLevels` from other plugins. Both now go to
    the side device on native Vulkan, as other plugins' creates do (`TripwireDevice.cpp`), so Magelight records on its page thread
    with MSAA, as in guest. On D3D12, Magelight's frame faulted inside D3D11On12 with such lists ("could not draw and is off for
    this session"), so there `CreateDeferredContext` still fails.
  - Its state backup calls `OMGetRenderTargetsAndUnorderedAccessViews`, `SOGetTargets` and `GetPredication`. In native they answer
    the state of the plugin's own list; in guest the context handle does not answer them (zeroed outputs).

### .NET Script Framework (SE 1.5.97, 2026-12-07)

.NET Script Framework v18 (loaded by the DLL Plugin Loader's `binkw64.dll`) writes all 24 of its event hooks at start-up,
whether or not any .NET plugin subscribes (`InitializeEvents` in `NetScriptFramework.SkyrimSE/Events.h`). Each hook overwrites
`replaceLength` bytes at a site with a jump to its stub, and runs the code it overwrote again only when `includeLength` says
so. Two of them overwrote calls that CS patched:

| NSF event | Site (SE) | What it overwrites | CS hook that was there | Now |
| --- | --- | --- | --- | --- |
| Frame | Main::Update (35565) +0x1E, 5 bytes | the stage reset call (68163) | DCLF's `Main_Update_Entry` and the lane's `Tail::StageReset`, call-site thunks. CS's check refused the jump (or, installed first, NSF's stub called into CS's trampoline) | both detour 68163 / AE 69510 itself. Main::Update is its only caller, so the timing is the same, and a plugin's hook on the call runs around CS's |
| ShadowCullingBegin / End (AlwaysRun) | CalculateAndDrawShadowCasterLights (100414) +0x2CC 5 bytes, +0x2D1 0x12 bytes | the scene list jobs' start (67991), CalculateActiveShadowCasterLights (100419) and JobList::Finish (67992) at +0x2DD. NSF makes the three calls again from managed code | DCLF's call-site hook at +0x2DD: it refused the site ("not a CALL rel32") and native stopped | CS hooks nothing there. In graph mode CS selects the shadow casters itself and the function does not run, so the two events are not raised |

NSF's other events (barter, detection, gold value, magic cost, XP, camera, ammo, headtracking and so on) touch no function
CS hooks. `EngineZones` lists 100414 +0x2D1 as a zone, but only `CS_ENGINE_ZONES` and `CS_STALL_PROBE` runs install it.

Test setup: `D:\Skyrim installations\1.5.97-nsf` is a hard-linked copy of the SE game folder with the loader's `binkw64.dll`
(the game's own is `binkw64_.dll`). The MO2 mod `NetScriptFramework (compat test)` in the SE Dev instance holds `DLLPlugins`
and `NetScriptFramework`; it is off in the profile and goes on per run with `game.mods_on`. Add
`CS_TEST_GAME='D:\Skyrim installations\1.5.97-nsf'` to the SE variables.
