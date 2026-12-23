# The diagnostic capture

The player's report of a problem. The menu's "Create diagnostic capture" (Settings, Diagnostic Capture) arms it, and it starts two seconds
after the menu closes, so the menu is in neither the screenshot nor the timings. The diagnostic capture key and `capture[=<seconds>]` (a
test step) start it at the next Present. It records for the slider's time (10 s by default), then a worker writes `CS-Capture-<time>.zip` beside the log with
Windows' `tar.exe`. If the zip fails, the folder is kept. It runs with DCLF off, not installed or unavailable too. The parts that
need DCLF's scene work say "skipped" in the manifest. Everything in it works in Release builds.

The capture is made of sections. `src/Diagnostics/Capture/` is the core: the phases, the sections' order, deadlines and size limits,
the manifest, the redaction and the zip. It includes nothing of the game or a feature (`tools/layer-rules.txt` checks that). The general
sections (logs, memory, frame timings, environment, traces, the AMD and Intel GPU captures) are in `src/Diagnostics/Sections/`, DCLF's in
`Features/DrawcallLimitFix/Diagnostics/Capture/CaptureSections.cpp`. A feature registers its own: see
[Adding something to the zip](#adding-something-to-the-zip).

A section that throws, misses its deadline or passes its size limit is noted in the manifest under its name, and the others go on. A
cancel, in any phase, turns off everything the sections turned on and deletes the capture's files. The cs-test configs `capture-cancel` and
`capture-faults` check both in the game, and `tests/DiagnosticCapture` checks the core alone.

## The window

Before the window starts, the capture turns on what it times:

- The render graph times every pass of every epoch (`RenderGraphRuntime::BeginCaptureTiming`), as while the profiler is in use. The kept
  recordings switch to a timestamp per pass, even when `CS_ORG_RECORDING_TIMESTAMPS` chose another mode, and the main colour pass's
  sub-ranges (decal depth, main, its draw families, decals and their groups) are timed with them, in Release too.
- The main passes record pipeline statistics (`PassStatsCapture`), as under `CS_DCLF_PASS_STATS`.

Before that it takes the `mesh/` folder, which stops the game once for the time it takes to read the drawn meshes back. Its extra passes are
gone again before the window starts.

Both re-record the kept recordings. So the window starts once an epoch timed per pass has completed (DCLF's main opaque epoch when
DCLF draws). If none completes within 10 s the window starts anyway, and the manifest's `gpu timing` says so. Without the render
graph (plain D3D11) the window starts at once and the GPU columns are empty.

How it reuses the reports:

- The log tee (`Utils/LogTee.h`) copies every line logged during the capture into `capture.log`.
- At the start and the end the capture calls `Reports::Flush`, which ends the report window on every clock (`Due`, `Crossing`,
  `Window`). So `capture.log` begins with the window before the capture (the time leading up to the click). Then comes one
  window that covers exactly the capture.
- While it records, `Reports::FullStatistics()` is true, so that window holds the full `CS_DCLF_STATS` report. Counters that are
  only kept under `CS_DCLF_STATS` (the frame data writes, the MainBuild part timings, the shadow cull counters) stay empty.
- The capture's telemetry phase replaces a running `telemetry` one.

## The bundle

| File | What it answers |
|---|---|
| `manifest.json` | The window's frames and times, and each section's state: ok, skipped or failed and why. |
| `environment.json` | Build, game runtime, GPU, DXVK or native, DCLF installed / on / faulted / unavailable and why, every switch set, observers left on (a `warning` when any is: they slow the normal path), requested and active toggles, the graph's pipeline and cell kind, uptime and CPU time. |
| `features.json` | Every CS feature (loaded, version, disabled) and each DCLF integration's status line. |
| `settings.json` | The whole CS settings (`State::SaveToJson`). |
| `<feature>.json` | In `start/` and `end/`. What a feature decided and from what: `ssgi`, `upscaling` (the method set, the one the hardware leaves and the one the frame runs, the window's state, the last frames' steps), `frame-generation` (who presents, who should, what a switch waits for), `skysync`, `terrain-shadows`, `terrain-blending`, `post-processing` (who owns the tonemap, the chain) and `simulation` (the lane's rate, its passes and waits). A feature that is not loaded has none: `features.json` says why. |
| `history/` | What happened before the click too, from rings that are always on: see [The capture's history folder](#the-captures-history-folder). |
| `loadorder.txt`, `location.json` | The plugins in order; the player's cell, worldspace and position (read on the main thread). |
| `frame/` | Native only. One whole frame as the GPU got it: every submission, list, pass and command, and the objects they name. See [The capture's frame folder](#the-captures-frame-folder). |
| `shadows/` | Native only. What the sun's shadows were made from: see [The capture's shadows folder](#the-captures-shadows-folder). |
| `screen/` | Native only. Which screen buffer has the wrong size and which pass made it (`Diagnostics/Screen/`), with the findings first in `summary.txt`; the folder's `README.txt` describes each file. `passes.csv`: every pass of the frame, the areas, viewports, scissors and group counts it was given, and the size each fits. `buffers.csv`: every screen-sized texture, its last writer and its pictures. `before/`: what an earlier frame left, at its first read. `used/`: every buffer after its last write, and the composite's inputs. `surface/`: the lit colour, the normals and the ambient occlusion right before the composite, every texel. All of one frame, the anchor (`frame/b/`). `size-history.csv`: the session's changes of size and upscaler. |
| `portals.txt` | In a cell with a portal graph with rooms (interiors). One `CS_DCLF_PORTAL_DUMP` dump, whatever the switch is set to, taken at the window's first walk: `[walk]` holds the walk's lines (start rooms, each portal crossed and why, the occluders, every program against the engine's visibility map, the reached programs' streams, records and plane sets, the shared-node programs, the scene lists by room). `[roots]` holds the next full judge's lines: the summary, an `every root:` line per root, then the sample with chains and the engine's cull path. Each part keeps its first 20,000 (walk) or 40,000 (roots) lines and says how many it left out. `[room placements]` lists the player's cell's room placements from a ring of the last 2,048 placements in interiors with rooms, kept while SceneWriterFramework grants `cell-placement-calls` (the same fields as `CS_DCLF_PORTAL_DUMP=2`'s `room placement` lines, without the callers); it says when the ring is off or has wrapped. With no dump and no placements for the cell (an exterior), the file is left out and the manifest says why. The lines do not go to the log. |
| `portals/` | The portal history (`Features/Portals/Diagnostics/PortalHistory.h`), a row per frame of the window, whatever `CS_DCLF_PORTAL_DUMP` is set to; the folder's `README.txt` describes each file. `walks.csv`: every main walk (its camera, widening for late look and pad, the rooms it reached, its context's generation). `views.csv`: every render frame's drawn camera against the walk its programs came from (the look's angle past the walk, past its widening or not) and the dump's roots in the drawn view by their programs' answer. `roots.txt`: those roots tested against every frame's programs (PortalPrograms.hlsli's test on the CPU) while their bound is in the drawn view: the ones the walk's view planes culled, the ones that flipped between visible and culled, with frames and reasons, and the totals per room. `graph.txt`: the graph at the first walk and at each change (rooms with bound, multibound, cull mode, lights and children outside the bound; portals with their rooms and shared nodes; DCLF's indexes against the graph's lists), the rooms' bound changes in the window, and the session's graph timeline, kept whether or not a capture runs (the graph, its rooms and portals, and each shadow light's first selection with its engine rooms then). `lights.csv`: every shadow light candidate of every selection with its verdict, DCLF's walk, the engine's rooms before and after native places it again, the rooms holding it, slot and mask index, flagged `ENGINE-DIFFERS`, `STALE`, `PLACE-DIFFERS` or `NOT-HOLDING`. `strict-lights.txt`: each portal-strict light (Light Limit Fix's strict flag) when its engine rooms change. `shadow-picks.csv`: the render side's shadow lights per render frame, picked and why, mask, slices and whether DCLF drew their maps. With no walk of a graph with rooms in the window the files say so. |
| `engine/` | On SE 1.5.97 and AE 1.6.1170 with the simulation lane, in every build. What each game update took and what the game's threads waited for: see [The capture's engine folder](#the-captures-engine-folder). |
| `modules.txt` | Every loaded DLL with its file version. |
| `mesh/` | When DCLF draws on the render graph, in every build. Which object drew each pixel of one frame, and whether its mesh's bytes are still the engine's: see [The capture's mesh folder](#the-captures-mesh-folder). |
| `late-look.txt` | In `start/` and `end/`, when late look is installed (native, Camera Latency Fix loaded). The settings as adopted, whether True Directional Movement is loaded and third-person yaw unlocked; late look's counters (game updates Community Shaders turned the camera in, and those it left to the game; renders corrected, and the ones left uncorrected and why: each lock, no look block, no view, nothing to turn; how far the game's camera stood behind CS's angles); the early poll's counters; the input thread's and tap's; the game's look settings and the gains they give; and the last snapshot's look state, with every lock reason the capture found and the camera state. `end/` adds `[hooks]`: whether each of Camera Latency Fix's hooks still holds its site and where it calls on to, every slot another DLL replaced in the camera states', look handler's, player controls', movement agent's, mouse device's and PlayerCharacter's vtables, and every entry detour or call into another DLL inside the functions they reach. Its counters also go to `capture.log` at the window's end. |
| `late-look/` | With `late-look.txt`, a row per event of the window. `applies.csv`: each game update's look application (whether Community Shaders turned the camera or left look input to the game, and why), the counts, the turn asked for and made (a pitch limit can hold it), and the angles after. `renders.csv`: each render's outcome (corrected, or why not), lock and its reasons, camera state, the counts applied against the counts read, the gains, how far the snapshot camera stood from CS's angles, the turn made, and whether the pitch limit held it. `updates.csv`: each new snapshot's look block (lock reasons, counts applied, CS's and the snapshot camera's angles, gains, the game's own turn). |
| `motion/` | Builds with `CS_DCLF_DIAGNOSTICS` only. How even motion is (native), in ms since the window's start. `updates.csv`, a row per game update: the time since the one before, how much of it was the update-rate cap's wait and how much work (`work_ms`), the game time stepped, the simulation step carried (its number, game seconds and seal), and where the player and the camera stood. `renders.csv`, a row per render: the snapshot drawn and, for the main and the lane presentation clock, `shown_rate` (how fast shown motion ran since the last render: 1 is even, 0 stands still, over 1 catches up), the blend's alpha, how far presentation time is past the newest sample (`ahead_ms`, over 0 is a late update), period, margin and delay; then the drawn eye. Uneven `interval_ms` in `updates.csv` is the game thread's: look up its long zones in `telemetry/capture.stalls.csv` by time. Even updates with an uneven `shown_rate` are the clock's. |
| `poses/` | Native, when DCLF draws (`CS_CAPTURE_POSES`, default on). Every actor's skinned geometry once and its bones every update and render, to rebuild and replay the skinning offline: see [The capture's poses folder](#the-captures-poses-folder). |
| `water/` | When DCLF is installed, in every build. What moves the water's surface, over the window (`Features/Water/Diagnostics/WaterTrace.h`). `summary.txt`: the findings (what stood still and why), then how far the water clock, the reflection timer and game time ran, the flow map, and what the water updates did. `materials.csv`, a row per drawn water material: its water form, objects, flowing objects and distant tiles, how often its normal scroll changed as the engine wrote it and as DCLF sent it, whether a normals entry of the water system points at it, the form's speeds, the amplitudes and the normal maps. `updates.csv` (native), a row per water update: whether the engine ran it, the state it decides by and the clock before and after. `kicks.csv`, a row per time DCLF read the materials. `renders.csv`, a row per render: the reflection timer drawn and the game time it stands for. CPU values only. Then where the water is (`Features/Water/Diagnostics/WaterShapes.h`): `shapes.txt`, the findings first: every water shape DCLF tracks and the first reason one was not drawn, in the order the frame meets them: app-culled (by a LOD gate holding its block, or by the engine), held out of DCLF's set, left to the engine (refused by the water port or ineligible), no slot, waiting, then DCLF's water cull on the GPU (frustum, HZB, not drawable); the distant water not drawn, nearest first; a table of outcomes by placement (LOD tile, LOD, procedural, cell or static). `shapes.csv`, a row per shape: placement, terrain LOD level when an ancestor's name has one, distance and bound from the frame's placement rows, the CPU's frustum test with the colour latch, the GPU's verdict, outcome, Core's verdict, slot, veto, wait, the app-culled ancestor, the LOD gate marking an ancestor, and the ancestors' names. `lod-gates.csv`, a row per LOD gate held in the window: when it opened, flipped and retired, how long it stayed open, its incoming and outgoing roots and geometries, and how many geometries it still waited for. The census samples the shapes at each walk's end. At the window's end the main view's visibility words are copied for the shapes' slots, and read when the GPU is done. |
| `start/`, `end/` | `snapshot.txt` (the menu's "This frame" lines, the scene executor's queues and `ParallelFor` waits, the integrations, the render-thread growth census), `fades.json` (the fade census), `scene-growth.txt` (the scene lane's growth census), `vram.json` (the VRAM attribution: rows, heaps, the device-local reconciliation and `nonLocalReconciliation` for the other heaps, and the kernel's figures under `kernel`), `memory.json` and `address-space.csv` (below). |
| `drawn-audit.txt` | In `start/` and `end/`. What the frame draws with, from CS's own copies only (no engine reads, so it is in every capture): placement rows and palette bones with values no engine transform has (not finite, all zero, far, collapsed, huge or non-uniform scale, sheared), how many of those are in a set (drawn), skins with a bone far from their bound (exploded), palette blocks that share rows or run past the palettes, and each drawn material's textures against their imports (bound to nothing or the null texture, index differs, import replaced, stale streaming window). The first few of each are named by slot, flags, set phases and owner form; streamed textures by file. It cannot say which texture the nif asks for: the engine's texture set is not copied. |
| `memory.json` | In `start/` and `end/`. `summary` in MB answers "VRAM or RAM": `vramMB` (the kernel's count of this process's video memory), `sharedGpuMB` (system memory the GPU maps for it), `privateMB` (the commit charge), `workingSetMB`. Then the full figures: the process (`GetProcessMemoryInfo`), the machine (`GlobalMemoryStatusEx`: RAM, commit limit), `kernelGpu` (`D3DKMTQueryVideoMemoryInfo` for the game's adapter: local and non-local usage, budget, reservation), DXVK's Vulkan heaps (`usageAtBudget` where AMD clamps the usage at the budget), the graph device's two segment groups and BasicRHI's live ledger by site. |
| `intel/` | With the "Intel GPU capture" setting on: `passes.csv`, the driver's hardware counters per render graph pass, measured after the window's end, and `counters.csv`, every counter this GPU has. `isa/` has the machine code of the four lighting pipelines the most objects use, listed in `isa/index.csv`; `python tools/intel-isa.py <zip>` writes their assembly, on any PC with an Intel graphics driver. The log's `PipelineStats` lines have each pipeline's SIMD width and scratch memory. |
| `address-space.csv` | In `start/` and `end/`. A walk of the process's address space (`VirtualQuery`): committed bytes by type (private, mapped, image) and protection, images by module, and the 200 largest private and mapped allocations, each named by the module at its base when there is one. Written on a worker. |
| `texture-streaming.json`, `.tsv` | In `start/` and `end/`, when textures are streamed. The controller's figures at its last tick (budget, target, use, what is not windows, the allowance, the pull-back by distance and on screen), and a row per streamed texture: its full, resident and wanted top mip, longest side and bytes, whether it is pinned, and the footprints asked for. |
| `end/driver-memory.json` | BasicRHI's driver objects (pipelines, command pools and buffers, query pools) and, on a Vulkan device with `VK_EXT_device_memory_report` (unless `BASICRHI_DEVICE_MEMORY_REPORT=0`), the driver's own memory by object type and heap. An adopted (DXVK) device has no report: the manifest says "skipped: adopted device". |
| `end/live-memory.csv` | BasicRHI's live ledger, written once at the end: on Vulkan every `vkAllocateMemory` not freed (site, kind, name), on D3D12 the totals by site and kind. `live-memory.csv.resources.csv` lists every live resource with its memory. |
| `frames.csv` | One row per Present: Present-to-Present ms, DCLF's render-thread µs in the last finished frame, the wait for a scene snapshot, frames since the last scene pass, epochs not ready, the executor's queues by domain, loading, running, CPU pipeline, interior. Every 10th Present: `vram_mb` (the driver's device-local usage; in plain D3D11 the kernel's), `budget_mb`, `non_local_mb`, `private_mb` and `working_set_mb`, and the GPU's clocks, power and temperature, carried between. Every Present: `render_wait_ms` (the render thread's wait for the GPU or the display) and the threads' CPU times. Then the GPU columns of the epochs submitted under the row's `render_frame`: every epoch's span, each DCLF epoch's span, the main opaque passes' exclusive total, and its largest passes and sub-ranges by name. They are empty where nothing was timed. A System Direct3D 11 capture adds `gpu_d3d11_frame_ms` and a column per section of the frame. |
| `gpu-passes.csv` | Every timed range of every epoch in the window: render frame, epoch, kind (`span`, `pass`, `sub`, `barrier`, `other-queue`), name, inclusive and exclusive ms, and the begin in ms on the queue's clock, the same for every epoch. Ranges under a microsecond are left out. The timestamps cost GPU time, most of it between passes, so a timed native frame is longer than a plain one. Compare modes by frame times from outside the capture. |
| `gpu-summary.txt` | The window's GPU time per epoch, per frame: span with p50, p95 and max, the passes' exclusive total, then each pass, sub-range, barrier batch and other-queue pass. It covers exactly the window, unlike the report window in `snapshot.txt`. It starts with the frame time, the render thread's wait, the threads' CPU times and the GPU's clocks, in every mode. In System Direct3D 11 the GPU times are D3D11 timestamps: the frame, its sections (the engine's phases) and CS's passes in them. |
| `pass-stats.csv` | The main passes' pipeline statistics (depth, depth phase two, colour, decals): input-assembler vertices and primitives, vertex and pixel shader invocations per run, averaged over every run's last results sampled every 10th Present. |
| `telemetry/` | The BasicTelemetry phase `capture`: frames, scopes (the render graph's and DCLF's own zones), `capture.stalls.csv` (every zone of 2 ms or more, working or waiting: `cpu_ns` and `off_cpu_ns` tell which), and `capture.threads.csv`, each DCLF zone's count, total and longest time on each thread, by name. `top_level_ns` adds up to a thread's DCLF time; the log line `DCLF zone time by thread` lists the busiest threads. |
| `capture.log` | Every line logged during the capture, with the two flushed report windows. |
| `compat.txt` | The compatibility monitor's report, when it is on. |
| `screenshot.*` | With a render graph, the frame after the request, while `screen/` is taken. Without, the window's first frame. |
| `logs/` | `CommunityShaders.log` (its first 1 MB and last 32 MB), the DXVK logs and device fault dump, `CommunityShaders-DCLF.ini`, `CommunityShaders.env`, and the [hang reports](./dclf-validation.md#hangs) (`.txt` only). |

The text files have the user's profile path replaced with `%USERPROFILE%`.

## Reading a capture

Start with `python tools/capture/capture.py summary <zip>`. It lists what the capture shows to be wrong and which parts were skipped or
failed.

- **Slow frames.** `telemetry/capture.threads.csv` says which thread spends DCLF's time and in which zone. In `frames.csv`, compare `present_ms` with `dclf_render_thread_us`. A long Present with
  little DCLF time is not DCLF's render thread. A growing `scene_lag_frames` or queues that stay full mean the scene work falls
  behind. In `environment.json`, check `graph.cpuPipeline`, any `observers` and `warning`. Then compare the two growth censuses for
  containers that grew during the window. `telemetry/capture.stalls.csv` names the scopes that were off the CPU.
- **Uneven or late game updates, or input that feels uneven.** `engine/summary.txt` says where the median, the p95 and the longest update spent their
  time, which jobs held the main thread's waits and whose code waited. `python tools/capture/capture.py engine <zip> [zip2]` prints it, or sets two captures
  side by side.
- **Memory.** `end/memory.json`'s `summary` says where the memory is. A `vramMB` at `vramBudgetMB` with a large `sharedGpuMB` is video
  memory oversubscribed: the driver moved part of it to system memory, and passes that read it get slow. `vram.json`'s
  reconciliations say who holds each heap's memory; `kernel` there is the same process figure the driver's heaps are compared with.
  A large `privateMB` with a small `sharedGpuMB` is the process's own RAM: `address-space.csv` names the module or the allocation.
- **Slower than System Direct3D 11.** Take one capture in each mode from the same save, without moving. Compare the first lines of the two
  `gpu-summary.txt` files: no render thread wait in the slower one means the CPU limits it, and a lower GPU clock means the same work
  takes longer. Then compare `Frame` with the epochs' spans, and the sections with the epochs that draw the same thing. Timing every pass slows a
  render graph's frame and hardly a D3D11 one, so compare frame rates read outside the captures.
- **Slow GPU passes.** `gpu-summary.txt` splits each epoch into passes; "CS DCLF: main opaque" holds the sky, decals, shadow mask,
  culling and barrier batches as well as the draws. Its `sub` lines split the colour pass. `pass-stats.csv` says how much geometry and
  how many pixels the main passes shaded. Compare `gpu_main_opaque_ms` in `frames.csv` with `non_local_mb` over the window.
- **Part of the screen lit differently, with a straight edge.** `screen/summary.txt` names the pass or the buffer that kept an earlier render size. With no finding, look through `screen/used/` for
  the first buffer that shows the edge, and at its writer in `buffers.csv`. The finding needs the session to have used a smaller render size (`size-history.csv`).
- **A pixel with the wrong colour.** `python tools/capture/capture.py pixel <zip> <x> <y>` names the object, mesh, draw and material at that pixel of
  the screenshot, then follows its colour back: which pass wrote it, the value it left, what that pass read there, and so on. A NaN is
  followed first, down to the pass it starts in. A wrong value has no mark, so compare the listed values with what each pass should give.
- **Water that does not move.** Take the capture with the water on the screen and the game not paused. `water/summary.txt` names what stood still:
  the engine's water update, its clock, a material no normals entry writes, zero speeds, a missing normal map, the rows DCLF sent or the
  time the renders drew. Still water moves by its normal maps' scroll, flowing water by the reflection timer along the flow map. For flowing
  water also search `logs/CommunityShaders.log` for `[Flowmap]`. With no finding, the fault is past the CPU values: the rows' upload, the
  shader or the flow map's contents. A finding about distant tiles alone is also there when nothing is wrong near the player: Unified Water's
  tiles scroll only while a loaded water shares their material.
- **Water missing.** Take the capture with the gap on the screen. `water/shapes.txt` lists the water not drawn, nearest first, with the reason.
  `hidden by a LOD gate` names a gate that kept the block it came with hidden; `lod-gates.csv` says how long it stayed open and how many
  geometries it waited for. `engine (refused)` and `engine (ineligible)` are drawn by the engine, which the capture does not follow. `frustum`,
  `hzb` and `undrawable` are DCLF's water cull; `frustum (CPU disagrees)` is a bound the CPU finds in view. `drawn` with water missing on the
  screen is past the cull: the water mask or the surface. Water the census never tracked is not listed: the counts by placement then show no
  LOD rows.
- **See-through actors.** `end/fades.json` lists every root whose fade is below 1, or whose node, mirror and row disagree. Each
  row has the actor's form ID and name, the three values, the root's bits and generation, the frame of DCLF's last store, and
  `lastWriter` (the path that last wrote its fade). `totals.refreshNoMirror` counts the fade refreshes dropped because the mirror
  had no record.


## The capture's engine folder

One update runs from the end of the frame-job wait's callbacks to the next one's. `summary.txt` answers the usual questions; the rows beside it are for
your own. All times are in ms, `start_ms` and the like from the window's start.

| File | A row |
|---|---|
| `updates.csv` | An update: its interval, CPU time and kind (`lane`, `main-only`, `paused`), `pass_ms` (what the log's "lane pass" times) and `outside_pass_ms`. Then the parts, `player_ms` to `tick_ms` and `unaccounted_ms`, which add up to `interval_ms`. |
| `spans.csv` | One part of the main thread's time by name, with `self_ms` for what no part inside it covers. |
| `list-rounds.csv` | A round of a job list: when it began, when its first job started and its last one ended. |
| `list-waits.csv` | A thread's wait for a list, how long it was blocked, and the job of the round that ended last. |
| `entries.csv` | A job: its list, round, function (a number of `functions.csv`), thread, start, length and CPU time. Jobs of one function under 20 µs that a thread ran one right after the other share a row: `jobs` is how many, `longest_ms` the longest. |
| `waits.csv` | A blocking system call of 50 us or more, or a run of short ones from one place (`calls`): thread, part, `owner` (the first module that is not the C++ runtime) and the stack. |
| `functions.csv`, `threads.csv` | The numbers' names. A function is named when `EngineNames.h` has it, else by module and offset. |

What the columns of `updates.csv` hold:

- `join_wait_<reason>` waits for the last step's tail; `join_work_<reason>` is what the join then runs on the main thread. The join of a lane pass
  is inside `pass_ms`, and so is `rate_cap`.
- `frame_job_wait`, `ui_job_wait`, `read_window_wait` (another plugin is about to write bones), `havok_wait` and `park_wait` are waits too.
- `player`, `engine_calls` (the calls the lane hooks), `capture`, `game_frame`, `game_half`, `engine_frame` and `tick` (Community Shaders' callbacks) are work.
- There is no column for the copy group: the main thread never waits for it.
- `unaccounted_ms` is time no part covers, so the engine's or another plugin's code: `after_tick` (Main::Update after the callbacks), `between_updates` (the
  message loop), `before_pass` (Main::Update up to the lane's first call) and `in_pass`. `unaccounted_cpu_ms` of it ran on a CPU, `unaccounted_wait_ms`
  is in `waits.csv`, and `unseen_off_cpu_ms` is the rest: the thread did not run, and no wait was seen.

`waits.csv` comes from the import tables of the game, the plugins and the C++ runtime, which point at Community Shaders while the window is open
(`src/Scheduling/ImportWaits.h`). It does not see:

- a call through a pointer from `GetProcAddress` or a delay-loaded import, and one that another hook took first (the summary lists those imports);
- waits inside Windows' own modules, such as a driver's, D3D's or a window message's;
- a lock that spins without a system call. It counts as CPU time;
- a thread another program pushed off its CPU, or a page fault. Both show only as `unseen_off_cpu_ms`.

The job threads' waits are recorded while they run jobs, and the render and submission threads' always. The recorder is `src/Scheduling/EngineTrace.h`.
With no capture running each of its call sites costs one relaxed load.

## The capture's history folder

A fault that lasts one frame is over before anyone can click. These rings have a fixed size, are always on and cost a few stores an event.
Every time is in seconds from the window's start, so what happened before it is below 0.

| File | What it holds |
|---|---|
| `events.tsv` | The session's last 1,024 events of each kind. `build`: a graph build asked for and by whom, attached, refused, and the build service's warnings and errors. `size`: a change of the display size, the render size or the upscaler, and who wrote it. `skipped`: an epoch that did not run, or a scene pass that was left out, and why. `long-frame`: a present 50 ms or more after the one before. Lines with `#` at the top say how many older ones were replaced. |
| `frames.csv` | The last 8,192 presents: the time since the one before, the render thread's wait in it, and whether the world, a menu, a loading screen or the map was up. |
| `submissions.csv` | The last 8,192 submissions of an epoch's graph: the run (lease, generation, copy) and its batches. `logs` has a number per batch: the recording's `id` in `frame/recordings.jsonl` when that one has it, `-` for a list without a log or one made at its submission. |

`python tools/capture/capture.py summary <zip>` counts the events by kind and shows the last of each. The code is `src/Diagnostics/History/`;
`History::Note` adds an event, from any thread. The submissions are the render graph's own (`org::capture::SubmittedRuns`).

## After a crash, a hang or a lost device

Nothing new runs in a crash handler. Each session leaves a note beside the log (`CommunityShaders.session`) and takes it away when it closes, so
the next start knows that the last one did not close, and looks for what it left (`src/Diagnostics/Sections/Recovery.h`):

- the crash dump and the crash logger's file, the hang report, the GPU crash files and the GPU ledger's reports, all written while that session ran,
- its logs, which the new session keeps as `*-Last.log` before it opens its own,
- captures cut off when the game ended, as folders without a whole zip.

The menu then shows what it found above the capture button, with "Package its logs" and "Discard". The offer stays over later starts until one of
them is used. The zip has the same name as any other and these files:

| File | What it holds |
|---|---|
| `manifest.json` | `recovered`: how the session ended (`crash`, `hang`, `device-lost`, `capture-cut-off`, or `unknown` when it left no fault file), when it began, and each fault file's kind. |
| `logs/` | The last session's logs, `CommunityShaders-DCLF.ini` and `CommunityShaders.env`. |
| `faults/` | The dumps and reports. A dump is memory: the profile path in it is not replaced. |
| `cut-off/` | The captures' folders, as far as they were written. |

A capture's zip is written as `unfinished-<name>.zip` and gets its name when it is whole, so a zip with a capture's name can be read. The cs-test
configs `last-session-crash`, `-hang`, `-cut-write`, `-cut-zip` and `-clean` play a session's end and the start after it.

## Adding something to the zip

`src/Diagnostics/Capture/Helpers.h` has the short forms, and `Section.h` the whole interface with its rules. Register at load, once:

| To add | Call |
|---|---|
| A text about the present state, once or at the start and the end | `RegisterSnapshot`. The feature template (`docs/new-feature-template/`) has one |
| Something with a start and a stop of its own | `RegisterRecorder` |
| Something that is always recorded | `RegisterRing` |
| Columns of `frames.csv` | `RegisterFrameColumns` |
| An event in `history/events.tsv` | `Diagnostics::History::Note` |

A snapshot names the thread it is read on. Render thread: what the port and the menu use. Game thread: engine data, and what a game hook writes. It
returns text and keeps no engine object. Add only what explains a decision: why the feature is off, the mode it chose, its history resets, the
inputs of its constants. The settings, the passes and their contents are in the zip already.

## The capture's frame folder

`frame/` holds the first whole frame after the capture starts, before any other section disturbs one. OpenRenderGraph takes it
(`OpenRenderGraph/Capture.h`), and `src/Diagnostics/Sections/FrameCapture.cpp` drives that. Kept recordings are not made again for it: every kept
recording has a compact log of its commands from when it was made (`Render/Capture/CommandLog.h`), in every build. The recordings made for
one frame are logged only while a capture takes it. The notes come from BasicRHI's front end (`rhi_notes.h`), so both backends give the
same ones. `frame/b/` has the same files for a second frame, the anchor: the one whose [passes' contents](#the-passes-contents), screenshot,
object picture, camera and poses the capture has. The first frame is untouched by any copy.

| File | What it holds |
|---|---|
| `frame.json` | The backend, the keys (`frame`, `renderFrame`, `snapshot`, `qpc`), the counts, what the record does not have (`dropped`), and how much the logs hold (`logs`). |
| `sizes.json` | The frame's render and display size and the session's earlier ones. |
| `submissions.jsonl` | What went to the queues, in order: tickets (a stage's run), submissions with their lists and timeline points, signals, waits, presents, submissions the backend makes by itself (`backend`), and work the log cannot see (`opaque`: vendor libraries). |
| `recordings.jsonl` | The lists' commands by pass, with the frame and the sizes each recording was made at. A list without a log has `recording: null` in its submission, with the names of its passes when they are known. |
| `schedule/<epoch>.json` | The stage's schedule (passes, batches, barriers, waits), and for each run the resource behind each of its entries. |
| `resources.jsonl`, `pipelines.jsonl`, `descriptors.csv` | The objects by handle: names, shapes, memory placement, alias ranges, shader hashes, state, and what each descriptor slot views. A slot written after the frame is marked `rewritten`. |
| `values.jsonl`, `values.bin` | What the CPU wrote for the stages' runs: latches and gates, with the indirect counts. |

`tools/capture/capture.py` reads it:

```
python tools/capture/capture.py summary <zip>          what is wrong or missing
python tools/capture/capture.py passes <zip>           every pass, with its work and the sizes it was given
python tools/capture/capture.py pass <zip> <name>      one pass: commands, inputs and outputs
python tools/capture/capture.py resource <zip> <name>  one resource: memory, views and users
python tools/capture/capture.py contents <zip> [name]  what passes wrote (--pictures DIR: as images too)
python tools/capture/capture.py pixel <zip> <x> <y>    the object at a pixel of the screenshot, and the trace of its colour
python tools/capture/capture.py trace <zip> <name> <x> <y>
                                                       the passes that wrote a texel, back to what they read, with the values
python tools/capture/capture.py diff <zip> <zip>       what two frames do not share, such as one from each backend
python tools/capture/capture.py diff <zip>             the same for the capture's own two frames
```

`summary` finds a pass that keeps an earlier render size by its areas, groups and push constants. The session must have used that size before,
and it must not be a fraction of a present one (half the display's, for example).

`NativeState::PresentLocked` and `DescribeForCommands` name the work of vendor libraries. New code that hands a list or a queue to one must name
it too (`rhi::notes::Opaque`, `org::capture::NoteOpaque`). Each BasicRHI backend calls `rhi::notes::NativeSubmit` where it submits to a
queue; a submission outside `Queue::Submit` needs a name there. One without a name is counted in `dropped.unknownSubmissions`, and
`summary` reports it. The cs-test configs are `frame-capture` (the same scene in each native mode,
for `diff`), `frame-capture-old-size` (a pass that keeps an old size, which `summary` must name) and `frame-capture-tour` (the logs' memory
after several cells).

## The passes' contents

`frame/contents.jsonl` and `contents.bin` hold what the passes of the anchor frame wrote. Before that frame the host's thread records each
epoch's current recording once more, with a copy between each pass's commands and the barriers after it (`Render/Capture/Contents.h`). An
aliased transient still owns its memory there. The copies are not passes: nothing is built, and the schedule, batches and memory are
those of the frame without them. The recording is compared with the one it stands in for, by backing, batch and command, and is not
used when its backings or batches differ. When every epoch has one, the next frame submits them, and later frames go on with their own. No
thread waits: each Present looks whether the recordings are there, and then whether the GPU is done.

The host memory for the copies is given out before the frame (`CS_CAPTURE_BUDGET_MB`): indirect arguments and counts, the
textures of `screen/surface`, each pass's first picture, the middle of the screen of what feeds the composite, pictures of what
an epoch leaves in each texture or finds there, buffers' first parts, the other whole textures, then the rest of the pictures.
A pass that did not run in the first frame comes after all others. `contents.overBudget` in `manifest.json` lists what had no room.

`contents.bin` is laid out for the zip. Copies with the same bytes share one place. A row with `packed` (the bytes of a row and of a texel) has
each byte as the difference to the byte a row above, and then all texels' first bytes, their second bytes and so on; a last row that is
cut short follows as it is. `Capture.copied` in `tools/capture/frame.py` puts them back.

| Row | What it holds |
|---|---|
| `epoch` | The run, how it compared with the recording without copies, the memory and the time to record it, or why it has no copies (`failed`). `otherLists`: lists with other commands than the kept recording has, so that one was stale. `changedPasses`: passes whose preparation depends on something that changed since the kept recording was made. `notCompared`: batches recorded only when they are submitted. |
| `pass` | Whether it ran. A pass that skips the run takes no copies. `left`: what it wrote that has no copy, with the reason. |
| `copy`, `reduced` | A texture on a grid of at most 480 by 270 cells (the average of each cell, four half floats), with the smallest and largest value of each channel and the texels with NaN or infinity, over the whole texture. |
| `copy`, `full` | A texture as it is, or a part of it (`x`, `y`, `columns`, `rows`), with its row pitch. |
| `copy`, `buffer` | A buffer the GPU wrote: whole up to 4 MB, else its first MB. |
| `elsewhere` | A copy that `file` holds: the textures of `screen/surface` and the object picture. |

A copy with `input` is of what the pass was about to read; with `kept` too, of what an earlier frame left. A copy has the lowest mip the pass
writes, and up to six slices have a picture each. A volume's picture is over its whole depth. Left out are multisampled textures, acceleration structures, textures
written on a copy queue and formats no shader reads. A pass may declare a write it does not make. Its copy then shows
what the memory held before, which for an aliased transient is another texture's bytes, often with NaN.

The cs-test config `frame-contents` takes it for two epochs, `frame-contents-validation` takes it under the API's validation, and
`frame-fault` puts a NaN into one pass and checks that the trace of the screenshot ends there. To check the copies against
RenderDoc, run `native-d3d12+frame-contents-renderdoc` and then `tools/capture/renderdoc_contents.py <zip> <rdc>`: it replays the capture
on a desktop of its own and compares the texels after each pass. On Vulkan RenderDoc replays other texels than the game had, so there
the script can only show that the copies hold what the replay's textures do (exit code 3).

## The capture's mesh folder

For a mesh drawn wrong: stretched triangles, or pieces of another mesh. Take the capture while it is on the screen and keep the view still
until the capture records. Then give the reader a pixel inside a stretched triangle, as it is in `mesh/screenshot.png`:

```
python tools/read-mesh-capture.py <capture.zip> <x> <y>
```

It prints the object, its mesh's checks and the mesh's history. Without a pixel it lists the meshes that failed.

For the anchor frame the depth epoch draws the Z-prepass's draws once more into an object picture (`Diagnostics/MeshCapture/ObjectPicture.h`),
with the arguments the GPU culled them to. The geometry pool moves nothing meanwhile. Every mesh drawn in it is then copied for the CPU, and
a worker checks the bytes once the GPU is done (`MeshCheck.h`). `step` in `meshes.tsv` says what broke:

| `step` | What was found |
|---|---|
| `upload` | The vertices or indices in the geometry pool do not have the checksum of what the engine gave when it made the buffer, and the pool never moved them. The upload failed, or something wrote over them. |
| `move` | The same, after the pool moved them. |
| `index pool copy` | The mesh's range in the index pool, which the main view and the shadow views draw from, differs from its index buffer. |
| `draw` | The GPU drew with an index range, vertex buffer or stride that is not the mesh's. |
| `original` | The engine's own indices name vertices the mesh does not have. |

A mesh all of whose checks are good and that `leaves its bound` is stretched in the engine's own data, or its object's bound is wrong. That
is a hint and no failure, since some of the game's meshes do.

| File | What it has |
|---|---|
| `frame.json` | The frame, the camera, the counts and times, and why there is no picture when there is none. |
| `screenshot.png` | The picture's own frame. |
| `object-picture.bin`, `draws.csv` | Per pixel the draw, the triangle and the depth; per draw its object, mesh and arguments. With upscaling the frame fills the top left part (`drawnWidth`, `drawnHeight` in `frame.json`); the reader scales the pixel. |
| `objects.tsv` | Each object's name, parents, owner, bound, world matrix and drawn index ranges. |
| `meshes.tsv` | Each mesh's checks, places, counts and layout. |
| `history.txt` | Per mesh: when its buffers were made and moved, its index pool ranges, and when object LOD's drawn ranges changed. |
| `stale.tsv` | Every object in the scene, in view or not, that is drawn with another mesh than its shape has. |
| `shapes.txt` | Per drawn or stale object: when its shape was read, attached, detached and given a mesh, and which buffers each had. |
| `pools.txt` | Both pools' counters, and what recording the history costs. |
| `bytes/` | The bytes of suspect meshes, up to 192 MB, and of the most visible object LOD, up to 4 MB: the GPU's, and where they differ the index pool's and the engine's own copy. |

The picture has what the GPU-driven Z-prepass draws. It leaves out grass and tree LOD, first person, decals, water, and blended and effect
draws. Cells the CPU-driven pipeline draws (interiors) have no picture: there the meshes of every object in a draw set are checked, seen or
not. Meshes the engine rewrites (faces) have no checksum, and a mesh a plugin wrote into has none from then on.

For a whole object in the wrong place or with another object's mesh, look at "the shape's own mesh" of the pixel's object first:

- `DIFFERS`: the scene draws a mesh the engine's shape no longer has. The shape's history below it shows the last mesh the scene read
  and the last one it drew. A mesh that was read and never drawn is the scene's fault, one never read is a write no hook reported.
- `same`: the engine's own shape has that mesh. `asked for by` in the mesh's history names the plugin or the game that made the buffer.

A capture finds stale objects that are no longer on the screen too, so it helps even after the player has turned away.

The history is always recorded (`EnginePorts/Buffers/GeometryHistory.h`, `Diagnostics/MeshCapture/MeshHistory.h`): the checksum is
taken on the thread that makes the buffer, and the events go into rings of a fixed size. `pools.txt` has the times and the memory.

## The capture's poses folder

For skins drawn wrong: stretched fingers, a gap between body and armour. `poses/poses.bin` holds enough to skin every recorded actor
again for every update and render of the window (`Diagnostics/Capture/PoseCapture.h`). The reader replays it and reports what stretched,
where and from which pose:

```
python tools/dclf-capture-poses.py <capture.zip or folder>
python tools/dclf-capture-poses.py <capture> --list
python tools/dclf-capture-poses.py <capture> --obj out.obj --actor <id> --update <n> [--stage player-3d] [--render <seq>]
```

It needs numpy. Before the findings a line counts the blended skins and gives the most any edge grew past both poses of its blend, and the widest gap between skins' copies of a bone in a blended render. Each finding names the actor, the skin, the bones that weigh most on the bad triangles, and the update or render:

| Finding | What was found |
|---|---|
| `stretch` | A skin's edges are longer than in its pose before, by `--ratio` (2) and `--units` (3), or longer than their usual length by `--persist` (3). For a recorded pose it is followed by how far each named bone moved against its nearest recorded ancestor in each stage of that update and the one before, and the watch's writes. |
| `blend` | A render the presentation blend drew between two poses stretched an edge longer than both poses have it. The line gives the alpha and the bones' turns between the poses. |
| `seam` | Two skins of one actor put a bone they share more than `--seam` (2) units apart. When the blend's two poses place it together, the line says the blend made it. |
| `upload` | A render drew palette rows that are neither its blend's samples nor a record, and which earlier render's rows they are. |
| `mixed` | One skin drew an older update's pose than a sibling skin of the same actor in the same render. |

What is recorded, for up to 16 actors (the player first, then actors as the writer records them):

- Once per mesh: the vertex bytes as CS draws them (a face's dynamic positions copied under its lock), the partitions' triangles and
  bones, and each bone's skin-to-bone transform. Skins share meshes.
- Once per actor: the bones' names, parents and addresses, from the actor's nodes and flattened bone trees.
- Every update: each actor's bone world transforms from every writer stage (`actor-job`, `player-3d`, `republish`, `foreign`) and again
  at the snapshot's capture, with each skin's palette hash and whether its bones were stale. A pose stores only what changed since the
  actor's last one.
- Every render: each skinned block's offset, blend alpha, sample times and hashes, and the hash of the rows it uploaded. Rows that match
  neither the newest sample nor the blend are stored whole.

The reader rebuilds a palette from bone worlds and skin-to-bone exactly as the writer does, checks it against the recorded hash, and
mirrors FrameValues' blend, slerp included, about each bone's own origin (`WriterPublish::BonePivots`) when the capture's render blocks say the build did so; `--pivots` replays an older capture as such a build would have drawn it. Skinning is done relative to a point near the actor, as the shader does: half-precision
weights do not sum to 1, which at world coordinates would move every vertex.

The summary line in the log and `manifest.json` gives the counts and what the hooks cost. With five actors a 10 s sprint stores about
28 MB, 6 MB once zipped.

## The capture's shadows folder

A wrong sun shadow can come from the cascades' fit, from what was drawn into their maps or from how the mask reads them, and a
screenshot shows none of the three. In native the capture runs the sun trace (`Features/ShadowMask/SunWatch.cpp`) for its window
and keeps what tells them apart. `CS_DCLF_SHADOW_TRACE=1` (`dclf.shadow_trace`) runs the same trace for a whole session: rows in
`CommunityShaders-ShadowTrace.csv`, a shot set every five seconds in `ShadowTrace\` beside the log (the newest 20 kept).

| File | What it answers |
|---|---|
| `sun.csv` | A row every ten world renders, every render while a check fails. The camera the cascades were fitted to (the game half's), the snapshot's and the drawn one; each cascade's splits, camera, viewport and light transform; whether the drawn view's slice of each cascade lies inside its map (`cN_drawn_out_far` above the fitted one's means pixels past the map's far plane, which always read as shadowed); the map draw's projection against the mask's transform (`cN_draw_vs_mask_*`) and the mask's constants against it; the mask's biases and fade. |
| `mask-slots-low.png`, `-mid.png`, `-high.png` | Three shots of `kSHADOW_MASK`, taken after `screenshot.png`. Red is the mask the frame used. Green is the depth each pixel read from its cascade's map, blue the receiver's depth less that (0.5 at equal). The top left 720x360 pixels hold cascade 0's whole map and cascade 1's, 360 pixels square each: green a texel's depth (white: nothing drawn there), blue the depth times 32, wrapped. A caster above a cascade's near plane is drawn flattened onto it and shadows everything under it; in these shots its depth there carries five bits of its object slot (bits 0-4, 5-9, 10-14 by file). |
| `slots.txt` | The object slots by name at the window's end: flags, geometry and parent, bound, world place, bone block, name with ancestors, vertex layout (the tables' and the engine's), shadow technique, geometry type, position stream row. |
| `audit.txt` | `AuditFrameRows` and `AuditFramePalettes` at the window's end: placement rows and buffers against the engine; every skin's bone block against where its bones are; face shapes' position rows. |

`python tools/dclf-capture-shadows.py <capture.zip>` reads the folder: per cascade the map's empty, drawn and flattened shares
and the flattened part's object by name, then the trace's largest values and failed checks, then the audit.

-   **The lighting is wrong while the three shots are taken** (under a second): the cascaded mask writes its other channels
    then, which other readers of the mask take for their own lights. `screenshot.png` is taken first.
-   **Reading a map.** A healthy far map is terrain with empty areas around the loaded cells and a few flattened hills or
    towers near its edges. One slot flattened across most of a map, and not a terrain block, is a draw gone wrong: once
    that was an NPC's head decoded by another vertex layout, which no value in the tables showed.
-   **Not in it:** local lights' maps and masks, the focus maps, and anything outside native (the trace is driven from
    native's world masks; the manifest says "skipped").
