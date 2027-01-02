# Debugging

What to use when something looks wrong, is slow or crashes.

Use `Dev-Fast` or another non-Release build. Before you look for a fault in the code, check whether it is
[a known effect of another mod](./mod-compatibility.md), and find out which modes show it.

## The modes, and what a difference means

The menu's Graphics API settings choose the mode for the next start. A switch overrides them.

| Mode       | Switch                         | What runs                                                      |
| ---------- | ------------------------------ | -------------------------------------------------------------- |
| Vulkan     | `CS_ORG_NATIVE_BACKEND=vulkan` | The default: the render graph, on a render thread of its own   |
| DirectX 12 | `CS_ORG_NATIVE_BACKEND=d3d12`  | The same on D3D12                                              |
| Lockstep   | `CS_ORG_NATIVE_LOCKSTEP=1`     | On either API: input, update and render in order on one thread |

- **Right only in lockstep:** the game and render threads race, or presentation interpolation is wrong.
- **Wrong on one API only:** a shader's build for that API, BasicRHI's backend, or the driver ([driver traps](./driver-traps.md)).
- **Wrong in every mode:** a feature, the scene renderer, the game or another mod. Switch features off one at a time, then start the
  game without Community Shaders.

## How switches are read

A switch is an environment variable. Mod Organizer 2 may not pass on the variables you set, so put them as `NAME=value` lines in
`CommunityShaders.env`, in the log folder (`Documents\My Games\Skyrim Special Edition\SKSE`). They apply at the next start. Community Shaders also reads
`CommunityShaders-DCLF.ini` in the same folder, for which the environment and `CommunityShaders.env` go first.

`src/Utils/SwitchTable.h` lists the switches of Community Shaders. The libraries list theirs:
[ORG](../../extern/OpenRenderGraph/docs/switches.md), [BasicRHI](../../extern/BasicRHI/SWITCHES.md). Release builds ignore the
switches of the kind `Test`.

## Pick the tool

| You see                                     | Start with                                                                                                                        |
| ------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------- |
| A problem on a player's machine             | A [diagnostic capture](#the-diagnostic-capture)                                                                                   |
| A wrong picture                             | The Texture Viewer (menu: Advanced, Shader Debug), or a capture's `pixel` and `contents`                                          |
| A flicker                                   | A recording of the window, frame by frame. Find the first render target that flickers                                             |
| An object missing or in the wrong place     | `CS_DCLF_PARITY=1`, which compares what is drawn with the game's scene and logs the differences                                   |
| Wrong values in a buffer                    | `org::RunReadback` in your branch. Never wait for the result: a wait hides the timing faults you look for                         |
| API misuse, missing barriers                | The [validation layer](#validation)                                                                                               |
| The HLSL is right and the result isn't      | The driver's code for it: `BASICRHI_VK_DUMP_ISA=<folder>`                                                                         |
| Slow frames                                 | A capture's `timing`. Then `CS_GPU_EVENT_TIMERS=<frames>` or [hardware counters](./nsight-perf.md) for the GPU, Tracy for the CPU |
| High or growing memory                      | A capture's `memory`, and `end/vram.json` for video memory                                                                        |
| A crash, a hang or a lost device            | [Crashes and hangs](#crashes-and-hangs)                                                                                           |
| The game stops at an Address Library lookup | `tools/re/address_audit.py`, which checks every id against each game version's library                                            |

When you compare frame times, use the same save, place, hour and weather, with no frame limit and no validation. Keep the
game window in focus, or frame generation stops. Wait until the pipelines are compiled, and alternate the two builds.

## The diagnostic capture

One zip with the logs, settings, timings, memory, a screenshot, and everything one frame gave the GPU. It works in every build. Ask a
player to press "Create diagnostic capture" in the menu while the problem is visible, without a resolution or upscaling change
first. The file is `CS-Capture-<time>.zip` in the log folder.

Read it with `tools/capture/capture.py`, `summary` first. `--help` lists all commands.

```bash
python tools/capture/capture.py summary <zip>            # what is wrong or missing
python tools/capture/capture.py timing <zip>             # frame times, waits, and GPU time per pass
python tools/capture/capture.py pass <zip> <name>        # a pass: its commands, inputs and outputs
python tools/capture/capture.py contents <zip> <name> --pictures <dir>   # what it wrote
python tools/capture/capture.py pixel <zip> <x> <y>      # the object at a pixel, and where its colour came from
python tools/capture/capture.py mesh <zip>               # meshes with wrong data
python tools/capture/capture.py memory <zip>             # who holds the system memory
```

- The timing of every pass costs time itself, so don't compare the frame rates of captures with those of normal play.
- `contents` shows the memory after a pass. If a pass declares a write and doesn't make it, you see what was there before, often
  another texture.
- For a wrong pixel, `pixel` finds where a NaN starts. A value that is merely wrong has no mark: compare the listed values yourself.
- On AMD and Intel GPUs, a setting under the capture button adds the vendor's own GPU profile from the next start on. Don't ask a
  player for AMD's "Crash dump (RGD)" mode lightly: the tool can freeze the game at start, and has locked up a machine on D3D12.

For a mouse, keyboard or gamepad that does nothing, follow the event from the device to the game. The files hold counts, never which
key was pressed:

1. `input-devices.json`: the controllers Windows lists, the loaded input DLLs, and who owns the game's XInput functions.
2. `start/input.json` and `end/input.json`, `inputThread`: what our own thread reads from the same devices, apart from the game.
3. `devices` there: the events the game's poll made, those the open Community Shaders menu held back, and those that reached the end of
   the game's dispatch. `gamepad.lastRead` is the game's own device object.
4. `controlMap`, `menuControls` and `playerControls`: what the game would do with an event. `withoutAnAction` counts the events that no
   open context uses. `contextsMissingInTheFile` is above 0 when the game's `controlmap.txt` is older than the game: then connecting a
   gamepad crashes it.
5. `input-hooks.json`: who hooks the poll, the dispatch and the gamepad test, who listens, and the game's input settings.

The columns `input_polls`, `gamepad_events_made` and `gamepad_events_reached` of `frames.csv` show the same over the captured frames, so
ask the player to move a stick while the capture runs.

For a picture that stops for a moment, start with `history/slow-presents.txt`: the last slow presents since the game started, so the player can
press the button after it happened. Each has the stack of the thread that presents, read while it was stuck. The innermost DLL that isn't
Windows' own is usually the one that waits. `history/presents.csv` has a row for each of the last presents:

- `call_ms` is the swap chain's own `Present`, with frame generation in it. `waits_ms` and `image_ms` come before it. A long
  `interval_ms` with a short `whole_ms` means that the frame came late, so look at `frames.csv` instead.
- `marker_id`, `constants_id` and `inputs_id` are the frame's ids with Reflex and DLSS-G. With inputs, the three are equal.
- `camera_turn_deg` is the camera's turn since the present before.

To add your feature's state to the zip, call `RegisterSnapshot` (`src/Diagnostics/Capture/Helpers.h`), as the
[feature template](../new-feature-template/NewFeature.cpp) does. Code that gives a command list or a queue to a vendor library must note
that with `rhi::notes::Opaque` or `org::capture::NoteOpaque`. Otherwise the captured frame has a gap that nobody can see.

## Crashes and hangs

Save the log folder before you start the game again: a new start writes new logs. If the menu then offers "Package its logs", that zip
has the last session's logs and dumps.

- **Crash:** the `[CRASH]` lines in `CommunityShaders.log`, and `CommunityShaders.dmp` beside the game's executable. Lines
  with `first-chance exception` can be harmless. A crash logger plugin names an address after the nearest symbol it knows, which can be the wrong
  function, and may end the game before the dump is written.
- **Hang:** after 15 s without a frame, `CommunityShaders-Hang-<time>.txt` beside the log has every thread's stack, the stuck one first.
- **Lost device:** set `DXVK_DEBUG=hang` and make it happen again. Without these markers the log can't say how far the GPU got. Then try the
  [validation layer](#validation). On NVIDIA, a build with `AFTERMATH=ON` also writes a `.nv-gpudmp` for Nsight Graphics. Its shader
  hashes are of rewritten modules: find them with `BASICRHI_VK_DUMP_LOWERED=<folder>`, on the same build and GPU.
- **Memory used after it was freed:** `ORG_GPU_LEDGER=2` in a `Dev-Fast` or debug build, with `ORG_GPU_LEDGER_HANDLES=1` for textures read
  through descriptors. Findings are `[GPULEDGER]` lines ([the checks](../../extern/OpenRenderGraph/docs/gpu-memory-ledger.md)).

A rare fault needs many tries to show that a fix works: at one loss in twenty starts, about 60 clean ones. Run the unfixed build again at
the end, because a GPU fault can leave a state that outlives the game.

## Validation

`CS_ORG_NATIVE_VALIDATION=1` turns on Vulkan's validation layer, or D3D12's debug layer. Messages go to `CommunityShaders.log`. On Vulkan,
choose the checks with the layer's own variables, such as `VK_KHRONOS_VALIDATION_VALIDATE_SYNC=1` or `VK_KHRONOS_VALIDATION_GPUAV_ENABLE=1`.
On D3D12, `SARP_D3D12_GPU_VALIDATION=1` adds GPU-based validation.

- The Vulkan layer reports each kind of message 10 times at most. `VK_KHRONOS_VALIDATION_DUPLICATE_MESSAGE_LIMIT` raises that.
- Synchronization validation doesn't see reads through descriptor heaps, which is most of the scene's. No message there proves nothing.
- These come from the vendors' libraries, not from us: `VkDeviceCreateInfo-ppEnabledExtensionNames-03328`,
  `VkImageMemoryBarrier-newLayout-01198` (Streamline), `vkQueueSubmit2-semaphore-03868`, `vkAcquireNextImageKHR-semaphore-01779` and
  `VkGraphicsPipelineCreateInfo-pDynamicStates-00749` (FSR frame generation).
