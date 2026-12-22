# DCLF validation

How Drawcall Limit Fix (DCLF) is checked: its switches, the parity checks and what each report line means, the diagnostics
and probes, how a change is validated in game, crash triage, and the bugs parity found in the engine and in other features.

-   [dclf-architecture.md](./dclf-architecture.md) is how DCLF works. This document names its mechanisms only where a check
    needs them.
-   [dclf-open-defects.md](./dclf-open-defects.md) lists the checks that fail or flake today, the open crashes and the accepted
    differences. A flag listed there is not a regression.
-   [dclf-layout.md](./dclf-layout.md) is the code layout, including the diagnostics contract (`Diagnostics/`).
-   [skyrim-engine-notes.md](./skyrim-engine-notes.md) holds the engine behaviour the engine-bug rules below rest on.

Every engine address here is Skyrim AE 1.6.1170's, the only runtime DCLF installs on.

## Contents

-   [Switches](#switches)
-   [Parity checks](#parity-checks)
-   [Diagnostics and probes](#diagnostics-and-probes)
-   [How to validate a change](#how-to-validate-a-change)
-   [Crash triage](#crash-triage)
-   [Bugs found by parity](#bugs-found-by-parity)

## Switches

### How switches are read

-   Every switch is read through one reader, `src/Utils/Switches.h`: the environment first, then a test configuration's `dclf_ini`,
    then `<Documents>\My Games\Skyrim Special Edition\SKSE\CommunityShaders-DCLF.ini`, a flat `NAME=value` file beside
    `CommunityShaders.log`. The file exists because Mod Organizer 2 hands the game its own environment block, so variables a
    launcher exports may never arrive. `src/Testing/SwitchRegistry.cpp` lists every switch.
-   DXVK's and the Vulkan loader's own variables reach them only through the environment. `CommunityShaders.env` beside the log
    sets environment variables: the plugin writes it into the process environment and the C runtime's copy at load
    (`Switches::ApplyEnvironmentFile`, `[Switches]` lines), before anything reads a switch. A variable the real environment has
    wins.
-   Every switch is read once, on first use, so none changes under a running frame. Feature switches register at install
    (`RegisterSwitch`, `Api::FeatureSwitch`). Core's are listed in `SceneRenderer/Settings/Switches.cpp` and described in the one switch
    table (`kSwitches`, `src/Testing/SwitchRegistry.cpp`).
-   The startup log prints `[DCLF] switches: ...`, grouped as features, parity, diagnostics, test and other. A `CS_DCLF_*` name
    that nothing registered is listed as `UNKNOWN (read by nothing)`, so a misspelt or removed switch does not silently do nothing.
-   It also prints `[DCLF] featureset: full ...`, or warns `[DCLF] featureset: REDUCED by ...` naming each feature switch set to
    a narrowing value. A validation or timing run must show `full`.
-   Most feature switches are the seeds of live toggles: the DCLF menu, or a `dclf:<toggle name>=0|1` cs-test step, changes
    them in a running game.

Defaults: a feature marked "on" is on when unset. "Unless 1" means any value other than `1` turns it off; "unless 0" means
only `0` turns it off. Parity, diagnostic and test switches are off unless set.

### Feature toggles

| Switch | Default | Meaning |
| --- | --- | --- |
| `CS_DCLF` | on (unless 0) | `0`: DCLF does not install. Graph mode cannot run without it, and outside graph mode DCLF never installs. |
| `CS_DCLF_CULL` | `occlusion` (`frustum` on AMD) | `off`, `frustum` or `occlusion`: GPU culling. `off` and `frustum` count as a reduced featureset. AMD defaults to `frustum` while its HZB reads back empty (dclf-open-defects.md). |
| `CS_DCLF_PIPELINE` | `auto` | `auto`: exteriors GPU-driven, interiors CPU-driven; `gpu` or `cpu`: every cell (dclf-architecture.md, "The CPU-driven pipeline"). Live: `dclf:pipeline=auto\|gpu\|cpu`, from the next build point. |
| `CS_DCLF_CPU_RECORD` | `indirect` on every vendor | `serial`: the CS thread records each draw. `indirect`: the cull jobs write draws (needs pulled colour, 0.21 ms of GPU time on an RTX 5080). Live: `dclf:cpu-record=indirect\|serial`. |
| `CS_DCLF_CPU_BATCH` | 4096 | The CPU pipeline's batch lanes, rounded up to a multiple of 8. Live: `dclf:cpu-batch=`. |
| `CS_DCLF_PLAIN_SNOW_SPARKLE` | on (unless 1) | `0`: a snow layer with a plain material (vanilla glaciers and ice) draws without sparkle instead of the Snow class's default. See [the engine bugs](#in-the-engine). |
| `CS_DCLF_TREE_LIST_ALL` | **off** | `1`: the tree manager's list loop gets DCLF's verdict for every `BSTreeNode` DCLF lists; off: for the trees DCLF owns alone. |
| `CS_DCLF_VIEW_OCCLUSION` | each set's own | `<set>:twopass` or `<set>:frustum`, comma-separated: the named view set culls in two passes against its own depth pyramid (needs gpu-occlusion), or by its frustum only. `0`: every set by its frustum only (view-sets.md). |
| `CS_DCLF_TEX_STREAM` | on (unless 0) | `0`: the game's textures stay whole, not shells with streamed mip windows. Read at the first texture load ([texture-streaming.md](./texture-streaming.md)). |
| `CS_DCLF_TEX_DISTANCE` | the menu's | `0`: texture streaming has no distance estimate, over the menu's setting. |
| `CS_DCLF_TEX_FEEDBACK` | the menu's | `0`: texture streaming has no shader feedback, over the menu's setting. |
| `CS_DCLF_TEX_MESH_CHUNKS` | **off** | `1`: the distance estimate uses each mesh's own UV density and its nearest part, from a copy of its vertices. Read at startup. |

### Parity checks and observers

Each compares a live path with a reference built from scratch and flags every mismatch with a `<-` tag. The sections under
[Parity checks](#parity-checks) say what each reports.

| Switch | Meaning |
| --- | --- |
| `CS_DCLF_PARITY` | `1`: set parity (the claims against the engine's registrations, and the visibility words read back after the colour epoch against the CPU's decisions), the kept stores against a rebuild every 60 frames, and the scene mirror against the live objects every frame. |
| `CS_DCLF_PLAYER_PARITY` | `1`: the [compatibility monitor](#the-compatibility-monitor) starts on. The menu switches it live. |
| `CS_DCLF_ENGINE_WALK` | `1`: native keeps the engine's main camera walk in `Main::Update` and its room and multibound world bound refreshes, which native otherwise skips (DCLF's walk answers `Main::IsRoomVisible`). |

### Probes and diagnostics

| Switch | Meaning |
| --- | --- |
| `CS_DCLF_STATS` | `1`: the periodic report, every 300 frames. |
| `CS_DCLF_PASS_STATS` | `1`: per-pass counts in the report. |
| `CS_DCLF_PROFILE` | `1`: scene-phase timings in the report. The profile perturbs what it measures. |
| `CS_DCLF_SHADER_DEBUG` | Default on (off in the release profile, where `1` turns it on): SPIR-V with debug info, and the HLSL sources copied beside the log. `0`: without. It inflates the depth pipeline groups. |
| `CS_DCLF_SHADER_SOURCE_DIR` | Where `CS_DCLF_SHADER_DEBUG` copies the HLSL sources. |
| `CS_DCLF_SHADOW_SKIN_AUDIT` | `1`: every shadow epoch checks each skinned caster input against the key slot table its latch holds, as the pulled vertex stage reads it. It logs `[DCLF] shadow skin audit` warnings for a slot whose technique lacks SKINNED (drawn unskinned), a slot past the table (decoded by the bucket's layout), a slot layout other than the geometry's, or an input geometry other than the object's, plus totals every 600 frames. |
| `CS_DCLF_RELEASE_GUARD` | `1`: the engine objects' last releases on DCLF's threads (the scene lane, the pool), counted and named by class (`NiRefObject::DeleteThis` patched). |
| `CS_DCLF_MESH_DAMAGE` | `index`\|`vertex` (`dclf.mesh_damage`): a capture shuffles the index pool range or the vertices of the object LOD mesh with the most pixels before it checks the meshes, to show that the [mesh check](#the-captures-mesh-folder) finds it. `mesh/damage` in `manifest.json` is `ok` when it did (cs-test config `mesh-capture-damage`). The damage stays until the mesh is loaded again. |
| `CS_CAPTURE_CONTENTS` | Which passes' writes a capture [copies from its anchor frame](#the-passes-contents). Empty: every epoch's. `0`: no anchor frame, so no `frame/b/`, `frame/contents.*`, `mesh/` or pictures in `screen/`. Else epoch names separated by `;`, as `frame/schedule` has them (`CS DCLF: Z-prepass;CS stage: deferred+water`). `full:<part of a name>` also copies those textures in full, `full:*` every aliased transient. |
| `CS_CAPTURE_BUDGET_MB` | Default 512. The host memory for those copies. More than the default also takes the textures around the composite whole, not only the middle of the screen, and with `1024` nearly every later picture has room. What has no room is left out and listed in `manifest.json`. |
| `CS_TEST_PASS_FAULT` | Test only. A wrong constant for one pass, which `capture.py trace` must reach from the screenshot: `vignette-nan` (cs-test config `frame-fault`) or `ssgi-constant` (`frame-fault-constant`). |
| `CS_TEST_CONTENTS_RENDERDOC` | Test only. `1`: RenderDoc, when it is loaded, captures the frame in which the copies are taken, and the game keeps the shipping shaders. |
| `CS_CAPTURE_POSES` | Default on. `0`: captures leave out the [poses folder](#the-captures-poses-folder). |
| `CS_CAPTURE_BONE_WATCH` | `1`, or up to four bone names separated by commas: while a capture records, hardware watchpoints on the player's bones (`1`: `NPC R Finger21 [RF21]` and `NPC R Hand [RHnd]`; world translation, then local while debug registers last) log every write's thread and module offsets into the poses folder. Refused when `CS_SIM_LANE_WATCH` is on: both use the debug registers. |
| `CS_CAPTURE_POSE_FAULT` | Test only. `bone`: 120 updates into a capture, the player's `NPC R Finger21 [RF21]` moves 10 units along x before the writer records it. `palette`: at the same point one render draws the player's hand skin with the rows it drew 30 renders before. `tools/dclf-capture-poses.py` must report both. |
| `CS_DCLF_TREE_LOD_TINT` | `1`: DCLF's tree LOD colour draws write solid magenta, so screen captures find its pixels. |
| `CS_DCLF_TREE_LOD_STAGES` | `1`: each stage of the main tree LOD draws stamps the frame; frames a stage missed are logged. |
| `CS_DCLF_PORTAL_DUMP` | `1`: every 300 walks of a graph with rooms, the main camera's walk as `[DCLF] portal dump` lines: the rooms holding the near point, each walk, each portal crossed or refused and why, each occluder's state (DCLF's and the engine's), every program against the engine's visibility map (guest and d3d11), and the stream, records and plane sets of program 1 and the start rooms. `2`: the same, plus an `every root:` line per root with its room, and a `[DCLF] room placement:` line per reference placed in the rooms of an interior (its 3D's world bound as the engine's room test read it, its parent before and after, and the caller). A [diagnostic capture](#the-diagnostic-capture) takes one dump with every root's line into its `portals.txt` whatever this is set to. |
| `CS_DCLF_PORTAL_TRACE` | `1`: inline portal batches write each query's decision trace. |
| `CS_DCLF_PORTAL_UNIFORM_SCAN` | `1`: portal batches are evaluated with the diagnostic uniform instruction scan. |
| `CS_DCLF_SITE_STATS` | `1`: pipeline statistics per CPU pipeline site, logged periodically (`[DCLF] site stats on`). |
| `CS_DCLF_STAGE_DUMP` | `<dir>`: every DCLF stage request's compile inputs, the Lighting programs' descriptor pairs and the pulled rewrite's options, as JSON lines in `<dir>/stages.jsonl`, for `tools/shader-compare`. |
| `CS_DCLF_TABLE_START` | `small`: the growable GPU tables start with a few rows, so growth runs early and often. |

### Test harness

Runs are cs-test configs (`tools/cs-test/README.md`, contract in [testing.md](./testing.md)). Their steps are the
test commands: the generic ones (`shot`, `move`, `turn`, `feature`, `pov`, `draw`, `cast`, `face-female`, `morph-female`,
`mark`, `signal`, `exit`, ...), the render graph's `org:<name>` and DCLF's `dclf:<name>` (`Diagnostics/TestHarness.cpp`):
`dclf:<toggle name>=0|1` (a live toggle), `dclf:cull=`, `dclf:pipeline=`, `dclf:cpu-record=`,
`dclf:compat=0|1` and `dclf:compat-report`, `dclf:foreign-write=<n>`. `capture` and `telemetry` are generic.
The other switches a test run sets:

| Switch | Format | Effect |
| --- | --- | --- |
| `CS_DISABLE_FEATURES` | `<short name>,...` | Those features are disabled at boot for this run only (the saved "Disable at Boot" settings are not changed). Read through `Switches::List` (`State.cpp`). Set it in the environment or a test configuration, not the switches file, so it does not carry over to later runs. Such a run compiles on demand: give its first shot `wait = "shaders"`. |
| `CS_DCLF_LATE_POSE` | `0\|1` | `0`: the player's parts Improved Camera hides after the shadow maps are not looked for; `1`: they are looked for in first person without the plugin too. |
| `CS_DCLF_TEX_STREAM_FULL` | `1` | Every texture window is the full chain, made as the texture loads (the streaming baseline). |
| `CS_DCLF_TEX_STREAM_DELAY_MS` | `<ms>` | A delay before each background window build, to see late windows. |

### Tuning

| Switch | Default | Meaning |
| --- | --- | --- |
| `CS_DCLF_SHRINK` | on | When the growable scene buffers give memory back (one policy, `PooledBackings::Shrink`): a buffer asked at most a quarter of its capacity for 5 s gets a version at the fresh size for that window's peak. `off`: grow-only; `eager`: at the first such ask, for stress and parity runs. |
| `CS_DCLF_TEX_STREAM_BASE` | 128 | Texture streaming's base window, its largest side. |
| `CS_DCLF_TEX_STREAM_BUDGET_MB` | none | A limit on memory use under the video memory target, in MiB, that texture streaming keeps to. |
| `CS_DCLF_TEX_STREAM_RATE_MB` | 256 | Texture upgrades started per second, in MiB. |
| `CS_DCLF_TEX_STREAM_VISIBLE_OFFSET` | 0 | Over the budget, how many mips what is on screen may step down (0: it loads what it asks for). |
| `CS_DCLF_TEX_STREAM_DISTANCE_SCALE` | 1 | The distance estimate's sharpness: above 1, finer mips. |

### Other switches DCLF runs depend on

Read through `Switches`, like DCLF's own. The epoch and submission switches are registered in `src/Testing/SwitchRegistry.cpp`, not in
DCLF's registry, so DCLF's startup summary does not list them.

| Switch | Where | Meaning |
| --- | --- | --- |
| `CS_ORG_RECORDING_TIMESTAMPS` | `RenderGraphRuntime.cpp` | `1`: the recordings kept across frames carry pass and barrier timestamps (`GraphHost::SetRecordingTimestamps`), as a timestamp trace turns on; the others are always timed. |
| `CS_ORG` | `RenderGraphRuntime.cpp` | `0`: no render graph; `features`: the interop device features are requested but no graph is made. |
| `CS_STREAMLINE_REFLEX` | registry | `0`: Streamline does not load Reflex, PCL or DLSS-G, for Nsight Graphics captures. FSR-FG then holds 32 frames of input copies in VRAM. |
| `CS_VK_DRIVER_TRACE` | `VkDriverTrace.cpp` | `1`: logs the real present rate and each module's device memory, as the driver sees them, every 5 s. The overlay's DLSS-G "true" rate is an estimate, so this is how to confirm frames are generated. |
| `CS_GPU_EVENT_TIMERS` | `GpuEventTimers.cpp` | `<frames>`: GPU time per engine event, logged every that many frames. Works with DCLF off. |
| `CS_GPU_TIMERS` | `RenderGraph/GpuTimingSource.cpp` | `graph`: the profiler, `CS_PROFILER_LOG` and `CS_GPU_EVENT_TIMERS` read GPU time from the render graph only, with no D3D11 query. See [render-graph.md](./render-graph.md#gpu-timers-from-the-graph). |
| `CS_NVPERF_RANGES` | `Features/RemoteControl/NvPerf.cpp` | A headless Nsight Perf range capture (with `CS_NVPERF_START_FRAME`, `CS_NVPERF_SAMPLES`, `CS_NVPERF_METRICS`, `CS_NVPERF_CSV`). See [nsight-perf.md](./nsight-perf.md). |
| `CS_NVPERF_TEMPLATE` | `Features/RemoteControl/NvPerfTrace.cpp` | A headless Nsight Perf trace of a template (with `CS_NVPERF_LABEL`, `CS_NVPERF_BASELINE`, `CS_NVPERF_START_FRAME`, `CS_NVPERF_SAMPLES`, `CS_NVPERF_REPEATS`). See [nsight-perf.md](./nsight-perf.md). |

### Other Community Shaders switches

Not DCLF's, but read in the same runs. Every one is read through `Switches`, so the environment, `CommunityShaders.env` and the
switches file all set it. Those marked "lab" are compiled out of Release builds (`CS_RELEASE_PROFILE`).

| Switch | Where | Meaning |
| --- | --- | --- |
| `CS_TEST_CRASH` | `CrashDump.cpp`, lab | `<seconds>`: a worker thread faults that long after load, to test the crash dump path ([Crash triage](#crash-triage)). |
| `CS_TEST_PIN_COMPOSITE_SIZE` | `ORGDeferredComposite.cpp`, lab | `1`: the deferred composite keeps the smallest size it ever had, so a change to a larger render size leaves the rest of the screen without its work. A capture's `screen/summary.txt` must name it. |
| `CS_HANG_WATCHDOG`, `CS_TEST_HANG` | `HangWatchdog.cpp` (`CS_TEST_HANG`: lab) | See [Hangs](#hangs). |
| `CS_AB_PROBE` | `Vram/MemProbe.h`, lab | `1`: a row of memory figures a second in `CS-AB-memory.csv`, which `tools/cs-test/compare.py` reads. |
| `CS_NATIVE_D3D11` | `DxvkLoader.cpp` | `1`: the native D3D11 runtime instead of DXVK (no render graph). |
| `CS_PASS_SKIP`, `CS_PASS_ROUNDS` | `GpuEventTimers.cpp`, lab | Cost attribution by dropping events' draws; `CS_PASS_ROUNDS` is how many times the list is cycled (default 2). |
| `CS_PASS_SAMPLE` | `GpuEventTimers.cpp`, lab | Set: a sampler thread profiles the main thread during `CS_PASS_SKIP` runs and logs each thread's share of wall time (`[PassSkip] thread ...`). |
| `CS_GPU_EVENT_STATS` | `GpuEventTimers.cpp`, lab | `<event>\|<event>...`: D3D11 pipeline statistics for those engine events, logged every `CS_GPU_EVENT_TIMERS` frames (`[GpuStats]`). |
| `CS_GPU_OP_PROBE` | `GpuEventTimers.cpp`, lab | Set: each D3D11 call is an event of its own, unless it sits inside a native batch. |
| `CS_SHADER_DXC` | `Utils/DxcShaderStore.cpp` | A regex over `<path>:<target>` choosing the game shaders built with DXC; unset: the image-space blurs only; empty: none ([dxc-game-shaders.md](./dxc-game-shaders.md)). |
| `CS_FXC_REQUEST_DUMP` | `Utils/FxcShaderStore.cpp` | `<folder>`: one line per FXC request in `fxc-requests.jsonl`, for `tools/shader-compare/dxc_survey.py`. |
| `CS_RENDERDOC_DLL` | `Features/RenderDoc.cpp` | The RenderDoc DLL to load instead of the installed one. |
| `CS_RENDERDOC_REF_ALL` | `Features/RenderDoc.cpp` | `0`: RenderDoc's "reference all resources" option off (on by default: DXVK resources outlive its frame tracking). |
| `CS_STREAMLINE_DLSS` | `Upscaling/Streamline.cpp` | `0`: Streamline loads neither DLSS nor DLSS-G (DLSS-G's plugin adds `VK_NV_optical_flow` even when DXVK runs on another vendor's GPU). |
| `CS_TEX_CENSUS` | `TextureStreaming/Census.cpp`, lab | `1`: the texture survey; `dclf:tex-census` writes `texture-census-<n>.json` ([texture-streaming.md](./texture-streaming.md)). |
| `CS_VRAM_DEBUG` | `Vram/Debug.cpp` | `1`: VRAM attribution's debug hooks. |
| `CS_GPA`, `CS_GPA_DIR` | `RemoteControl/Gpa.cpp`, lab | `1` (or a GPU counter request): AMD's GPUPerfAPI counters; `0` never. `CS_GPA_DIR` is where its DLLs are (default the DXVK runtime folder). |
| `CS_GPU_COUNTERS_<suffix>` | `RemoteControl/GpuCounters.cpp`, lab | The vendor-neutral names of the range capture's `CS_NVPERF_<suffix>` (`RANGES`, `METRICS`, `START_FRAME`, `SAMPLES`, `CSV`); either works. |
| `CS_NVPERF_MIN_SAMPLES`, `CS_NVPERF_MAX_SAMPLES`, `CS_NVPERF_MAX_REPEATS`, `CS_NVPERF_HALF_WIDTH` | `RemoteControl/GpuCountersTrace.cpp`, lab | A template trace's statistics bounds ([nsight-perf.md](./nsight-perf.md)). |
| `DXVK_SHADER_DUMP_PATH` | DCLF's `DrawPipelinesImpl.h`, env | DXVK's own variable; DCLF also writes each pipeline's pixel SPIR-V there, named by its label. |

The render graph's own switches, and BasicRHI's `BASICRHI_VK_CRASH_MARKERS`, are in [render-graph.md](./render-graph.md#switches).

## Parity checks

### How the checks work

-   **The normal path does no validation.** It trusts its producers. Every check is an observer the run installs at
    `Diagnostics::Install()`, before DCLF's threads start (`SceneRenderer/Observe/Observation.h`, `Hooks.h`). The main path knows the
    observers only through `Diagnostics::Observe()` and the questions in `SceneRenderer/Observe/Policy.h`, whose answers with every switch
    off are the normal path's.
-   **One check changes what the main path does,** and `SceneRenderer/Observe/Policy.cpp` names it: `CS_DCLF_PARITY` checks a slice of the
    tracked set against the scene graph and drops entries whose detach was missed (`ValidateTrackedSlice`), and neutralises a bound
    record that names a slot no member holds (`NeutraliseDanglingSlots`).
-   **Schedule.** The rebuild checks run every 60 frames or scene passes, each at its own offset so their rebuilds do not share
    a frame (`Diagnostics::ParityDue`). Report lines come every 300 frames (`Reports::kInterval`). GPU readbacks are read a few
    frames after their epoch: set parity three frames later.
-   **Verdicts.** A line ends in ` <- OK`, or in a tag naming what differed, often followed by `first: ...` naming the first
    case. A line with nothing checked carries no verdict. `<- DIFFER` is the generic tag of many stores' checks
    (`SceneRenderer/Observe/ParityCounter.h`).

Reading a log:
-   Read every report interval, not only the tail. A run that visits two cells reports two answers.
-   A check that suppresses a computation also suppresses everything downstream of it.
-   A flag listed in [dclf-open-defects.md](./dclf-open-defects.md), "Parity checks and tooling", is known. Anything else is
    a regression until shown otherwise.

### Set parity

`CS_DCLF_PARITY=1`. Each colour epoch's visibility words (stamps and verdicts) are copied with the CPU's side that explains
them and read back three frames later (`Diagnostics/Draws/SetParity.cpp`).

| Line | Tag | Means |
| --- | --- | --- |
| `[DCLF] set parity over N frames (...): depth without colour, colour without depth, in the set and drawn by nobody, in the set and GPU-culled, ...` | `<- SET PARITY` | A member nobody drew, an object drawn outside the set, the depth and colour segments disagreeing, or a record disagreeing with the set. |
| `[DCLF] set parity over N frames: members rejected with their live bound in view: ... by the frustum, ... by the fade test ...` | `<- FADE` | A member the fade test rejected while the engine's fade says it is shown. |
| `[DCLF] set parity over N frames: the main claims against the set: ...` | `<- CLAIMS` | A claim outside the set (drawn by nobody), or a member left unclaimed. |
| `[DCLF] terrain under Terrain Blending (sampled frame): ...` | `<- TB NEAR` | The GPU's near test for Terrain Blending's terrain against the CPU's over the same inputs. |

Set parity also checks the main set's state classes: an indirect execution set's pipelines must agree in everything but their
shaders, so DCLF keeps one set and signature per state class (both variants' fixed-function state and fragment interface) and draws
each class's sub-range of every colour range with its own call. A draw in another class's sub-range would be drawn with that class's
fixed-function state.

| Line | Tag | Means |
| --- | --- | --- |
| `[DCLF] set class parity (version of N pipelines, N classes): ...` (logged when found) | `<- SET CLASS` | A published set version's class failed a check (`CheckClasses`, `SceneRenderer/Gpu/Pipelines/MainPipelines.cpp`, after each publish): a member's class word is not its (class, index); its state differs from its class's initial pipeline's (the differing fields named: what the original single-set defect looked like); the handle written at its index is not its own pipeline's; a pipeline is in no class or two; two classes have equal state. |
| `[DCLF] set classes (CPU, published versions so far): N checks, N failed` | `<- SET CLASS` | The count of the above over the run (`Reports/Frame.cpp`, with `CS_DCLF_STATS`). Cumulative: the failures were logged when found. It checks the keys the builds made (`PipelineDesc::State`); a field the key leaves out is invisible to it. |
| `[DCLF] set classes (GPU, colour epoch N): N classes, N sub-ranges, N draws checked (...), N without a class sub-range, N over capacity; N checks, N failed` | `<- SET CLASS; first: ...` | Every 300th colour epoch (`Diagnostics/Draws/SetClassParity.cpp`): the sequences, count words and `classCounts` copied after the epoch and read without waiting a few colour epochs later, against the shape's class plan and indirect state. Per (range, class) sub-range, every sequence below its count with an index count (decals: the group's count; forward: the staging half and the sorted half) names a pipeline its class's sets hold, at the index one of its object's inputs' set indices maps to in that class; no count is past its capacity, no class without a sub-range counted a draw, the unplanned and overflow words are 0, the plan matches the shape (classes, map, sizes), and with DrawSort each class's main sub-range is in pipeline order. It does not cover the first-person view's forward range. |
| `[DCLF] set classes (GPU, colour epoch N): the readback could not be mapped ...` | none | The copy was still in flight after 60 colour epochs, or a map failed: that window is not checked. |
| `[DCLF] state classes (sampled frame): N colour draws without a class sub-range, N past their sub-range's capacity` | `<- SET CLASS DROP` | Every run with `CS_DCLF_STATS`, from the culling counters: BuildDraws dropped a colour draw (each one an object not drawn) for want of a class map word or sub-range, or past its sub-range's capacity. |


### Kept-store checks

`CS_DCLF_PARITY=1`, every 60 frames (`Diagnostics/Draws/KeptChecks.cpp`): object records, geometry draws, draw bounds, extras and
the kept shadow build, each against one computed again. A difference is `<- DIFFER`. Set parity's shading-row check also runs
every 60 colour epochs: `<- UNSAMPLED` is a resident slot whose shading row no producer sampled at two checks running (it draws
with alpha 0).

### Mirror parity

`CS_DCLF_PARITY=1` (or the compatibility monitor): a slice of the tracked set read live at the frame start against the mirror,
every frame (`Diagnostics/Scene/SceneMirrorParity.cpp`). `[DCLF] mirror parity: ...` flags `<- MIRROR` for a record
absent from the mirror or a field the events missed. Fields are classed evented, late or missed. The frame's cull-hidden nodes
(`Api::CullHiddenSource`: the first-person skeleton, the water shapes and the player's 3D) have no hidden bit compared. The
engine hides and shows them within the frame with an event for each store (`Main::Draw`, `TESWaterReflections::Update`; SWF's
README, "Hides within a frame"), and the slice could otherwise land between the two.

### The compatibility monitor

The CMake option `CS_DCLF_DIAGNOSTICS` (default on, off in the Release preset) builds the monitor, mirror parity and the
diagnostic capture's `motion/` folder. Off, all three are compiled out: the menu has no monitor, a saved setting or a switch
can't start it, and a capture's section list says what the build leaves out. The rest of the capture stays. For a release
build with them, run `cmake --preset Release -DCS_DCLF_DIAGNOSTICS=ON`, then `cmake --build --preset Release`
(`BuildReleaseProfile.bat` configures again and turns them back off).

The player-facing parity mode (`Diagnostics/PlayerParity.cpp`): the menu's "Watch for changes other plugins make",
`CS_DCLF_PLAYER_PARITY=1` at the start, or `dclf:compat=0|1`. It runs only checks that leave the main path as it is. It uses
mirror parity's probe and check. It also takes the leak observer's set
members drawn natively, and the mirror's evictions (a subtree that left the world by no hooked detach). Its observers are
switchable (`SceneRenderer/Observe/Hooks.h`, `SubscribeSwitchable`). The render thread switches them at `FrameBegin`. While the monitor is
off, each of their events costs its one flag test.

Each missed difference, leak or eviction is an offender. A node or geometry offender is keyed by its owning reference: the
probe tags every record with the form ID of the nearest ancestor with user data. A property or alpha offender is keyed by the
shared object, since one write shows on every instance of the mesh, and lists the references it was found under. Each new
offender logs one `<- OFFENDER` line. The menu lists them. The [diagnostic capture](#the-diagnostic-capture) writes the report
as `compat.txt` while the monitor is on, and `dclf:compat-report` writes `CommunityShaders-DCLF-Compat-<time>.txt` beside the log. The report holds the build, the game version, the offenders with
reference, base object and plugin, the load order and the SKSE DLLs. Turning the monitor on starts a fresh list.
`dclf:foreign-write=<n>` makes offenders to check it with.

### Lines in every report

These need no parity switch. Most come with `CS_DCLF_STATS=1`.

| Line | Tag | Means |
| --- | --- | --- |
| `[DCLF] '<name>' under '<parent>' is not drawn: <reason>; ...` | | An object the scene refused, each name once and up to 16 of each reason, and whether its shadow is drawn. Nothing else draws it. A hidden one says `is hidden now and would not be drawn` and is counted apart. |
| `[DCLF] split move: 'name' ... erased by a detach at frame N and tracked again at frame N` | | A geometry a detach erased and an attach tracked again within two frames outside a load. Its parts were drawn by nobody in between. Must not appear in play. |
| `[DCLF] persistent draws (last frame, colour): N kept inputs, N sequences, ...` | | Sequences must be thousands in a populated cell, never 0. |
| `[DCLF] claims published that their records do not draw: N (first: ...)` | `<- UNDRAWN CLAIM` | A claim its publication's tables do not draw (`CheckClaimsDrawable`). Printed only when N > 0. Must never appear: such an object is drawn by nobody until the next publication. |
| `[DCLF] indirect draws (last frame): N candidates ..., skipped: ...` | | Per reason: `pipeline`, `geometry`, `texture`, `sampler`, `constants`, `capacity`, `not-in-set`, `candidate-only`. `constants` and `texture` must be 0. |
| `[DCLF] N pairs read constant registers no frame slot supplies (...): their members are not drawn` | (warning) | Every pair of a pipeline whose constant register the commit does not supply is rejected: its members are not drawn. |
| `[DCLF] frame textures (last colour epoch): N reads of registers the commit could not resolve, which read zero: ...` | (warning) | A frame texture a pipeline reads that the commit could not resolve. |
| `[DCLF] SPIR-V programs: ...`, `[DCLF] indirect pipelines: ...` | `<- FAILED` | Program and pipeline builds; a failed one is flagged. |
| `[DCLF] on-demand SPIR-V compile ...`, `[DCLF] on-demand pipeline build ...` | | Precompile misses. Expected only in the first frames. |
| `[DCLF] shadow views by the set: ...` | `<- SET SHADOW` | Members a shadow build could not draw. |
| `[DCLF] shadow capability: ...` | `<- PHASES` | A shadow view the capability did not foresee. |
| `[DCLF] colour sun test: N of 300 frames without the sun's cascades` | `<- NO CASCADES` | Expect 0 outdoors. |
| `[DCLF] sun on the GPU (sampled frame): ...` | `<- DIFFERS` | The GPU's cascade test against the CPU's over the same inputs and rows. A sphere within the rounding of a cascade's plane may go either way; the line counts them, and they alone may differ. |
| producer and payload lines | `<- UNBUILT`, `<- UNREVISED`, `<- LATCH`, `<- POOL LEAK` | A covered epoch with no payload in the installed publication (not submitted), an epoch with no shape or recording in the selected revision, values past their latch, and a pool that kept growing over the windows. |
| `[DCLF] the <epoch> epoch of frame N has no payload ... not submitted <- UNBUILT` | (warning) | The same, per epoch. |
| first person, forward and reflection lines | `<- EPOCH FAILED`, `<- NO DEPTH EPOCH`, `<- NO FORWARD RECORDING`, `<- NO REFRACTION DRAW`, `<- LATE FACES`, `<- FIRST-PERSON PARTICLE SPACE` | A view epoch that failed or had no depth epoch, a forward epoch without a recording, refraction members with nothing drawn, reflection faces captured late, and first-person particles placed more than 2000 units away. |
| `[DCLF] effects ...` | `<- EFFECT PIPELINE FAILED` | An effect pipeline that failed to build. |
| `[DCLF] tree LOD draws: ...` | `<- TREE LOD HOLES` | Tree LOD commits that could not draw a frame. |
| `[Snapshot] copy group: ...` | `engine reads outside a member on scene work <n>` | Engine memory read by the scene lane outside a copy group member. Must be 0. |
| `[DCLF] release guard (T6b3e, CS_DCLF_RELEASE_GUARD): ...` | `<- LANE ENGINE RELEASE` | An engine object's last release on a DCLF thread. |
| `[DCLF] scene pump (T6b3d): ...`, `[DCLF] scene pump wakes by source ...`, `[DCLF] event to adoption ...` | | Passes a frame, passes that changed nothing, publications, and the delay from an event to the frame that installs it. |
| `[DCLF] [CPU] N frames, record ..., batches of N lanes (the setting); a frame's cull (pool) by view: ...; record (DXVK's CS thread) by site: ...` | `<- <site> DREW NOTHING`, `<- NOT QUEUED`, `<- UPLOADS NOT TAKEN` | The CPU pipeline's window (only while CPU frames ran): per view a frame's cull time, batches and draws; per site the callback's record time and how many drew nothing; secondaries, the callbacks' waits for a batch, the frame slots' waits. A site whose callbacks all drew nothing is the CPU path's "sequences 0". `NOT QUEUED`: DXVK took no external commands. |

### Accepted differences

These are known, measured and left as they are. [dclf-open-defects.md](./dclf-open-defects.md), "Accepted differences", has
the measurement and what would remove each; this list says how each shows in the checks.

| Difference | How it shows |
| --- | --- |
| A root seen again is drawn for one frame with its old fade (`FadeStateCS` runs a frame ahead). Fade verdicts lag one frame by design. | One-frame draws of roots that snap out; no flag. |
| Shading written during a frame (a controller on the animation job, a cull's `GetRenderPasses`) is drawn from the next frame. | No flag. |
| Tree LOD instances the engine leaves hidden after `allVisible`: DCLF draws by the intended rule. | The tree LOD mirror line's `shown by allVisible without a refill`. |
| Reflection faces render early in the frame (`Main::Draw`, before the world), so they light with another moment's sun. | No flag: `DirLightDirection` differs in about the fifth digit. DCLF reads the sun direction from the frame lighting block (PS b13), not from a row. |
| Terrain Blending leaks write mode 1 into the blended decals after its hook; DCLF derives write mode 11. | An RT0 alpha difference the composite never reads. |
| `IsBeastRace` and Hair's ProjectedUV (see [Bugs found by parity](#bugs-found-by-parity)). | No flag. |
| Hint-10 passes DCLF does not model. | Not drawn; no flag. |

## Diagnostics and probes

### The diagnostic capture

The player's report of a problem. The menu's "Create diagnostic capture" (Settings, Diagnostic Capture) arms it, and it starts two seconds
after the menu closes, so the menu is in neither the screenshot nor the timings. The diagnostic capture key and `capture[=<seconds>]` (a
test step) start it at the next Present. It records for the slider's time (10 s by default), then a worker writes `CS-Capture-<time>.zip` beside the log with
Windows' `tar.exe`. If the zip fails, the folder is kept. It runs with DCLF off, not installed or unavailable too. The parts that
need DCLF's scene work say "skipped" in the manifest. Everything in it works in Release builds.

The capture is made of sections. `src/Diagnostics/Capture/` is the core: the phases, the sections' order, deadlines and size limits,
the manifest, the redaction and the zip. It includes nothing of the game or a feature (`tools/layer-rules.txt` checks that). The general
sections (logs, memory, frame timings, environment, traces, the AMD GPU capture) are in `src/Diagnostics/Sections/`, DCLF's in
`Features/DrawcallLimitFix/Diagnostics/Capture/CaptureSections.cpp`. To put something new into the zip, register a contributor at
install. `Section.h` has the interface and its rules, `Helpers.h` the short forms for a file at the start or the end, a recorder that is
on for the window, and a ring of rows.

A section that throws, misses its deadline or passes its size limit is noted in the manifest under its name, and the others go on. A
cancel, in any phase, turns off everything the sections turned on and deletes the capture's files. The cs-test configs `capture-cancel` and
`capture-faults` check both in the game, and `tests/DiagnosticCapture` checks the core alone.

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

The bundle:

| File | What it answers |
|---|---|
| `manifest.json` | The window's frames and times, and each section's state: ok, skipped or failed and why. |
| `environment.json` | Build, game runtime, GPU, DXVK or native, DCLF installed / on / faulted / unavailable and why, every switch set, observers left on (a `warning` when any is: they slow the normal path), requested and active toggles, the graph's pipeline and cell kind, uptime and CPU time. |
| `features.json` | Every CS feature (loaded, version, disabled) and each DCLF integration's status line. |
| `settings.json` | The whole CS settings (`State::SaveToJson`). |
| `loadorder.txt`, `location.json` | The plugins in order; the player's cell, worldspace and position (read on the main thread). |
| `frame/` | Native only. One whole frame as the GPU got it: every submission, list, pass and command, and the objects they name. See [The capture's frame folder](#the-captures-frame-folder). |
| `shadows/` | Native only. What the sun's shadows were made from: see [The capture's shadows folder](#the-captures-shadows-folder). |
| `screen/` | Native only. Which screen buffer has the wrong size and which pass made it (`Diagnostics/Screen/`), with the findings first in `summary.txt`; the folder's `README.txt` describes each file. `passes.csv`: every pass of the frame, the areas, viewports, scissors and group counts it was given, and the size each fits. `buffers.csv`: every screen-sized texture, its last writer and its pictures. `before/`: what an earlier frame left, at its first read. `used/`: every buffer after its last write, and the composite's inputs. `surface/`: the lit colour, the normals and the ambient occlusion right before the composite, every texel. All of one frame, the anchor (`frame/b/`). `size-history.csv`: the session's changes of size and upscaler. |
| `portals.txt` | In a cell with a portal graph with rooms (interiors). One `CS_DCLF_PORTAL_DUMP` dump, whatever the switch is set to, taken at the window's first walk: `[walk]` holds the walk's lines (start rooms, each portal crossed and why, the occluders, every program against the engine's visibility map, the reached programs' streams, records and plane sets, the shared-node programs, the scene lists by room). `[roots]` holds the next full judge's lines: the summary, an `every root:` line per root, then the sample with chains and the engine's cull path. Each part keeps its first 20,000 (walk) or 40,000 (roots) lines and says how many it left out. `[room placements]` lists the player's cell's room placements from a ring of the last 2,048 placements in interiors with rooms, kept while SceneWriterFramework grants `cell-placement-calls` (the same fields as `CS_DCLF_PORTAL_DUMP=2`'s `room placement` lines, without the callers); it says when the ring is off or has wrapped. With no dump and no placements for the cell (an exterior), the file is left out and the manifest says why. The lines do not go to the log. |
| `portals/` | The portal history (`Features/Portals/Diagnostics/PortalHistory.h`), a row per frame of the window, whatever `CS_DCLF_PORTAL_DUMP` is set to; the folder's `README.txt` describes each file. `walks.csv`: every main walk (its camera, widening for late look and pad, the rooms it reached, its context's generation). `views.csv`: every render frame's drawn camera against the walk its programs came from (the look's angle past the walk, past its widening or not) and the dump's roots in the drawn view by their programs' answer. `roots.txt`: those roots tested against every frame's programs (PortalPrograms.hlsli's test on the CPU) while their bound is in the drawn view: the ones the walk's view planes culled, the ones that flipped between visible and culled, with frames and reasons, and the totals per room. `graph.txt`: the graph at the first walk and at each change (rooms with bound, multibound, cull mode, lights and children outside the bound; portals with their rooms and shared nodes; DCLF's indexes against the graph's lists), the rooms' bound changes in the window, and the session's graph timeline, kept whether or not a capture runs (the graph, its rooms and portals, and each shadow light's first selection with its engine rooms then). `lights.csv`: every shadow light candidate of every selection with its verdict, DCLF's walk, the engine's rooms before and after native places it again, the rooms holding it, slot and mask index, flagged `ENGINE-DIFFERS`, `STALE`, `PLACE-DIFFERS` or `NOT-HOLDING`. `strict-lights.txt`: each portal-strict light (Light Limit Fix's strict flag) when its engine rooms change. `shadow-picks.csv`: the render side's shadow lights per render frame, picked and why, mask, slices and whether DCLF drew their maps. With no walk of a graph with rooms in the window the files say so. |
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
| `logs/` | `CommunityShaders.log` (its first 1 MB and last 32 MB), the DXVK logs and device fault dump, `CommunityShaders-DCLF.ini`, `CommunityShaders.env`, and the [hang reports](#hangs) (`.txt` only). |

The text files have the user's profile path replaced with `%USERPROFILE%`.

Start with `python tools/capture/capture.py summary <zip>`. It lists what the capture shows to be wrong and which parts were skipped or
failed.

Reading a capture:

- **Slow frames.** `telemetry/capture.threads.csv` says which thread spends DCLF's time and in which zone. In `frames.csv`, compare `present_ms` with `dclf_render_thread_us`. A long Present with
  little DCLF time is not DCLF's render thread. A growing `scene_lag_frames` or queues that stay full mean the scene work falls
  behind. In `environment.json`, check `graph.cpuPipeline`, any `observers` and `warning`. Then compare the two growth censuses for
  containers that grew during the window. `telemetry/capture.stalls.csv` names the scopes that were off the CPU.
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


#### The capture's frame folder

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

#### The passes' contents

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

#### The capture's mesh folder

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
| `pools.txt` | Both pools' counters, and what recording the history costs. |
| `bytes/` | The bytes of suspect meshes, up to 192 MB, and of the most visible object LOD, up to 4 MB: the GPU's, and where they differ the index pool's and the engine's own copy. |

The picture has what the GPU-driven Z-prepass draws. It leaves out grass and tree LOD, first person, decals, water, and blended and effect
draws. Cells the CPU-driven pipeline draws (interiors) have no picture: there the meshes of every object in a draw set are checked, seen or
not. Meshes the engine rewrites (faces) have no checksum.

The history is always recorded (`EnginePorts/Buffers/GeometryHistory.h`, `Diagnostics/MeshCapture/MeshHistory.h`): the checksum is
taken on the thread that makes the buffer, and the events go into rings of a fixed size. `pools.txt` has the times and the memory.

#### The capture's poses folder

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

#### The capture's shadows folder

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

### The periodic report

`CS_DCLF_STATS=1` logs DCLF's full report every 300 frames into `CommunityShaders.log`. Its always-on lines (the culling, the leaks,
the scene pump and others) are logged every 300 frames while any parity or diagnostic switch is set, and every 18,000 frames in
normal play (`Reports::Interval`). Each window's averages cover that window's own frames. Lines start `[DCLF]`; the render graph's start
`[ORG]`. The [lines in every report](#lines-in-every-report) say which ones show that DCLF draws at all. The report also covers
the scene pump, the set and its leaves by cause, the tables, the pooled payload, the frame values, the shadow views and each
feature's own lines (`Api::ReportPoint`, registered by `RegisterReportLines`). `CS_DCLF_PASS_STATS` and `CS_DCLF_PROFILE` add
per-pass counts and scene-phase timings.

### The layout check

`python tools/dclf-layout-check.py` checks the rules in [dclf-layout.md](./dclf-layout.md), "The rules" (include directions, the
dependency guard in one place, the closed top level, passes through the schedule's executor alone, features owning no part of the
renderer), and baselines for function complexity (lizard, when installed). It exits 1 on a broken rule or an exceeded baseline.
`--update` rewrites the baselines (`tools/dclf-layout-baseline.json`) after a step that shrank them.

### The release guard

`CS_DCLF_RELEASE_GUARD` (`SceneRenderer/Observe/ReleaseGuard.cpp`): engine objects' last releases on DCLF's threads, by class. An
engine destructor run off the main thread can run Havok teardown and crash.

### GPU timing

-   DCLF's epochs replay kept recordings, which record no ORG pass timestamps, so ORG's GPU timing report is empty for them.
    Compare whole frames (`[Perf] rendered N fps (N ms)` in the log) and Tracy's CPU zones.
-   `CS_GPU_EVENT_TIMERS=<frames>` times the engine's events; select them by exact name.
-   Nsight Perf's range profiler drains around each range, so many small native ranges each pay a drain and DCLF's few large ones
    look cheaper than they are. Compare whole frames first ([nsight-perf.md](./nsight-perf.md)).
-   Tracy zone exports are large (gigabytes a run). Export them only when needed.

## How to validate a change

### The validation run

One run of about 60 seconds validates a step:
-   The camera moves and turns, so cells load and LOD swaps happen: `move` and `turn` steps (units and degrees per frame). A still camera hides alpha-test holes and most culling cases; rotation alone reaches
    few cases.
-   `CS_DCLF_PARITY=1` with `CS_DCLF_STATS=1`.
-   The full featureset: the log shows `[DCLF] featureset: full`, and no `UNKNOWN` switch.
-   Clean: every flag `<- OK`, or listed in [dclf-open-defects.md](./dclf-open-defects.md); no object named as not drawn that
    the scene should show; no validation messages about generated commands when the layer is on.

### Before trusting parity or performance: DCLF draws

A run in which DCLF draws nothing can look clean and fast: every store's parity can say "0 differ" while nobody draws the members.
Before reading parity or timing, check in each run's log:
-   `[DCLF] persistent draws (last frame, colour)`: sequences in the thousands in a populated cell, not 0;
-   `[DCLF] indirect draws (last frame) ... skipped:`: no `constants` or `texture` skips, and no `pairs read constant registers no
    frame slot supplies` warning;
-   set parity's `in the set and drawn by nobody`: 0.

### Timing runs

-   **Measure from frame 3000 on.** DCLF's SPIR-V programs and pipelines compile in the first frames of gameplay (Community Shaders'
    own shaders compile before the load). No long warm-up is needed beyond that.
-   **The game window must have focus.** Community Shaders skips its upscaler while another window has the foreground
    (`Upscaling::IsWindowUnusable`), which makes a run 1.5-2 ms faster at 4K. Compare only runs whose log has
    `[Streamline] DLSS evaluate`.
-   **Nothing else heavy runs.** Builds or other heavy processes on the machine inflated every Tracy zone by about 1.6x. Background capture (Discord Clips at 30 fps) adds 1-1.5 ms to one frame every 33 ms.
-   **No validation layer.** Check that no Vulkan layer is forced on before any performance conclusion: the Vulkan Configurator
    can force `VK_LAYER_KHRONOS_validation` on for every application through
    `%LOCALAPPDATA%\LunarG\vulkan\vk_loader_settings.json`, and `VK_LOADER_LAYERS_DISABLE` does not override it. With it, DXVK's
    command-stream thread saturates and native looked 3x slower. Confirm that `VkLayer_khronos_validation.dll` is not loaded in
    the game process.
-   **No parity switches** in a timing run, and the full featureset.
-   Compare alternating runs, never single runs: two runs of one build differed by more than a step's gain.
-   **Sequence the run in game, never from outside.** Every step goes in the cs-test config; a script that watches the log
    to swap files or call DevBench races the frames (a reload asked 10 frames after a file swap ran before the swap landed).
    Steps that help:
    -   A step's `wait` holds it until a condition holds: `reload` (the last `org:reload-shaders` finished and its rebuilt
        pipelines swapped in; one takes ~20 s), `settled` (the frames draw under the requested toggles on the pipeline they
        choose; at once with the feature off), `nvperf` (the last NvPerf capture done), `signal:<name>` (a remote client's
        `signal=<name>`) and `shaders` (Community Shaders' compile queue is empty: a run that compiles on demand, as
        `CS_DISABLE_FEATURES` makes one, has every shader in view built).
    -   `capture[=<seconds>]` takes a [diagnostic capture](#the-diagnostic-capture) at the next Present (no Explorer window, nothing on the clipboard).
    -   `graph-trace` writes every attached epoch's schedule at the next frame (passes in order, their barriers with each
        resource's state before and after, and cross-queue waits) to `<log directory>/graph-trace-<frame>/epoch-<n>.txt`, to see
        which pass writes what another epoch reads. `CS_ORG_GRAPH_RESOURCES_FRAME=<n>` does the same at frame n.
        `configs/river-trace.toml` takes one just before its first shot.
    -   `telemetry=<label>` starts a BasicTelemetry session for a phase, and `telemetry=off` ends the last. Each writes per-Present frame times, scope totals, off-CPU stalls and DCLF's zones by thread to `<log directory>/dclf-telemetry`, and a frame time summary and each thread's DCLF zone time to the log. DCLF's zones are `DCLF_ZONE` / `DCLF_ZONE_NAMED` (`Utils/Zones.h`), which open a Tracy zone and, during a phase only, a BasicTelemetry scope and a per-thread tally, so they record in builds without Tracy too. Use them in place of `ZoneScopedN` / `ZoneNamedN` under the tree.
    -   `mark=<label>` marks a phase's boundary in the log; `org:gpu-window=<label>` makes the GPU event timers
        (`CS_GPU_EVENT_TIMERS`, with an interval too large to reach) log the frames from there to the next window as one block,
        frames in flight included ("[GpuEvents] window '<label>'"; `-` is not logged).
    -   `org:nvperf=<range>|<range>...[#<samples>]` starts an NvPerf capture at that frame.

    DevBench's `communityshaders.dclf` queues one such command line (`<command>[=<arg>]`, or a console command) for the next
    Present.

### The Vulkan validation layer

In the lab, `org.validation=true` (`CS_ORG_NATIVE_VALIDATION`) loads the layer in native Vulkan, and its messages are the
"Vulkan validation:" lines of `CommunityShaders.log`. The layer reads its settings from the environment
(`VK_KHRONOS_VALIDATION_VALIDATE_CORE=1`, `_VALIDATE_SYNC=1`, `_GPUAV_ENABLE=1`). It stops after 10 reports an id, which hides
how many sites an id has: `VK_KHRONOS_VALIDATION_DUPLICATE_MESSAGE_LIMIT=400`.

In guest, DXVK makes the instance, so `org.validation` does not load the layer: use `--set dxvk.debug=validation`. The messages go
to the run's `SkyrimSE_dxgi.log`. `expect.no_log` is checked there too. Outside DXVK's switch, `VK_INSTANCE_LAYERS`
alone loads no layer through Mod Organizer 2; `VK_LOADER_LAYERS_ENABLE=*validation` does.

-   **`native-vulkan+core-validation`** and **`guest+core-validation`** run core validation over the start location, the menus, the
    upscalers, FSR frame generation, a resize, cell loads and a short flight, and fail on any validation error. A shot does not show
    generated frames: look at the window for those.

-   GPU-assisted validation disables itself on DCLF's indirect-bindable pipelines ("Unable to instrument shader using
    VkIndirectExecutionSetEXT"), and synchronization validation does not see descriptor-heap accesses. Neither checks DCLF's
    passes. `CS_ORG_DEVICE_GENERATED=0` (lab: `org.device_generated=false`) turns those pipelines off and keeps GPU-AV on.
-   With `org.validation` on, BasicRHI makes every pipeline from SPIR-V: the module identifier and pipeline binary stores are off,
    since the layer can't check or instrument a pipeline made from either. Builds from before that change need
    `BASICRHI_VK_MODULE_IDENTIFIERS=0` on NVIDIA.
-   Messages that are not DCLF's, which earlier runs showed (none appears in the native `core-validation` run):
    `VUID-VkDeviceCreateInfo-ppEnabledExtensionNames-03328`, `VUID-VkImageMemoryBarrier-newLayout-01198` (Streamline's copies of
    tags that are valid only at the call: it moves them to an undefined layout. CS tags FSR frame generation's inputs with longer
    lifecycles, so none is made; DLSS-G's still are), `VUID-vkQueueSubmit2-semaphore-03868` (swapchain semaphore reuse) and
    `VUID-vkAcquireNextImageKHR-semaphore-01779`. With FSR frame generation the layer also warns, without failing the run, of FFX's
    own luma history format (`rw_luma_history`) and of a descriptor pool without storage buffers. In guest, DXVK's log leaves out
    `VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00749`: FFX makes its swap chain's UI pipelines with line width 0.
-   DCLF's own open validation errors are in [dclf-open-defects.md](./dclf-open-defects.md).

### The CPU-driven pipeline

A/B it within one launch ([Timing runs](#timing-runs)): steps switch `dclf:pipeline=cpu` and back, then
`dclf:cpu-record=serial`, each at its own frame. A pipeline switch rebuilds the graph at the next build point,
so expect one frame-start wait line per switch. Frame time is the `[Perf]` line's; the `[CPU]` line gives the cull time on the pool
and the record time on DXVK's CS thread, which the CPU pipeline moves the GPU's cost to, and the render-thread budget line its
render-thread share. Before trusting a CPU run, check the `[CPU]` line: every site with callbacks (shadow, depth, colour,
forward, first person when it is on) and none tagged `DREW NOTHING`, and each view type the scene has (sun or point, sky,
reflection with water in view) with batches and draws. Run the Vulkan validation layer once per change to the sites (the external commands' barriers
and state); with the shadow site on it loses the device (dclf-architecture.md, "The CPU-driven pipeline", Open).

### Other runs

-   **Cell-load stress:** a flight across cells (a `move` step), or `console` steps with
    `coc` (for example `coc WhiterunDragonsreach`, then `coc Riverwood`).
-   **Graph rebuild:** an `org:rebuild` step. Expect one frame-start wait line, no withdrawal, and sequences
    above 0 after it.
-   **Growth:** `CS_DCLF_TABLE_START=small` makes every growable table grow early and often.
-   **Weather and feature paths:** a `console` step `fw 10a241` makes it rain (the precipitation mask);
    `player.damageav stamina 1000` exercises Advanced Skin's wetness; `pov=first` and `draw=1` steps exercise first person;
    `player.sendanimevent attackStart` with spawned enemies gives blood decals.
-   **Places** that cover the classes: Riverwood (waterfall foam, mist, the river, bridge spray), an inn with candles and a fire
    (refraction, particles, light cards), Whiterun and Dragonsreach (an interior with portals), a dungeon, and save and load.
-   **An intermittent bisect** re-runs the control at the end as well as at the start: a GPU fault from an earlier crash can
    persist.

## Crash triage

### CPU crashes

-   **The crash logger's logs** are `Documents\My Games\Skyrim Special Edition\SKSE\crash-*.log`. They give addresses as
    `SkyrimSE+offset` with the Address Library ID; the code names engine functions by their AE 1.6.1170 address
    (`FUN_14xxxxxxx`) and `RELOCATION_ID`. Decompile the faulting function before attributing a crash: the logger's labels can
    be wrong (it labels by the nearest symbol), and a probable frame is not the same as a stack-scan hit.
-   **Community Shaders' minidump**, `CommunityShaders.dmp` beside the game executable, is written from outside the game by
    `tools/crash-dump-helper` (`CommunityShadersCrashDump.exe`). The plugin starts it at load (`CrashDump.cpp`,
    `CrashDump::Start`). The dump is for the exception that ends the process: an unhandled exception filter (chained to the
    one installed before it) signals the helper and logs `[CRASH] unhandled exception <code> at ... (<module>+<offset>) ...
    Writing CommunityShaders.dmp`. A vectored handler logs the session's first 16 faults at first chance (`[CRASH]
    first-chance exception ...; a handler may still catch it`) without a dump: a handler may still catch them, and the
    game goes on. A crash logger installed after Community Shaders that does not chain its filter replaces this one, and
    then there is no dump. `MiniDumpWriteDump` run inside the game deadlocked on the heap lock. Read the dump with cdb or
    WinDbg. `CS_TEST_CRASH=<seconds>` faults a worker thread that long after load, to test the path end to end; it is
    read before the dev environment file is applied, so set it in the process environment.
-   **Heap corruption** shows its fault later and elsewhere. Typical DCLF causes are an engine object read through a raw pointer
    nothing held, and a last release on the wrong thread. `CS_DCLF_RELEASE_GUARD` names the thread.

### Hangs

-   **The render thread watchdog** (`HangWatchdog.cpp`) writes a report when no Present has happened for 15 s
    (`CS_HANG_WATCHDOG=<seconds>`, 0 turns it off). It starts at data load and only counts while the game has the foreground,
    or once it has seen the game present without it (`bAlwaysActive`, test runs on another monitor). It does nothing while a
    debugger is attached. The crash dump helper writes the report from outside the game: `CommunityShaders-Hang-<time>.txt`
    beside the log, with every thread's stack and the stuck thread first (symbols from the PDBs beside the modules), and a
    minidump `CommunityShaders-Hang-<time>.dmp` for cdb or WinDbg. The log has `[HANG]` lines: the stall, the report written,
    one line a minute while it lasts, and the recovery if it ends. There is one report per stall and at most three a session,
    and the six newest are kept. The [diagnostic capture](#the-diagnostic-capture) copies the reports into `logs/`.
-   **The stuck thread is the last one that presented.** A loading screen presents from one of the engine's job threads, the
    game from `Skyrim Main`.
-   **`CS_TEST_HANG=<seconds>`** makes the render thread sleep past the threshold once, that many seconds after the watch
    starts, to check the watchdog and the helper end to end. Both switches are read from the environment (`CommunityShaders.env`
    beside the log), not from `CommunityShaders-DCLF.ini`.

### GPU crashes

-   **Aftermath dumps** are armed whenever Community Shaders is built with `AFTERMATH=ON` (the default; it needs the Nsight
    Aftermath SDK). A GPU fault writes `gpu-crash-<stamp>.nv-gpudmp`, plus `gpu-crash-<stamp>-shader-<id>.nvdbg` shader debug
    info, into the SKSE log directory, and logs `[Aftermath] GPU crash dump written to ...`.
-   **Fault details need a diagnostic configuration.** With `DXVK_DEBUG=hang` DXVK records checkpoints and debug-utils labels
    for its work and ORG's, and Community Shaders turns its crash markers on (`DxvkLoader.cpp`). It serialises command recording, so it is a diagnostic configuration, not a
    default. Without it a dump has no fault details or markers. The fault address, resources and warp PCs also need
    `DXVK_AFTERMATH_RESOURCE_TRACKING=1`, `DXVK_AFTERMATH_SHADER_DEBUG_INFO=1` and `DXVK_AFTERMATH_SHADER_ERROR_REPORTING=1`
    (`extern/dxvk/src/dxvk/dxvk_adapter.cpp`).
-   **Decoding.** `tools/aftermath-decode` builds `aftermath-decode <dump.nv-gpudmp> [--debug-info <dir>] [--spirv <dir>]
    [--lowered <dir>] [--json <out.json>]`. It prints the device status, the page fault (address, access, client, resources), the
    active shaders and the last markers per context, and writes the SDK's full JSON (by default `<dump>.json`). `--spirv` names
    ORGModuleServices' shader cache (`Data/ShaderCache/v3`, in MO2's overwrite folder), so the faulting warps map to SPIR-V, and to
    HLSL lines with `CS_DCLF_SHADER_DEBUG` on (the default). Configure it with the main build's vcpkg packages for zstd
    (`-DCMAKE_PREFIX_PATH=build/<preset>/vcpkg_installed/x64-windows-static-md-release`), and rebuild it after a shader store
    format change: an old build indexes 0 shaders.
-   **Native Vulkan dumps** name lowered modules. On the descriptor buffer and descriptor heap binding models BasicRHI lowers every
    module before `vkCreateShaderModule`, so no store artifact has the dump's shader hash. Lowering is deterministic: run the same
    build on the same GPU with `BASICRHI_VK_DUMP_LOWERED=<dir>` (a short load is enough, no crash needed; it also turns the module
    identifier cache off, so every module is lowered) and pass `--lowered <dir>`. The decoder prints the lowered module, its entry
    point and names (a cbuffer's name such as `FrameValuesScatterConstants` usually says which shader it is), and, with `--spirv`,
    the store artifact its input came from. cs-test passes `[env]` to builds without the test harness too (Release).
-   **DXVK's own output.** Community Shaders points `DXVK_LOG_PATH` at the SKSE log directory, so `SkyrimSE_d3d11.log`,
    `SkyrimSE_dxgi.log` and, on a device loss with `VK_EXT_device_fault`, `SkyrimSE_device_fault.bin` land beside
    `CommunityShaders.log`.

### Reproducing and bisecting

-   **Startup loops** reproduce faults in the first DCLF frames: a cs-test config with an `exit` step soon after `world-ready`,
    the game relaunched at once.
-   **Bisect by arms and rates.** Run each arm until its first loss and compare counts; an intermittent fault needs many runs per
    arm before an arm is cleared. Re-run the control at the end.
-   **Reduce the configuration** with `CS_DCLF_PIPELINE`, to tell
    DCLF's work from the render graph's submission paths.
-   Open crashes are in [dclf-open-defects.md](./dclf-open-defects.md), "Open crashes".

Not verified here: the crash logger's exact log format (it is a separate SKSE plugin), and that a release build of
`tools/aftermath-decode` sits at a fixed path (it builds with CMake from `tools/aftermath-decode/CMakeLists.txt`).

## Bugs found by parity

Bugs DCLF's parity checks found in other Community Shaders features, in the engine, and in the libraries DCLF runs on.
-   **Feature bugs** are each their own fix, in that feature. DCLF imitates none of them: it binds and computes what the feature
    intends, and the parity checks report the difference. An engine or feature shader that depends on the previous draw's
    bindings is a bug to fix there, not an order for DCLF to reproduce: DCLF registers and draws in its own order.
-   **Engine bugs** cannot be fixed at the source. Where the native result is undefined, DCLF picks a deterministic rule, stated in
    the entry, and the parity checks compare against that rule.

### In other Community Shaders features

**TruePBR: a loader thread writes MATO data into materials that are being drawn.** Still present.
-   Where: `TESBoundObject_Clone3D` in `src/TruePBR.cpp` (`TESObjectSTAT`'s vtable, slot 0x4A) applies a static's material object
    to every geometry of the freshly cloned model with `ApplyMaterialObjectData`.
-   The fork-before-write forks only when the material already has a different owner with a different MATO
    (`prevOwnerRefID != 0 && prevOwnerRefID != ref && materialObjectData != pbrData`). A material nobody has claimed has owner 0,
    so it is written in place, and every reference sharing it picks up this reference's values. The write runs on a loader thread
    in the middle of a frame.
-   Evidence: compared with the engine's own draws, `PS PerMaterial 22` (`ParallaxOccData`, filled from the projected material's roughness and specular
    level) differed on terrain cliffs that shared a material with a newly loaded reference: DCLF 1, native 0.7.
-   Proposed fix: fork whenever the material is not exclusively this reference's (its reference count, or
    `BSLightingShaderMaterialPBR::All`). A fresh copy is drawn by nothing until the clone is attached, so writing it from the
    loader thread is then safe.
-   DCLF's side: nothing to change. `ApplyMaterialObjectData` reports the write (`NoteWritten`) and DCLF corrects the record on the
    next frame.

**Subsurface Scattering: `IsBeastRace` stays set from the previous face draw.** Still present.
-   Where: `SubsurfaceScattering::BSLightingShader_SetupSkin` in `src/Features/SubsurfaceScattering.cpp` sets or clears
    `ExtraShaderDescriptors::IsBeastRace` only for properties with `kFace` or `kFaceGenRGBTint`; every other draw inherits the
    last value. Lighting.hlsl writes it into `Masks.y` for the `SSS` + `SKIN` permutation, and `SeparableSSSCS.hlsl` picks the human
    or beast profile by it. So a body skin draw gets the last face's profile. The actor comes from `geometry->GetUserData()` and
    the bit defaults to beast when that is not an `Actor`.
-   Proposed fix: decide the bit for every Lighting draw in the deferred pass: skin by the owning actor's race (walking up to the
    reference), everything else cleared.
-   DCLF's rule: the bit is per object, decided as SSS decides it today, for faces only
    (`Integrations/SubsurfaceScattering`: `kObjectBeastRace`, `kRecordBeastRace`). Once SSS decides it per draw, DCLF needs the per-object bit for skin
    objects too.

**Wetness Effects: the shore term darkens menu and loading-screen models in D3D11.** Still present, and left as it is.
-   Where: the shore wetness in `package/Shaders/Lighting.hlsl` (`shoreFactor` from `wetnessDistToWater`, then `shoreWetness` and
    `wetnessGlossinessAlbedo`). It reads the world's water table at the draw's coordinates and is not gated by `inWorld`, so a
    menu scene's model, which is not in the world, is treated as standing on a shore. The rain term beside it is gated
    (`wetnessOcclusion` is 0 outside the world).
-   Evidence: the loading-screen model's mean luminance at the same shot point in plain D3D11 is 16.2 with Wetness Effects on and
    21.1 with it off. The pale war paint on loading-screen actors is the same effect.
-   Found by the loading screen port's comparison against D3D11. The ORG build has
    no wetness on these draws, so the two builds differ there. Model area mean in that comparison: ORG 14.1 to 14.3, D3D11 15.2
    with Wetness Effects on.
-   Proposed fix: gate the shore term by `inWorld`, as the rain term is. The D3D11 build then matches the ORG build on menu models.
-   The ORG build's rule: no wetness on models outside the world. The difference against D3D11 is accepted until the fix.

**ShaderCache: the shadow masks' filter selector 3 is unsupported, so every shadow mask builds SHADOWFILTER 0.** Still present.
-   Where: `ShaderCache.cpp`'s Utility defines take the shadow mask filter from the descriptor's bits 17-20 and accept 0, 1, 2, 4
    and 8. The engine's sun, spot and point light masks carry 3 there (bits 17 and 18: descriptors `0x262102`, `0x462102`,
    `0x1062002`, `0x462002`), so each build logs `Unsupported Utility shadow-filter selector 0x3` and falls back to SHADOWFILTER 0:
    one plain sample of t3 and a hand compare, with no PCF. Both the D3D11 and the ORG builds take the same defines.
-   Unverified: what the engine means by 3. The table treats the field as one bit per filter; the field may be a number, and 3 a
    filter the table maps to nothing. The vanilla shader's own handling (the engine's Utility PS for these descriptors) is the
    reference to read before choosing a fix.
-   Found by the shadow mask port's parity (engine/shadow-mask.md, "The shadow map at t3 and t4"): the ORG build read t3 as the engine
    latched it, a null view, and every sun mask came out black. The ORG build now reads the shadow map through t4's index, so it
    matches the D3D11 build whatever the fix here turns out to be.

**Terrain Blending leaks write mode 1 into the blended decals that follow its hook.** The difference is on RT0 alpha only, which
the composite never reads. DCLF's rule: derive write mode 11 for those decals; the difference is accepted.

**Community Shaders swaps the blend table** for its deferred variants between `StartDeferred` and `ResetBlendStates`. Not a bug,
but a trap: DCLF captures the engine's state objects inside the deferred pass (`CaptureEngineStates`), and opaque pipelines take
their write masks from the engine's state for their write mode (`kOpaqueWriteMode`), never a default blend state.

**Physical Sky: the deferred composite's aerial perspective has no depth without Dynamic Cubemaps.** Possible bug, not found by a parity
check.
-   Where: `Deferred.cpp` binds the composite's t4 `DepthTexture` only when Dynamic Cubemaps is loaded (upstream does the same,
    `a03587448`, `Deferred.cpp:386`). `DeferredCompositeCS.hlsl` applies the aerial perspective only for `depth < 1`, so with t4
    unbound it reads 0 and adds nothing.
-   It may be intended: only the cubemap path may need that view, with the aerial perspective covered elsewhere. Not confirmed.
-   The ORG port keeps upstream's behaviour: its aerial perspective reads depth only when Dynamic Cubemaps is loaded.

**Physical Lens and Camera FX: generated frames do not follow lens effects.** Accepted; not found by a parity check.
-   Where: the hudless image frame generation reads holds Physical Lens's image mapping (distortion, chromatic split), ghosts and
    starburst, and Camera FX's distortion and grain. The engine's motion vectors describe the undistorted scene, and ghosts move
    against their light sources, not with the geometry. Generated frames therefore misplace these effects. Guest has the same
    mismatch.
-   This is accepted. If distortion shows, the inputs
    pass can warp the motion vectors by the lens's image mapping.

### In the engine

| Bug | DCLF's rule |
| --- | --- |
| Hair with ProjectedUV shades another object's snow: `BSLightingShader::SetupGeometry` (`0x1414dd040`) writes `TextureProj` (VS PerGeometry 6) and `ProjectedUVParams` 1-3 (PS PerGeometry 12-14) for every technique but Hair (6), while hair passes can carry bit 15. The draw reads the previous projected draw's constants. | Hair draws without the projection: `DrawnPassDescriptor` drops bit 15 from a Hair pass (`HairProjection`, `SceneRenderer/Shading/LightingDescriptors.h`). |
| `BSOcclusionPlane::WithinFrustumDistFirst` (`0x140e23e10`) tests the camera's foot point against the plane's rectangle along rows 1 and 2 of its rotation, while the corners (`BSPortal::sub`) lie along columns 0 and 2: an axis-aligned plane's rectangle is an infinite horizontal band. After a failed frustum test the walk then takes a plane wholly outside the view, with the stale edge flags of an earlier test; with all four clipped, its occluder is the infinite plane, and everything behind it is culled. The engine's frames rarely show it: the actor culler (`FUN_1414a8ba0`) judges the graph's planes first, with no rescue, and the walk skips those it rejected. Found 2026-10-23 in Whiterun (SurWR): two planes 8 and 26 units beside the camera hid the wall, the floor and about 5,000 objects a frame; set parity's in-view rejections and portal parity's "matching with the engine's occluder states" counted it without flagging it. | Judge every graph plane at the walk's start as the actor culler does (`PortalViews::PlaneJudged`: the corners against the camera-relative frustum, a one-sided plane only from behind), and a start room's untested planes the same way. Portal parity rebuilds the engine's program with its states and its walk's test before counting a difference. |
| Glacier and ice snow layers read SparkleParams past their material's end: vanilla `Landscape\Ice\*.nif` (IcebergLedge01, GlacierRubbleTrim01/02, GlacierSlab01, GlacierEndLg01, GlacierStraightLg01, IcePileL01) are BSMultiIndexTriShapes whose snow layer property (kMultiIndexSnow and kProjectedUV: MultiIndexSparkle, technique 0xe) carries a plain `BSLightingShaderMaterial` (NIF shader type 0; the loader, SE `FUN_1412cfbc0` / AE `0x1414b7f70`, makes the 0xb0-byte Snow class only for types 10 and 0xe). `SetupMaterial` (AE `0x1414dc310`) reads SparkleParams at +0xa0..+0xac on any class, so it takes the next heap object's bytes (pointers, reference counts, once a float moving every frame); the sparkle test (`z * sparkleColor >= 0.5`) is off for nearly every value seen, so the engine draws them without sparkle, by accident, on both runtimes. Found 2026-10-23 by the material port's `<- MATERIAL PORT` on an SE route past the glaciers. | Toggle `plain snow sparkle` (`CS_DCLF_PLAIN_SNOW_SPARKLE`, default on): a plain material at technique 0xe gets the Snow class's constructor default (1, 1, 1, 1: the sparkle intended); off, zeros (the engine's look without the bug). `MaterialPortVanilla`, technique 0xe. |
| `bhkWorld::InitHavok` (`0x140e86ad0`, `Hazard::InitHavok`'s: a projectile or a quiver) moves a collision object between nodes: `SetCollisionObject` on the new one, the old one's `+0x40` cleared inline (`0x140e86fb7`, `0x140e870c6`). | SWF's `SWF_HOOK_HAVOK_INIT`; both nodes' bodies after the call. Mirror parity's 7-12 missed `node body` a window (`ArrowQuiver`, the soul gem) went to 0. |
| A flora's harvested look (`FUN_1401e95a0`, from the harvest `FUN_1401e8ef0` and the harvestable 3D's setup `FUN_1401e9450`) swaps each alpha's threshold (+0x32) inline between the unharvested and harvested values (128 -> 160), recursing over the 3D's geometries. | SWF's `SWF_HOOK_FLORA_HARVEST_ALPHAS`; each geometry's alpha threshold after the call. Missed `alpha threshold` (35-60 a window) went to 0; `alphas:` named the writer. The flowers still drew unharvested until a rebuild: an alpha update reached only the mirror, and the join's binding check (`MemberBindingStands`, the derivation's witnesses) did not cover the alpha. Now each alpha writer also pushes a property event on the alpha's key on a change (its dependents joined again), and the witnesses hold `LeafView::AlphaState` (flags and threshold). Harvests show at once (in game, 2026-10-23). |
| Papyrus `Disable` with a fade (`FUN_140a3db90`) sets the 3D's LOD type to 9 inline before queueing the disable; the script command `Enable` (`0x14034c9f0`) resets a type of 9 to the model's. Critter scripts disable themselves with a fade. | SWF's `SWF_HOOK_REFERENCE_DISABLE` and `SWF_HOOK_ENABLE_COMMAND`; the fade node's LOD type after each. Missed `node fade type` (critters, 1 -> 9) went to 0. |
| `SetupMask` culls without `cameraRelatedUpdates`, so faded-out roots and new cells' roots are missing from the engine's occlusion maps. | Apply the same rule (`kCullFadeOnVisible`). |
| Utility's cull mode is per pass (0 for two-sided), so the engine's state after a view is the last pass's. | A shadow or occlusion view's raster state is its table entry with back-face culling; two-sided casters draw unculled by key. |
| The engine alternates a shadow viewport's max depth (1, 0.99997, 0.999985). | The depth range is a value in the view block (`DCLFDepthRange`), not part of the shape. |
| `RenderShadowmap` binds the target only for a descriptor that clears. | A point light's hemisphere 1 draws into hemisphere 0's slice (`PredictTargets`). |
| Indoors the sun does not draw (`0x14338c911`), so no full-frustum cull runs. | Make no sun views on such frames. |
| The engine stamps actors' animation frame only from depth and shadow registrations. | DCLF stamps it from its own shadow views (`UpdateActorRate`). |
| `SetupGeometry` case 0xc advances a tree node's previous timer; the sway scale at form `+0xB0` exists only in tree forms, and statics can use tree models. | Never evaluate tree setup per tree: the GPU's tree wind does the write's job. Animate, and scale the gust of, only a tree form's node, and a `BSTreeNode` only if its form has bones and `FUN_14147d640` selects it. |
| A tree's near-list test reads a cull result (`FUN_14147d640`); a fade root sampled during the frame is a step ahead (its cull updated the node). | Tree seeds (`TreeStaticOfNode`) and fade seeds are read on the render thread at `Kick`, before the culls. |
| The engine's fast square root shifts arithmetically, and some tree-animated ferns hold an uninitialised negative squared distance. | `FastSqrt` matches the engine's shift. |
| The engine's empty fade node (a static `BSFadeNode` at `0x14332a2a0`, read as null by engine readers). | Treat it as no node everywhere a fade node is read (`Engine::EmptyFadeNode`). |
| `BSMultiBoundNode::OnVisible` reuses a cached cull result for modes 0 and 2 while `lastAccumTime` matches. | Restore any value DCLF writes into a multibound for the tree loop right after the loop. |
| The actor pre-cull (`BSFadeNodeCuller`) sets bit 12 and, off screen, `kNotVisible` every frame; Process1 passes a preprocessed node unless `kNotVisible`, whatever its room. | `FadeStateCS` makes the pre-cull's test itself (frustum only, no room program). |
| The animation job runs fade updates and controllers beside the render thread; the engine writes inside the read window (`currentFade`, billboards, texture transforms, Havok transforms). The "Cell animations" job ("Main render scene" list) updates the animated references once the shadow cull is done, inside Main::Draw, while FrameValues samples them: texture transforms parity's falloff and base colour differed in most SE windows. | `FadeStateCS` models the animated fade updates (`AnimatedFade`); per-frame values are sampled by FrameValues, structural ones come from events. Parity drains the controller queues again after its compare and treats late events as queued, not missed. The cell animations update waits for the frame's sampling and runs with the window suspended (`WindowWriters`): 0 texture transforms differences after. The "Animated cell object update" job (Havok's node transforms) does the same, from its queuing call to the end of its wait. |
| 11 inline stores reset `currentFade` outside any hooked function (cell and sky placement). | All patched (SceneWriterFramework's `SWF_EVENT_FADE_RESET`): the mirror must see every write. |
| A property's fade node is set after its geometry's attach; clones point shared properties at the newest clone's fade node. | `PropertiesSetFadeNode` pushes a leaf update with pins; an unpinned fade node is acquired from a root owner or asked of the render thread (`AcquireFadeNode`). |
| Fade-node statics are reached through `AsFadeNode` (vtable); `netimmerse_cast<BSFadeNode*>` misses some. | Captures use `AsFadeNode`. |
| `TESWaterReflections::Update` hides the player's 3D and water objects around the cube faces; `Main::Draw` hides the first-person skeleton. | Capture those hidden bits with the frame (`FrameGlobals::cullHidden`); never publish them as scene changes. |
| The behaviour graph shows and hides an actor's parts during `Main::Draw`. | A hidden actor part, or a fading non-member, blocks its light and sun entry's exclusion (`SceneRenderer/Scene/Model/Eligibility.h`). |
| The engine moves the first-person skeleton into root space mid-frame (`FUN_1414cb020`). | First-person rows and palettes are sampled at `Kick`, before the shift. |
| `Skin::GetWetness` advances an actor's fade on its first call each frame and is not thread-safe. | Wetness is captured on the render thread at the frame start, once per actor. |
| Detached roots are freed before the frame starts while a list filter made earlier names them. | Readers keyed by entry candidates may dereference them only because the candidates hold their entry nodes; the last owners release through `EngineReleases` at Present. |
| Engine destructors run Havok teardown and crash off the main thread. | No last release of an engine reference on a DCLF thread (`HandBack`, `EngineReleases`; observer `CS_DCLF_RELEASE_GUARD`). |
| A `BSTSmartPointer` release of an engine material deletes it without removing it from the material database. | Release through the engine's manager (`MaterialReference`, `kMaterialRelease`). |
| `FUN_14147a430` takes the LOD output as a float in XMM1. | Pass a float. |
| `BSLightingShader::SetupTechnique` writes `VPOSOffset` after unmapping PerTechnique (it works on DXVK). | DCLF reproduces the value; `ConstantMirror` re-reads mapped buffers from their last mapping. |
| `BSLightingShader::SetupMaterial` takes IBLParams from the shader object, not the material; IBLParams (PS 29) and FogColor drift with time of day, and no Lighting stage reads them. | Kept at first evaluation (`KeepUnreadFloats`, `KeepTechniqueFog`); not material state. |
| MaterialData.x (the envmap LOD fade) is `SetupGeometry`'s for techniques 1, 0xB and 0x10. | `SampleShading` writes it for all three. |
| SSE Engine Fixes writes PS 6 in `SetupGeometry` and NOPs `SetupMaterial`'s write. | Detected by instruction and ported in `GeometryPort`. |
| Weapon blood's AlphaTestRef comes from two globals `BSTempEffectWeaponBlood` writes each update. | Sample them as a frame value. |
| Some node classes implement child edits themselves (`BSParticleSystemManager`, `BGSDecalNode`, `BSFaceGenNiNode`); ShadowSceneNode's queued light removal detaches through no hooked function. | Each is detoured (`SceneEvents.cpp`, `Features/Decals/DecalHooks.cpp`); an out-of-world attach naming a held record evicts it (`SceneMirror::Evict`). |
| The engine reattaches a held outgoing LOD block from a cached handle; no detach erases it. | A reattach posts a kept notice that releases the hold-out (`ApplyGateKept`). |
| A decal with no z-write and bit 18 would cast into a paraboloid light by the code, but never does. | Its own reason, `ShadowReject::DecalPointLight`; parity reports any registration of one. |
| Box corners' grouping (`FUN_140e209e0`): corners 0 and 4 are `((X + C) + Y) +- Z` in the disassembly; the decompiler showed another order. | Port float arithmetic from the disassembly when the decompiler's order differs. |
| The address of a freed buffer is reused at once (DXVK). | A buffer address is never an identity (index pool ranges per slot; `GpuResources::Prefetch` holds a reference). |
| `FogFarColor.w` is copied from uninitialised stack memory; the permutation buffer's `IsSun` and `GrassSphereNormal` stay set from the last sky or grass draw. | Harmless: Lighting reads none of them. |

Engine screen blood (`BloodSplatter`) and the first-person fire's changing size are engine behaviour, not DCLF defects.

### In CommonLibSSE-NG

| Bug | DCLF's rule |
| --- | --- |
| `NiSwitchNode`'s fields, and other members declared after a runtime-sized base, sit at VR's offsets in a multi-runtime build. | Read them at AE offsets (`Engine::ReadSwitch`). Never read members CommonLib declares after a runtime-sized base. |
| `NiBillboardNode::userFlags` is not at AE's `+0x128`. | Read the face mode at the AE offset (`PlacementRows::BillboardFaceMode`). |
| `NiTArray::size()` counts only non-null entries. | Iterate children to `free_idx()`. |
| `VertexDesc::GetSize` omits landscape data. | Take the stride as the description's low nibble times four. |
| `BSBatchRenderer::renderPass` is declared `BSTArray<PassGroup*>` but holds `PassGroup` structs inline. | DCLF reads it as inline structs. |

### In DXVK, BasicRHI and the render graph

Fixed in the forks; each fix states an invariant DCLF depends on.

| Bug | Invariant |
| --- | --- |
| DXVK's command-stream thread woke one waiter per synchronized chunk (`notify_one`); the ORG interop lets several threads wait for their own sequence numbers, so the right one could sleep forever (`extern/dxvk/src/dxvk/dxvk_cs.cpp`). | Interop waits are multi-waiter: wake all (`notify_all`). |
| DXVK's import paths (`importBufferResource`, `importImageResource`, the sparse `createAllocation`) popped the shared allocation pool unlocked, while loaders created buffers (`extern/dxvk/src/dxvk/dxvk_memory.cpp`). | Every import path takes the allocator's mutex. |
| A second `vkQueueSubmit2` concurrent with DXVK's submission thread lost the device (a page fault at 0 on the first DCLF frames). | Every submission ORG makes to DXVK's graphics queue goes under DXVK's submission lock (`RenderGraphRuntime.cpp`). ORG's own compute, copy and upload queues take `dxvkLockQueueSubmissions` instead since 2026-11-26 (held around DXVK's submissions, never across a present): frame generation's present holds that lock while it waits for the frame, which may wait for a compute batch or an upload (perf3-compute.md). The epoch's end waits on a semaphore of the runtime's own (`computeExit`), not on a graph timeline a rebuild destroys. |
| BasicRHI's copy service made command pools for the graphics family while submitting to a spare transfer queue. | Command allocators are made for their queue (`Device::CreateCommandAllocator(const Queue&)`). |
| BasicRHI's Vulkan push data: a 20-byte token lost the device on NVIDIA GA102. | Push data is split into tokens of at most 16 bytes (`kMaxPushDataTokenBytes`). |
| BasicRHI's Vulkan `frontCCW` was inverted relative to D3D12. | The D3D meaning on both backends; DCLF passes the engine's winding. |
| External Vulkan work (Streamline) right behind a graph epoch computed garbage. | It is separated by `Upscaling::SeparateFromGraphEpochs` ([render-graph.md](./render-graph.md)). |
