# Drawcall Limit Fix: test build notes

Drawcall Limit Fix (DCLF) is a Beta feature of this Community Shaders build. It takes over drawing most of the world: statics,
terrain, trees, grass, LOD, actors, effects and their shadows. It draws them from the GPU in large indirect batches instead of one
engine draw call per object, which removes the game's CPU cost per object in busy scenes.

This is a test build. Expect bugs, and please report them (see "What to send" below).

This build draws the world through a render graph. By default the game still runs on DXVK (bundled), as in earlier test builds.
Two native modes are new and optional: they run without DXVK, on Vulkan or on Direct3D 12 (see "Render modes" below).

## Requirements

- **Skyrim SE 1.5.97, AE 1.6.1170 or AE 1.7.104.** Most testing has been on 1.6.1170, the current Steam build. On any other
  game version, DCLF turns itself off and the game renders as usual. The menu says why.
- **A Vulkan 1.3 driver.** Community Shaders renders through Vulkan in the default mode (DXVK, bundled). Drivers with descriptor
  heaps (`VK_EXT_descriptor_heap`) or descriptor buffers with mutable descriptors use those; older GPUs such as the GTX 10 series
  use plain descriptor sets, which work but are slower. The GPU builds most of the draws on any driver with
  counted indirect draws (`drawIndirectCount`). With `VK_EXT_device_generated_commands` and its pipeline sets (NVIDIA), the colour
  draws use them; without (AMD, Intel), they are plain indirect draws, one per pipeline. Without counted draws, the CPU records
  them; this is slower, but draws the same scene. DCLF has been tested on NVIDIA (RTX 50 series, driver 621; GTX 1070 Ti,
  driver 582) and AMD (RX 6600, and a Radeon integrated GPU on driver 2.0.353). On GTX 10 series and older GPUs DCLF records
  its draws on the CPU, which is faster there. If your driver lacks what it needs, DCLF turns itself off and the game renders as usual.
- **RenderDoc turns DCLF off** while it is loaded: its capture layer hides the descriptor heap extension.

If DCLF is unavailable, the Drawcall Limit Fix page in the Community Shaders menu shows "Unavailable this session" and the reason.

## First launch

The first launch compiles every shader and can take several minutes on the loading screens (about 9 minutes on a GTX 1070 Ti).
Later launches reuse the shader cache and start in under a minute. Changing a Community Shaders setting that needs new shader
variants compiles only those.

## Render modes

Set the mode in `CommunityShaders.env`, a text file next to `CommunityShaders.log` in
`Documents\My Games\Skyrim Special Edition\SKSE\`. Create it if it does not exist. Put one setting per line:

| Mode | Lines in `CommunityShaders.env` |
| --- | --- |
| Default: DXVK, with the render graph and DCLF | none |
| Native Vulkan (no DXVK) | `CS_ORG_NATIVE=1` |
| Native Direct3D 12 (no DXVK) | `CS_ORG_NATIVE=1` and `CS_ORG_NATIVE_BACKEND=d3d12` |
| Without the render graph and DCLF, for comparison | `CS_ORG=0` |

The native modes are newer and less tested than the default. If a feature you use does not work in native mode yet, the game
stops at startup with a message that names it; remove the lines to go back. Please say which mode you used in every report.

## Cards with 8 GB or 6 GB

Keep Texture Streaming and VRAM Budget on, with VRAM Budget's threshold at 80%. They fit the textures to what is left: detail away
from the camera goes first, and what is on screen stays sharp for as long as it can. Everything else has to fit by itself, so when
memory is short, turn down what takes the most of it. Close other programs that use the graphics card too (browsers, recorders,
launchers): the card's memory is shared with them.

Where to start, with every effect on and DLSS Quality. This was measured on a larger card held to 7 GB and 5.25 GB, what an 8 GB and
a 6 GB card have left beside Windows. 4K was not tried at these sizes:

| Card | 1920x1080 | 2560x1440 |
| --- | --- | --- |
| 8 GB | fits | fits |
| 6 GB | fits | shadow maps at 2048 and Physical Sky off; with everything on it runs 300 to 400 MB above the 80% |

If the Texture Streaming page says "Detail held back" with more than 0 mips on screen, the settings are too high for the card.

Try these from the top. The savings are measured outdoors near Whiterun with DLSS Quality, within about 30 MB:

| Setting | Saves at 1440p | Saves at 1080p | What you lose |
| --- | ---: | ---: | --- |
| Upscaling at Quality instead of DLAA or native | 350 MB | 270 MB | some sharpness, and it is faster |
| Upscaling at Performance instead of Quality | 200 MB | not measured | more sharpness |
| Shadow map resolution 2048 instead of 4096 (`iShadowMapResolution` in `SkyrimPrefs.ini`) | 240 MB | 190 MB | softer, less exact shadow edges |
| Physical Sky off | 260 MB | 220 MB | its sky and volumetric clouds |
| Skylighting off | 140 MB | not measured | sky light and darkening under cover |
| Dynamic Cubemaps off | 130 MB | not measured | reflections of the surroundings on shiny surfaces |
| Terrain Shadows off | 110 MB | not measured | shadows of distant mountains |
| Terrain Blending off | 80 MB | not measured | the soft edge between ground and objects |

Screen Space GI saves nothing worth having: other effects take its memory when it is off.

## Turning it off

In this build the render graph draws the world through DCLF, so DCLF cannot be switched off while playing. Its switch on the
Drawcall Limit Fix page applies at the next launch. To see whether DCLF causes a problem, start the game once with `CS_ORG=0`
(above): the game then draws everything itself, as it does without DCLF.

## Known issues

- **One frame with objects missing** after a resolution or upscaler change, or after a change of the render target formats.
  After a format change the game can also pause for a few seconds while the new pipelines compile.
- **Physical Sky looks washed out without Linear Lighting.** With Post Processing in Vanilla mode, Physical Sky covers the scene
  in a bright haze. This also happens without DCLF and in upstream Community Shaders; turn Linear Lighting on with Physical Sky.
- **Native Vulkan on AMD RX 6000 GPUs: Physical Lens's ghosts and starburst can stop the game** (the GPU is lost). Turn those two
  effects off in native Vulkan on these GPUs, or use the default mode.
- **Light Limit Fix's local shadow cache stays off** while DCLF is loaded. The two would choose different shadow-casting lights,
  so Light Limit Fix's menu shows the cache as unavailable.
- **Sunlit ground, rock or wood turns dark for a moment** while you move quickly outdoors: a large shadow, often with a straight edge,
  that is gone after one or two frames. It is known in the default mode and native Vulkan.
- **RaceMenu hand overlays can disappear after you take gloves off.** Put the gloves on and take them off again to bring them back.
- **The world map behind a local map has no land** when you open the map indoors. The local map itself is right.
- **Cards with 8 GB of video memory or less can run out of it**, most likely in the native modes; the frame rate then drops sharply.
  See "Cards with 8 GB or 6 GB" above. A diagnostic capture taken while it is slow shows what filled the memory.
- **Frame generation (FSR frame generation, DLSS-G) is lightly tested** with DCLF: short runs in Whiterun and an interior, with HDR off. Please mention it in a report if you use it.
- **Occasional crashes** are under investigation, most often during long walks through busy areas with cells loading, and at
  load. A crash log helps a lot (see below).
- **Plugins that change scene objects directly** (node flags, fades, materials or alpha set without the game's own functions)
  can leave DCLF drawing an object as it was before the change. The compatibility monitor below finds these.

## The compatibility monitor

On DCLF's menu page, "Watch for changes other plugins make" turns on a check that runs while you play. It compares a slice of the
scene each frame with what DCLF holds, and lists every object that changed with no hook DCLF sees. Each entry names the
object's reference and its plugin. It does not change what is drawn. It costs a little CPU, so leave it off unless you are
testing.

A diagnostic capture (below) includes the monitor's report when the monitor is on. The report has every offender with its
reference and plugin.

## The diagnostic capture

When something looks wrong (slow frames, characters you can see through, objects in the wrong place), press "Create diagnostic
capture" while the problem is visible, then close the menu. The button is under Settings, Diagnostic Capture; the button on DCLF's
page opens it. Two seconds later Community Shaders turns on its GPU timings,
which can take a moment, and then records what it is doing for the time the slider sets (10 s by default). Then it writes
`CS-Capture-<date>-<time>.zip` next to the log. Explorer opens with the file selected, and the file is on the clipboard, so you
can paste it into a message.

The zip holds DCLF's state at the start and the end, what it did during the recording, the time each GPU pass took, how much video
memory and system memory the game used, a screenshot, your logs, your Community Shaders settings, your load order and your SKSE
plugins. Paths under your user folder are written as `%USERPROFILE%`.

It also lists every pipeline and shader DCLF made this session. `pipelines.csv` names each pipeline as GPU profilers show it, with
its shaders and depth state, and flags a pixel shader whose depth test runs after shading when it could run before.
`stages.csv` has what compiles each shader again outside the game.

When one part of the screen looks different from the rest along a straight line, take the capture in the same session, without
changing the upscaling quality or the resolution first: that can make the problem go away. The zip's `screen` folder has small
pictures of the game's internal screen buffers and the size each rendering step worked at.
In the native renderers the `frame` folder lists everything one frame gave the graphics card, step by step.

For a pattern on a surface (stripes or bands across a face or a wall, dots, a grid), put it in the middle of the screen and keep
it there until the capture ends. The zip's `screen\detail` folder has every pixel of the middle of the screen in each buffer the
lighting is made from, so the pattern shows in the buffer it starts in.
`screen\surface` has the lighting, normals and ambient occlusion of the whole picture, so a pattern on a character is caught wherever it
is on screen. Keep the character still.

For a shadow problem, take the capture outdoors while the wrong shadow is on screen and keep looking at it until the capture
ends. Shortly after it starts the sunlight looks wrong for under a second: that is the capture photographing the sun's shadow
maps, not a new problem.

For a menu problem (text or icons missing, white boxes where text or images should be), take the capture with that menu open:
open the game menu (inventory, journal, map, ...) and leave it on the part that shows the problem, press the Community Shaders
menu key (End by default) on top of it, press "Create diagnostic capture" under Settings, Diagnostic Capture, then close only the Community Shaders
menu. The game menu stays open behind it; keep it there, without scrolling, until the "Diagnostic capture written" message (about 15
seconds with the default length). In the native renderers the zip then has a `ui` folder: every menu draw of the first frames,
which texture each one read and whether it reached the GPU, and pictures of the menu's font and image textures. Its
`README.txt` explains the files.

A problem that lasts one frame is worth a capture too: the zip's `history` folder goes back several minutes before the click.

### After a crash or a freeze

Start the game again. When the last session did not close by itself, Settings, Diagnostic Capture says so and offers to package what it left:
its logs, the crash dump or the freeze report, and a capture the crash cut off. Press "Package its logs" and send the zip. You can do that at the
main menu, and the offer stays until you use it or press "Discard".
A crash dump is a copy of a part of the game's memory, so the paths in it still have your user name.

## AMD GPU capture

On an AMD graphics card, the "AMD GPU capture" setting under the capture button adds a file from AMD's Radeon Developer Panel to
the capture. Community Shaders starts AMD's tool (`CommunityShaders\bin\RadeonDeveloperPanel\RadeonDeveloperPanelCLI.exe`) in the
background when the game starts, so a change applies at the next launch. Leave it Off unless the developer asks for one:

- **Profile (RGP)**: one frame of GPU timings, taken in the middle of the capture. The game stops for a moment while it is
  taken. Pass names show in DXVK Vulkan and native Vulkan; native Direct3D 12 shows none. Each pipeline's register use and
  spills also go to the log.
- **Profile with instruction tracing (RGP)**: the same, plus the time each shader spends on each instruction. Take it when the
  developer asks which part of a shader is slow. The game stops for longer, and the file is several times larger.
- **Memory trace (RMV)**: every GPU memory allocation since the game started, written when the capture ends. It costs little
  while the game runs, but the file grows with the session and can reach hundreds of MB. A file over 512 MB stays where it is
  and the capture's `manifest.json` names it.
- **Crash dump (RGD)**: don't use it unless the developer asks for this mode by name. On an RX 7800 XT it froze or crashed the
  game at start, and the PC once crashed while AMD's tool was starting. When it works: if the GPU crashes or hangs, a dump and its summaries. The GPU runs somewhat slower with it on (on
  native Direct3D 12 the slower, detailed analysis is left off). After a crash, start the game again and take a capture: it
  includes this session's and the previous session's dumps.

The tool's files go to `Documents\My Games\Skyrim Special Edition\SKSE\AmdGpuCapture\<date>-<time>\` (its output in
`cli.log`); the four newest sessions are kept. The capture copies them into its `amd\` folder. The tool stops with the game.
In crash mode it keeps running after a crash so it can finish the dump, and the next launch stops it.

## Intel GPU capture

On an Intel graphics card in the native Vulkan mode, the "Intel GPU capture" setting under the capture button adds the graphics
driver's own counters to the capture. Nothing needs to be installed. Leave it off unless the developer asks for it:

1. Turn it on, then restart the game. The first start with it on compiles every shader pipeline again, which can take several
   minutes.
2. Load a save where the game runs badly and wait until the picture is complete.
3. Take a diagnostic capture as above. After the recording the game may stutter for some seconds while the counters are read.
   Stay in the game, out of menus, until the "Diagnostic capture written" message.
4. Send the zip, then turn the setting off again.

The zip's `intel` folder has one row per rendering pass (how long it took, how busy the shader cores were, what they waited for),
and the log says how the driver compiled each shader.

## What to send

For anything you can see while the game runs, a diagnostic capture is the one file to send. Otherwise, send these files from
`Documents\My Games\Skyrim Special Edition\SKSE\`:

- `CommunityShaders.log` from the session with the problem. Send it before you start the game again, because the next start
  replaces it.
- After a crash: `CommunityShaders.dmp` if there is one, and your crash logger's log (for example Crash Logger's).
- After the game froze or the screen went black: any `gpu-crash-*.nv-gpudmp` and `.nvdbg` files with that session's time.
- If the game hangs (a load that never ends, or a frozen picture): after 15 seconds Community Shaders writes
  `CommunityShaders-Hang-<date>-<time>.txt` and `.dmp` next to the log. They show what the game was waiting on, which no log
  can. Wait about 20 seconds before you close the game, then send both. If neither file appears, open Task Manager before you
  close the game, right-click `SkyrimSE.exe` on the Details tab and choose "Create memory dump file". Send the `.DMP` file it
  names.
- For a drawing problem tied to a mod: a diagnostic capture taken with the compatibility monitor on, after you saw the problem.

Please also say where you were (the cell or location), what you did just before, and whether turning DCLF off makes the
problem go away.
