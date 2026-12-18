#include "Testing/SwitchRegistry.h"

#include "Feature.h"
#include "Testing/Internal.h"
#include "Utils/Switches.h"

#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <set>

namespace Testing::SwitchRegistry
{
	namespace
	{
		using enum Type;
		using enum Kind;

		// Every switch the game reads, in alphabetical order (checked below). DCLF's Core reads its rows through
		// DCLF::Switch. DCLF's features register their own (DCLF::RegisterSwitch). A name read at run time that is in
		// neither is logged (NoteRead), so a new switch shows up. A key makes the row a typed cs-test config key.
		// The game's dump of this table (CS_TEST_LIST_SWITCHES) is cs-test's schema: regenerate it after a change here.
		constexpr Row kSwitches[] = {
			{ .name = "BASICRHI_BARRIER_PROBE" },
			{ .name = "BASICRHI_BARRIER_PROBE_FILE" },
			{ .name = "BASICRHI_COMMAND_POOL_PROBE" },
			{ .name = "BASICRHI_COMMAND_POOL_PROBE_SHARED" },
			{ .name = "BASICRHI_COMMAND_POOL_SITES" },
			{ .name = "BASICRHI_D3D12_RESET_TRACE" },
			{ .name = "BASICRHI_DEVICE_MEMORY_REPORT", .description = "Vulkan: 0 makes the device without the driver's device memory report, on by default where the device has it" },
			{ .name = "BASICRHI_DX12_FULL_BARRIERS" },
			{ .name = "BASICRHI_DX12_SUBMIT_LOG", .description = "1: each D3D12 queue's last 64 submissions in the stall report" },
			{ .name = "BASICRHI_DX12_TEST_NO_DEPTH" },
			{ .name = "BASICRHI_HEAP_BIND_REPEAT" },
			{ .name = "BASICRHI_KEPT_LIST_CHECK", .key = "org.kept_list_check", .type = Int, .defaultValue = "0", .description = "1: in a D3D12 stall or lost-device report, log what the stuck submission's kept lists bake in that changed since they were recorded (resources freed or placed over, slots written again); also BASICRHI_DX12_SUBMIT_LOG=1k" },
			{ .name = "BASICRHI_LIST_LIFETIME", .key = "org.list_lifetime", .type = Int, .defaultValue = "0", .description = "1: log a command list submitted again, or its allocator reset, before its last submission completed (D3D12, and ORG inline late lists); 2: also end the process" },
			{ .name = "BASICRHI_MEMORY_DUMP" },
			{ .name = "BASICRHI_PAD_LISTS" },
			{ .name = "BASICRHI_RELEASE_COMMAND_MEMORY" },
			{ .name = "BASICRHI_SPLIT_SUBMITS" },
			{ .name = "BASICRHI_UNBOUND_HEAPS_CHECK", .key = "org.unbound_heaps_check", .type = Int, .defaultValue = "0", .description = "1: Vulkan descriptor-buffer model: log a draw or dispatch on a list with no descriptor heaps set since it began, an ExecuteCommands or generated commands (the first 16, with the pass)" },
			{ .name = "BASICRHI_VK_BINDING" },
			{ .name = "BASICRHI_VK_CRASH_MARKERS" },
			{ .name = "BASICRHI_VK_DUMP_ISA" },
			{ .name = "BASICRHI_VK_DUMP_LOWERED" },
			{ .name = "BASICRHI_VK_LIMITS" },
			{ .name = "BASICRHI_VK_MAX_DESCRIPTORS" },
			{ .name = "BASICRHI_VK_MODULE_IDENTIFIERS", .description = "0: no module identifier store; where the pipeline binary store is off, every run lowers its pipelines' modules again" },
			{ .name = "BASICRHI_VK_PIPELINE_BINARY", .description = "0: no pipeline binary store; the lowered binding models lower and compile every pipeline each run, through the pipeline cache. 1: the store on NVIDIA, where it is off by default (2 MiB of process memory per pipeline)" },
			{ .name = "BASICRHI_VK_PIPELINE_CACHE_MAX_MB", .description = "Megabytes the Vulkan pipeline cache file may reach before a start skips reading it and rewrites it with that session's pipelines (default 1024; 0: no cap)" },
			{ .name = "BASICRHI_VK_PIPELINE_ROBUSTNESS", .description = "core (default): the render graph's pipelines get core robustBufferAccess for buffers and none for images, as native Vulkan; off: none; device: the device's robustness (DXVK's robustness2 in guest)" },
			{ .name = "BASICRHI_VK_SPARE_COPY_QUEUE", .description = "1: native Vulkan keeps the transfer family's queue 0 for ORG's uploader and folds the graph's copies into the graphics queue on any device, as it does where that family has one queue (the RX 9070 XT)" },
			{ .name = "BASICRHI_VK_VALIDATE_LOWERING" },
			{ .name = "BASICRHI_VK_VIEW_REF_POISON", .description = "1: a released buffer view ref pair covers an unbound address range that names it, so a stale ref faults there and the fault report names the pair" },
			{ .name = "CS_AB_PROBE" },
			{ .name = "CS_AMD_GPU_CAPTURE", .type = Enum, .defaultValue = "off", .choices = "off|profile|memory|crash", .kind = Diagnostic, .description = "the AMD GPU capture's mode, over the menu's choice: Radeon Developer Panel's tool started at load for an RGP profile, RMV memory trace or RGD crash dump that the diagnostic capture adds to its zip (Diagnostics/Capture/RadeonPanel.h)" },
			{ .name = "CS_D3D12_SOURCE_DUMP" },
			{ .name = "CS_DCLF", .key = "dclf.enabled", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "0: DCLF does not install" },
			{ .name = "CS_DCLF_ATTACH_TIMES", .key = "dclf.attach_times", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: attach-times.csv, hook-times.csv and hook-steps.csv in the run folder at exit: the attach hook's time for every attach in the world with its root, source and the hooks of the world update after it, every SceneWriterFramework handler's calls and time, and the main thread's by scene step (Core/Engine/Capture/AttachTimes.h)" },
			{ .name = "CS_DCLF_CAPTURE", .kind = Diagnostic, .description = "<dir>: D3D12 native only. Records every view, sampler and pipeline; the cs-test command dclf:capture then dumps one frame of DCLF's Z-prepass and main opaque passes into <dir>/capture-<frame>/ for pascal-fetch-bench replay" },
			{ .name = "CS_DCLF_COLD_REFRACTION_MS", .key = "dclf.cold_refraction_ms", .type = Int, .defaultValue = "0", .kind = Test, .description = "<ms>: the startup step skips Lighting keys with refraction raster flags, and their builds start this long after play asks for them, so a refraction toggle meets a cold key" },
			{ .name = "CS_DCLF_COVERAGE_STRICT", .key = "dclf.coverage_strict", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: graph modes: every engine object DCLF does not draw is a tap error (Core/Render/Dropped.h), and at every 120th category capture the world scene node is walked, and each visible geometry that no category, entry or family claim takes is named (Core/Scene/FrameView/CoverageCheck.cpp). Not for timing" },
			{ .name = "CS_DCLF_CPU_BATCH", .kind = Feature, .description = "the CPU pipeline's batch lanes (default 4096, rounded up to a multiple of 8; the live setting's seed: dclf:cpu-batch, the menu)" },
			{ .name = "CS_DCLF_CPU_RECORD", .kind = Feature, .description = "indirect|serial (default indirect on every vendor): the CPU pipeline's per-frame views as indirect draws the cull jobs write, or direct draws DXVK's CS thread records (live toggle's seed)" },
			{ .name = "CS_DCLF_CULL", .key = "dclf.cull", .type = Enum, .defaultValue = "occlusion", .choices = "off|frustum|occlusion", .kind = Feature, .description = "off|frustum|occlusion (default): GPU culling, the live toggle's seed" },
			{ .name = "CS_DCLF_FV_PREWARM", .key = "dclf.fv_prewarm", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: a new size of the frame values scatter staging makes its chunks when the render thread first asks for them. 1 (default): past three quarters of a size, the next size's chunks are made ahead on a background worker (FrameValues::ReserveStaging, org::FrameArena::Prewarm)" },
			{ .name = "CS_DCLF_FV_STAGING", .key = "dclf.fv_staging", .type = Enum, .defaultValue = "vram", .choices = "vram|host", .kind = Feature, .description = "where each upload's frame values scatter staging lives (FrameValues::ReserveStaging, sized from the recent uploads; the shared overflow region is always in host memory): vram (default): the frame arena's memory, device-local host-visible where the device has it, which the scatter reads at video memory speed; host: host memory, read over the bus (about 3x the scatter's GPU time on an RTX 5080), no video memory" },
			{ .name = "CS_DCLF_INDEX_LANE", .key = "dclf.index_lane", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "holds each step's table back by this many milliseconds, to show what a late one does: the frame values' sampling job waits for it on its chain (Core/Gpu/ScenePublish.cpp). 0: off" },
			{ .name = "CS_DCLF_LIFETIME_CHECK", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: freed engine objects' addresses remembered (NiRefObject::DeleteThis patched), so the pointers Engine::Lifetime refuses (off-chain fade nodes, stale skins) are reported as freed or alive, with examples" },
			{ .name = "CS_DCLF_LOADED_CAPTURE", .key = "dclf.loaded_capture", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "1: a reference's 3D is captured on the loader thread that finished it, and its attach uses that capture, reading again only the root and the shared records written since (Core/Engine/Capture/LoadedCapture.h). 0: every attach captures its subtree on its own thread. dclf:loaded-capture switches it during play" },
			{ .name = "CS_DCLF_LOADED_CHECK", .key = "dclf.loaded_check", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "1: each reference's 3D is captured when its loader thread finishes it, and compared field by field with the capture its attach takes: records, material bytes and views, bounds, shading inputs, portal gates and owners (Core/Engine/Capture/LoadedCheck.h). Each difference is named by the write hook that covers it. One below the root with no hook is an error, fatal with CS_DCLF_MIRROR_STRICT. A capture that an attach used is compared too. The report at exit has the counts. 2: also edits one field of each kind with no hook told, to show that the check names it. Not for timing" },
			{ .name = "CS_DCLF_MESH_DAMAGE", .key = "dclf.mesh_damage", .type = Enum, .defaultValue = "off", .choices = "off|index|vertex", .kind = Test, .description = "index|vertex: a capture first damages the object LOD mesh that covers the most pixels, its range in the index pool or its vertices in the geometry pool, to show that the capture's mesh check finds it (Diagnostics/MeshCapture)" },
			{ .name = "CS_DCLF_MIRROR_STRICT", .key = "dclf.mirror_strict", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: a value the scene mirror should hold but does not (a write hook coverage gap) stops the game instead of being counted. No cs-test config sets it: give --set dclf.mirror_strict=true" },
			{ .name = "CS_DCLF_PARITY", .key = "dclf.parity", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: set parity (the frame's claims against the set, and the visibility words read back after the colour epoch against the CPU's decisions), the kept stores against a rebuild every 60 frames, and the scene mirror against the live objects every frame" },
			{ .name = "CS_DCLF_PASS_STATS", .key = "dclf.pass_stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: per-pass counts in the report" },
			{ .name = "CS_DCLF_PIPELINE", .kind = Feature, .description = "auto (default: exteriors GPU-driven, interiors CPU-driven)|gpu|cpu: the draws culled and recorded on the GPU, or culled on the CPU and recorded as direct draws into DXVK's command buffer; gpu and cpu hold for both kinds of cell (live toggle's seed)" },
			{ .name = "CS_DCLF_PIPELINE_PRECOMPILE", .key = "dclf.pipeline_precompile", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: no startup pipeline step; each DCLF pipeline builds when first drawn (the pipeline manifest is still read and saved)" },
			{ .name = "CS_DCLF_PLAIN_SNOW_SPARKLE", .key = "dclf.plain_snow_sparkle", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "0: a snow layer whose material is the plain class draws without sparkle instead of the Snow class's default (live toggle's seed)" },
			{ .name = "CS_DCLF_PLAYER_PARITY", .key = "dclf.player_parity", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: the compatibility monitor starts on (the menu switches it live): engine state other plugins change with no hook DCLF sees, by reference and plugin" },
			{ .name = "CS_DCLF_PROFILE", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: scene-phase timings in the report" },
			{ .name = "CS_DCLF_PROGRAM_MANIFEST", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the engine draw families queue none of the program manifest's keys at setup, so each program builds at its first draw, as on a cold shader store's first run (the manifest is still read and saved)" },
			{ .name = "CS_DCLF_PUBLISH_TIMES", .key = "dclf.publish_times", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: publish-times.csv in the run folder at exit, a row a step: the writers' own part of each write hook apart from the scene lane's reads, the parts of the seal and the waits for the writers' locks; the waits' percentiles in the log (Simulation/PublicationTimes.h)" },
			{ .name = "CS_DCLF_RELEASE_GUARD", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the engine objects' last releases on DCLF's threads (the scene lane, the pool) counted and named by class (NiRefObject::DeleteThis patched)" },
			{ .name = "CS_DCLF_SHADER_DEBUG", .kind = Diagnostic, .description = "default on (off in the release profile, 1 turns it on): SPIR-V with debug info, and the HLSL sources copied beside the log; 0: without" },
			{ .name = "CS_DCLF_SHADER_SOURCE_DIR", .kind = Diagnostic, .description = "where CS_DCLF_SHADER_DEBUG copies the HLSL sources" },
			{ .name = "CS_DCLF_SHADOW_SKIN_AUDIT", .key = "dclf.shadow_skin_audit", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every shadow epoch checks each skinned caster's input against the key slot table its latch holds, and logs one whose slot is drawn unskinned, lies past the table, or names another vertex layout or geometry ([DCLF] shadow skin audit)" },
			{ .name = "CS_DCLF_SHADOW_TRACE", .key = "dclf.shadow_trace", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: native: the sun trace for the whole session, as a DCLF capture runs it for its window. CommunityShaders-ShadowTrace.csv beside the log holds the cascades' fitted camera against the drawn one, each cascade's map draw against the mask's transform and whether the drawn view lies inside each map; every five seconds three shots of the shadow mask go to the ShadowTrace folder (both cascades' maps, and a flattened caster's object slot; the lighting is wrong while they are taken)" },
			{ .name = "CS_DCLF_SHRINK", .kind = Feature, .description = "when the growable scene buffers give memory back (one policy for all, PooledBackings::Shrink): default once a buffer was asked at most a quarter of its capacity for 5 s; off: grow-only; eager: at the first such ask (stress and parity runs)" },
			{ .name = "CS_DCLF_SITE_STATS", .type = Bool },
			{ .name = "CS_DCLF_STAGE_DUMP", .kind = Diagnostic, .description = "<dir>: every DCLF stage request's compile inputs, the Lighting programs' descriptor pairs and the pulled rewrite's options, as JSON lines in <dir>/stages.jsonl, for tools/shader-compare" },
			{ .name = "CS_DCLF_STATS", .key = "dclf.stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the periodic report" },
			{ .name = "CS_DCLF_TABLE_START", .kind = Diagnostic, .description = "small: the growable GPU tables start with a few rows, so that growth runs early and often" },
			{ .name = "CS_DCLF_TREE_CHECK", .key = "dclf.tree_check", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "n: at every n-th cut the scene tree (Core/Gpu/SceneTree.h), the scene graph as the composer's lane keeps it from the engine hooks' messages, and the places its geometries sort at are compared with a plain copy that gets the same messages one after the other (Core/Gpu/SceneTreeCheck.h), and each difference is logged as an error. Not for timing. 0: off" },
			{ .name = "CS_DCLF_VALUE_CHECK", .key = "dclf.value_check", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "n: at every n-th seal the main thread reads everything in the world again, and the composer's lane compares it with what the write hooks told it, each value that changed with no hook logged as an error (Core/Gpu/SceneValueLane.h). Not for timing. 0: off" },
			{ .name = "CS_DCLF_WATER_STAGE", .key = "dclf.water_stage", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "1 (default): the deferred+water stage's water passes draw DCLF's claimed water (under water the surface in the sun stage), and the frame has no water mask or water surface epoch and no water, post-water or sun water stage. 0: DCLF's water.mask and water.surface epochs draw it in a GPU-driven frame, splitting the stages around them" },
			{ .name = "CS_DISABLE_FEATURES", .key = "cs.disable_features", .description = "comma-separated feature short names disabled at boot (write [features] instead)" },
			{ .name = "CS_ENABLE_FEATURES" },
			{ .name = "CS_ENGINE_JOBS", .key = "cs.engine_jobs", .type = Bool, .defaultValue = "1", .kind = Test, .description = "0: Skyrim's JobThreads run its job lists instead of CS's scheduler (Scheduling/EngineJobs.h), to tell a fault of the takeover from the engine's own; needs CS_SIM_LANE=off" },
			{ .name = "CS_ENGINE_TEXTURE_POOL", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: native engine textures with contents are placed only up to 2 MB, on Vulkan only, in the allocator's shared blocks, instead of up to 16 MB on both backends in ORG's EngineTextures pool" },
			{ .name = "CS_ENGINE_ZONES", .type = Bool, .kind = Diagnostic, .description = "1: the engine-render detector's call sites without its log (EngineZones.h): Tracy zones around the engine's render function calls in Tracy builds (AE 1.6.1170; SE 1.5.97 for sites with an SE match)" },
			{ .name = "CS_FEATURE_GPU_ZONES", .type = Bool, .kind = Diagnostic, .description = "1: Tracy GPU zones on CS's D3D11 work and each feature's frame callbacks (a D3D11 query pair each, Tracy builds)" },
			{ .name = "CS_FORCE_FSR_FG" },
			{ .name = "CS_FOREIGN_DRAWS", .key = "cs.foreign_draws", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "0: other plugins' draws on the engine's context (ImGui menus) are dropped in guest mode instead of composited over the frame at the present (RenderGraph/Engine/Tripwire/ForeignDraws.h)" },
			{ .name = "CS_FRAME_LATENCY" },
			{ .name = "CS_FREE_SLICE", .key = "cs.free_slice", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: native's driver memory frees run where the memory is released (the deleter thread, list resets) instead of waiting in BasicRHI's queue for the render thread's waits (RenderGraph/Engine/Native/FreeSlice.h)" },
			{ .name = "CS_FREE_SLICE_FORCE_PRESENTS", .type = Int, .defaultValue = "60", .kind = Diagnostic, .description = "<presents>: a queued driver free this many presents old makes the next free slice free the oldest entry even when it does not fit the slice's budget" },
			{ .name = "CS_FREE_SLICE_INACTIVE", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the deactivated game's 50 ms render pace frees no queued driver memory (FreeSlice::Window::Inactive)" },
			{ .name = "CS_FREE_SLICE_MIN_MS", .defaultValue = "0.25", .kind = Diagnostic, .description = "<ms>: the free slice's budget when the render thread has no wait to free in (Floor); only frees estimated to fit it run" },
			{ .name = "CS_FREE_SLICE_PRESENT_WAIT", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the render thread frees no queued driver memory while it waits for the previous present (FreeSlice::Window::PresentWait), only in the frame latency wait and the limiter's sleep" },
			{ .name = "CS_FREE_SLICE_REFLEX", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the render thread frees no queued driver memory before Reflex's sleep (FreeSlice::Window::Reflex)" },
			{ .name = "CS_FXC_REQUEST_DUMP", .key = "cs.fxc_request_dump", .description = "<folder>: one line per FXC request in fxc-requests.jsonl there, to repeat the build outside the game" },
			{ .name = "CS_GPA", .key = "cs.gpa", .type = Bool, .description = "1: GPUPerfAPI loads at startup (it must exist before the device)" },
			{ .name = "CS_GPA_DIR" },
			{ .name = "CS_GPU_COUNTERS_RANGES", .key = "cs.gpu_counters_ranges", .description = "a headless run's hardware counter capture, queued once the counter backend is ready" },
			{ .name = "CS_GPU_COUNTERS_SAMPLES", .key = "cs.gpu_counters_samples", .type = Int, .description = "that capture's samples (default 3)" },
			{ .name = "CS_GPU_COUNTERS_START_FRAME", .key = "cs.gpu_counters_start_frame", .type = Int, .description = "the frame that capture starts at" },
			{ .name = "CS_GPU_EVENT_STATS" },
			{ .name = "CS_GPU_EVENT_TIMERS", .key = "cs.gpu_event_timers", .type = Int, .description = "<frames>: the GPU event timers on, their counts logged every that many frames" },
			{ .name = "CS_GPU_LOAD" },
			{ .name = "CS_GPU_OP_PROBE" },
			{ .name = "CS_GPU_TIMERS" },
			{ .name = "CS_GRASS_CACHE_READ", .key = "cs.grass_cache_read", .kind = Test, .description = "0: the engine reads a cached grass group into its fixed 256 KB buffer again, which a larger group overruns into the game's heap (Grass Cache Read Fix off)" },
			{ .name = "CS_GRASS_COLLISION_STATS", .type = Bool },
			{ .name = "CS_HANG_WATCHDOG", .key = "cs.hang_watchdog", .type = Int, .description = "seconds without progress before the hang watchdog writes its report (default 15)" },
			{ .name = "CS_HAVOK_PROBES", .key = "cs.havok_probes", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the Havok split's probes (the world lock's users, keyframed drives, setters, callbacks)" },
			{ .name = "CS_HAVOK_TIMING", .key = "cs.havok_timing", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the ragdoll loop's timings in the [Physics] segment tables, for baselines" },
			{ .name = "CS_HAVOK_WATCH", .key = "cs.havok_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: with S0's probes, data breakpoints on the player's controller phantom, a player body, an NPC body and the Havok step time, re-armed every 5 s; hits counted by thread and world lock (not with CS_SIM_LANE_WATCH)" },
			{ .name = "CS_LAND_QUAD_BUILD", .key = "cs.land_quad_build", .kind = Test, .description = "0: the engine builds each land quadrant four times per land attach again (Land Quad Build Fix off)" },
			{ .name = "CS_MIRROR_OBSERVE_LIVE", .key = "cs.mirror_observe_live", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the frame audits run. They read engine memory outside the write hooks to compare with the records, racing the writers, so it can crash on a freed object; a developer's tool only (docs/development/engine-mirror.md)" },
			{ .name = "CS_MOTION_INTERP", .key = "cs.motion_interp", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "Overrides the Motion Interpolation setting (Advanced, Simulation Lane) when set: 0 draws every source at its newest sample, 1 blends the camera, bodies, lights, grass bodies and texture transforms to presentation time (Snapshot/PresentationClock.h). Unset: the setting decides (on by default). Native only" },
			{ .name = "CS_NATIVE_D3D11" },
			{ .name = "CS_NATIVE_INACTIVE_PACE", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: native's render thread keeps rendering at full rate while the game is deactivated (Main::SetActive(false)) instead of once every 50 ms, as the engine's loop passes" },
			{ .name = "CS_NATIVE_MOVE_END_WAIT", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: a frame-rate limiter another plugin runs inside Renderer::End (SSE Display Tweaks) holds native's recorded frames there, instead of the render thread sleeping that long before the next frame" },
			{ .name = "CS_NATIVE_UPLOAD_SEGMENTS", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: each native texture's initial data is staged in an upload buffer of its own (power-of-two sizes, idle ones kept up to 64 MB) instead of a range of a 64 MB upload segment" },
			{ .name = "CS_NVPERF_BASELINE" },
			{ .name = "CS_NVPERF_HALF_WIDTH" },
			{ .name = "CS_NVPERF_LABEL" },
			{ .name = "CS_NVPERF_MAX_REPEATS" },
			{ .name = "CS_NVPERF_MAX_SAMPLES" },
			{ .name = "CS_NVPERF_MIN_SAMPLES" },
			{ .name = "CS_NVPERF_REPEATS" },
			{ .name = "CS_NVPERF_SAMPLES", .type = Int },
			{ .name = "CS_NVPERF_START_FRAME", .type = Int },
			{ .name = "CS_NVPERF_TEMPLATE" },
			{ .name = "CS_ORG", .key = "org.enabled", .type = Bool, .defaultValue = "1", .description = "0: the render graph is off; features: only its interop device features, without the graph" },
			{ .name = "CS_ORG_ALIAS_LOG", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_ASYNC_COMPUTE", .key = "org.async_compute", .type = Bool, .kind = Feature, .description = "1|0: passes that ask for the compute queue run there, or on the graphics queue. Unset: the graphics queue on AMD, where the split submissions cost more than the overlap gains" },
			{ .name = "CS_ORG_AUTO_ALIAS", .key = "org.auto_alias", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the render graph places every transient in its own memory (no automatic aliasing; manual pools still alias)" },
			{ .name = "CS_ORG_BINK_SHOT", .key = "org.bink_shot" },
			{ .name = "CS_ORG_BUFFER_CENSUS", .key = "org.buffer_census", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: graph modes log which threads run the engine's buffer creators and releases, and which releases drop the last reference of a shape whose buffers ORG owns, every 600 frames" },
			{ .name = "CS_ORG_D3D12_SDK" },
			{ .name = "CS_ORG_D3D12_SDK_PATH" },
			{ .name = "CS_ORG_DEFRAG", .key = "org.defrag", .type = Bool, .description = "native: 1 always compacts ORG's shared blocks, moving read-only textures (org::relocation::Mover), 0 never; unset, while video memory use is over the target" },
			{ .name = "CS_ORG_DEVICE_GENERATED", .key = "org.device_generated", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0 (lab only): no device-generated commands; native Vulkan leaves VK_EXT_device_generated_commands off and DCLF draws colour with plain indirect draws, so the validation layer's GPU-assisted validation can run" },
			{ .name = "CS_ORG_ENGINE_CENSUS_TAP", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: in graph mode a game draw outside the engine's draw functions is logged, not a tap error" },
			{ .name = "CS_ORG_ENGINE_CONSTANTS_LOG_FRAMES", .type = Int },
			{ .name = "CS_ORG_ENGINE_DRAW_TAP", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: in graph mode an engine draw that no port takes (it is dropped) is a tap error, not a log line" },
			{ .name = "CS_ORG_FOG_DEBUG" },
			{ .name = "CS_ORG_GEOMETRY_MOVES", .key = "org.geometry_moves", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "native modes: the engine's static geometry moves all the time, needed or not, to test who keeps its place. With org.relocation_poison a reader of the old place reads the pattern" },
			{ .name = "CS_ORG_GRAPH_RESOURCES_FRAME" },
			{ .name = "CS_ORG_HOLD_SUBMITS", .key = "org.hold_submits", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the submission thread hands each group of epochs to the queue at once, also while the GPU has work ahead of it. Unset: it keeps them back meanwhile and submits them together (native mode)" },
			{ .name = "CS_ORG_LATE_RECORD", .key = "org.late_record", .type = Enum, .defaultValue = "worker", .choices = "inline|worker-join|worker", .kind = Diagnostic, .description = "native mode: where inline late batches whose passes opt in (DCLF's CPU-pipeline sites, and with org.late_record_anchors the anchor families and late anchor passes) are recorded. inline: on the render thread after the commit; worker-join: on a late recording worker while the render thread waits (finds code bound to the render thread); worker (default): on a worker while the render thread goes on, the submission thread waiting for it" },
			{ .name = "CS_ORG_LATE_RECORD_ANCHORS", .key = "org.late_record_anchors", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "native mode, with org.late_record worker or worker-join. 1 (default): every late pass may be recorded on a late recording worker: the anchor families (sky, water, precipitation, shadow mask, blood splatter), the late anchor passes (fullscreen, dispatch, copy and depth copy steps, deferred clears and ranges, skeleton clears, terrain blending, grass collision, terrain shadows, dynamic cubemaps), the deferred composite, Scaleform displays, menu scenes, Bink, the upscaler's evaluate and frame generation inputs, screenshots and capture taps. 0: they record on the thread that committed their run, and their batches stay there" },
			{ .name = "CS_ORG_LATE_RECORD_FRAME_JOIN", .key = "org.late_record_frame_join", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "native mode, with org.late_record worker: 1 waits at each frame's start for the last frame's late recordings (the render thread records the queued ones). 0 (default): a job owns its ticket and reads only its run, so it may finish while the next frame starts" },
			{ .name = "CS_ORG_LATE_RECORD_STRICT", .key = "org.late_record_strict", .type = Bool, .kind = Diagnostic, .description = "native mode, with org.late_record worker and org.late_record_anchors on: an inline late batch recorded on the render thread (a pass that does not opt in to workers) or at its submission is fatal. Default: on wherever org.mismatch_fatal is (every build but the Release profile); 0 only counts and logs it (ORG.LateRecord.Fallbacks)" },
			{ .name = "CS_ORG_LATE_RECORD_WORKERS", .key = "org.late_record_workers", .type = Int, .description = "with org.late_record worker or worker-join: how many late recording workers may record at once (default 2 on a CPU with 8 or more hardware threads, else 1)" },
			{ .name = "CS_ORG_LEVEL_ORDER", .key = "org.level_order", .type = Bool, .defaultValue = "1", .description = "0: every graph runs its passes in authored order. Unset: by how many others they have to wait for, so that independent ones share their waits and overlap on the GPU" },
			{ .name = "CS_ORG_MISMATCH_FATAL", .key = "org.mismatch_fatal", .description = "0: a frame anchor mismatch is not fatal (it is in every build but the Release profile)" },
			{ .name = "CS_ORG_MOVE_LOAD", .key = "org.move_load", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "<n>: a load for measuring what moves cost: n 256 KB textures move at each relocation commit, and the relocation mover drains blocks all the time" },
			{ .name = "CS_ORG_NATIVE", .key = "org.native", .type = Bool, .defaultValue = "0", .description = "true: native mode, no DXVK; BasicRHI's device and ORG present (render-graph.md, \"Native mode\")" },
			{ .name = "CS_ORG_NATIVE_BACKEND", .key = "org.backend", .type = Enum, .defaultValue = "vulkan", .choices = "vulkan|d3d12", .description = "native mode's backend; d3d12 needs org.native" },
			{ .name = "CS_ORG_NATIVE_DEBUG_LABELS", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: native mode: debug labels and object names without the validation layer, for profilers (RGP, Nsight); on D3D12 also AMD's marker extension; the AMD GPU capture's profile mode sets it" },
			{ .name = "CS_ORG_NATIVE_SYNC_PRESENT", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: native: each present waits for the GPU to go idle, which tells a cross-frame memory reuse race from a GPU ordering bug" },
			{ .name = "CS_ORG_NATIVE_VALIDATION", .key = "org.validation", .type = Bool, .defaultValue = "0", .description = "true: BasicRHI's API validation in native mode (Vulkan layers or the D3D12 debug layer)" },
			{ .name = "CS_ORG_PASS_STATISTICS", .type = Bool, .defaultValue = "1", .description = "0: the render graph records no pass timestamps and reads none back (the performance overlay's pass graph has no GPU times)" },
			{ .name = "CS_ORG_PIPELINE_CACHE", .key = "org.pipeline_cache", .type = Bool, .defaultValue = "1", .description = "false: no on-disk pipeline cache (Data/ShaderCache/v3/pipelines-*.bin); every pipeline is built again each run" },
			{ .name = "CS_ORG_PRESENT_COPY_SKIP", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1 (development builds): the present keeps its barriers and skips its copy to the swap chain, for timing; the screen shows garbage" },
			{ .name = "CS_ORG_RAW_ACCESS_CHECK", .key = "org.raw_access_check", .type = Bool, .defaultValue = "0", .description = "native: log and count work on graph-tracked images that skips the graph's state tracking ([ORG raw access] lines)" },
			{ .name = "CS_ORG_RECORDING_TIMESTAMPS", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_SHARED_CONSTANTS_CHECK", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_SHOT_PHYSSKY" },
			{ .name = "CS_ORG_SHOT_TARGET" },
			{ .name = "CS_ORG_SHUFFLE_PASSES", .key = "org.shuffle_passes", .kind = Diagnostic, .description = "a number: every graph runs the passes that nothing orders in an order shuffled by this seed, to find passes that use something they do not declare. An image that changes with the seed names one. Unset or 0: off" },
			{ .name = "CS_ORG_SSS_KEEP_APART" },
			{ .name = "CS_ORG_TAP_ERROR_TEST" },
			{ .name = "CS_ORG_TRIPWIRE_LOG", .key = "org.tripwire_log", .type = Bool, .defaultValue = "0", .description = "1: Tripwire logs every call site with its count" },
			{ .name = "CS_ORG_TRIPWIRE_LOG_INTERVAL", .key = "org.tripwire_log_interval", .type = Int, .description = "seconds between Tripwire's call site reports (default 60)" },
			{ .name = "CS_ORG_TRIPWIRE_SELFTEST", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_TRIPWIRE_WATCH_ALL", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_VK_RESOURCE_HEAP", .key = "org.vk_resource_heap", .type = Int, .defaultValue = "0", .description = "<n>: native Vulkan: the shader-visible resource heap holds at most n descriptors (at least 65535), as on Intel Arc under Mesa" },
			{ .name = "CS_ORG_VRAM_SOURCE", .key = "org.vram_source", .description = "org: ORG's allocator counts beside DXVK's memory, for the VRAM heaps and texture streaming's budget" },
			{ .name = "CS_ORG_WINDOW_MOVES", .key = "org.window_moves", .type = Bool, .defaultValue = "1", .description = "graph modes (0 turns it off): the relocation mover empties the texture streaming pool's sparse blocks, copying each shown window to a block that stays on the GPU (org::relocation::Mover)" },
			{ .name = "CS_PAGE_HEAP_READS", .key = "cs.page_heap_reads", .kind = Test, .description = "log: a read of freed or past-the-end heap memory outside this DLL is logged and let through, so a run under Windows page heap goes on (PageHeapReads.h)" },
			{ .name = "CS_PASS_ROUNDS", .type = Int },
			{ .name = "CS_PASS_SAMPLE", .type = Bool },
			{ .name = "CS_PASS_SKIP" },
			{ .name = "CS_POSE_WATCH", .key = "cs.pose_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1, with the stall probe on: every second the log gives the game updates and how many changed the player's and a nearby NPC's animated pose (three bones' local transforms, and their world transforms relative to the actor's 3D root), at the capture and at Main::Update's return, with the longest time without a change (PoseWatch.h)" },
			{ .name = "CS_PROFILER_LOG" },
			{ .name = "CS_REFERENCES_MAP_LOCK", .key = "cs.references_map_lock", .kind = Test, .description = "0: the save system's references maps are read and changed without a lock again, so the cell loader can crash in a moved references lookup (References Map Lock Fix off)" },
			{ .name = "CS_REFLEX_REPORT", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every five seconds, the driver's Reflex frame report (GPU busy time and frame period, simulation and submit to GPU end) in the log's [Reflex] lines" },
			{ .name = "CS_RENDERDOC_CAPTURE_DIR", .kind = Test, .description = "a folder for RenderDoc's captures instead of the game's CommunityShaders/Captures, which lab slots clean after a run" },
			{ .name = "CS_RENDERDOC_DLL" },
			{ .name = "CS_RENDERDOC_REF_ALL" },
			{ .name = "CS_RHI_CENSUS" },
			{ .name = "CS_SCHED_STATS", .key = "cs.sched_stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every 10 s the log gives how long enqueues into the scheduler's arenas from threads outside them took (p50, p99, max); how busy the workers and host threads were; how often work waited while a thread that could take it idled (the timer thread samples it every millisecond); and each job class's runs, run and wait times and runners started" },
			{ .name = "CS_SHADER_DXC", .key = "cs.shader_dxc", .description = "a regular expression on <path>:<target>:<descriptor>: the shaders that build with DXC; empty: every shader with FXC" },
			{ .name = "CS_SIM_LANE", .key = "cs.sim_lane", .type = Enum, .choices = "off|decoupled", .kind = Test, .description = "off|decoupled: overrides the Simulation Lane setting (Simulation/Step.h). off: the engine's own order, one step in every update, and none of the lane's hooks; unset keeps the setting (decoupled by default)" },
			{ .name = "CS_SIM_LANE_PROBE", .key = "cs.sim_lane_probe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the simulation lane counts hit events (on the player, on others, by the player, by projectiles) for its exit report" },
			{ .name = "CS_SIM_LANE_RATE", .key = "cs.sim_lane_rate", .type = Int, .kind = Test, .description = "the simulation lane's rate in Hz (20-240), overriding the setting" },
			{ .name = "CS_SIM_LANE_WATCH", .key = "cs.sim_lane_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: data breakpoints on the frame-delta globals (and the Havok world's frame delta) count which threads read them while a lane step's jobs run beside or before the main thread's wait, for the exit report" },
			{ .name = "CS_SIM_LIST_WATCH", .key = "cs.sim_list_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1, AE: data breakpoints on the timed-list sizes (LOADED_REF_DATA's first array) of 4 actors near the player, on every thread; each write counted by stack, thread kind, tail state and whether another thread was inside the animation job's list update (AE 20122) for the actor" },
			{ .name = "CS_SL_VERBOSE" },
			{ .name = "CS_SNAPSHOT_CADENCE", .key = "snapshot.cadence", .kind = Test, .description = "repeat:N|drop:N (N 2-16), native only: the cadence test mode. repeat:N: the render thread keeps each routed snapshot until it rendered it N times, then takes the newest publish; an unrouted update runs Main::DrawFrame N times. drop:N: one update in N renders; the game thread publishes one routed update in N (the others' events go to the next one) and runs Main::DrawFrame for one unrouted update in N" },
			{ .name = "CS_SNAPSHOT_DETECT", .key = "cs.snapshot_detect", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the snapshot detectors' tables in the log, at each load and at exit: live engine reads by site, feature and category (Snapshot/EngineReads.h), and engine render calls by site and frame kind (EngineZones.h)" },
			{ .name = "CS_STALL_PROBE", .key = "cs.stall_probe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the stall probe (StallProbe.h): each game update's parts (engine call sites in Main::Update, the grid update and its per-cell parts, and each serving-thread frame job, AE 1.6.1170 only; CS's capture, game frame, cap wait and main tick, with its steps of 4 ms or more) and each Present with the native render half's parts are timed, long update gaps and CS steps of 8 ms or more are logged, and stall-updates.csv and stall-renders.csv go to the run folder at exit (tools/cs-test/stall.py)" },
			{ .name = "CS_STREAMLINE_DLSS", .type = Bool },
			{ .name = "CS_STREAMLINE_REFLEX", .description = "0: Streamline does not load Reflex, PCL or DLSS-G (for Nsight captures)" },
			{ .name = "CS_SUBMIT_TRACE", .kind = Diagnostic, .description = "<file>: BasicRHI's submission trace, with each submission's GPU begin and end, written to the file at every native present (RenderGraph/SubmitTraceFile.h)" },
			{ .name = "CS_TEST_CHAIN_HOOK", .key = "cs.test_chain_hook", .type = Bool, .defaultValue = "0", .kind = Test, .description = "1: test hooks written before CS's own, which must call through or skip them: Main::Update's stage reset and temp effects calls (simulation lane), the fade update call, BSBatchRenderer::RegisterPass's slot, BSFadeNode::OnVisible's entry (DCLF), Main::DrawFrame's RenderScene call (native), the JobThread init and Submit's dispatch calls (engine jobs); their call counts in the exit report (not in Release)" },
			{ .name = "CS_TEST_CRASH" },
			{ .name = "CS_TEST_HANG" },
			{ .name = "CS_TEST_LIST_SWITCHES", .description = "1: the game writes CommunityShaders-Switches.json (every switch) at kPostPostLoad and exits" },
			{ .name = "CS_TEST_PIN_COMPOSITE_SIZE", .type = Bool, .kind = Test, .description = "1: the deferred composite keeps the smallest size it ever had, the fault the capture's screen/ folder must name (not in Release)" },
			{ .name = "CS_TEST_UNFOCUSED", .type = Bool, .kind = Test, .description = "1: the game window counts as unfocused whatever has the foreground, as when the player tabbed out (the tabout config)" },
			{ .name = "CS_TEST_UPDATE_JITTER", .key = "cs.test_update_jitter", .type = String, .kind = Test, .description = "<min ms>,<max ms>[,<spike %>,<spike ms>]: each game update waits a random time in [min, max] after the update-rate cap's wait, or with the given chance the spike's time: uneven update intervals for presentation blend tests" },
			{ .name = "CS_TEX_CENSUS", .type = Bool },
			{ .name = "CS_UPROF_STRICT", .type = Bool, .kind = Diagnostic, .description = "1: CS_UPROF_WINDOW's resume and pause wait until uProf has acted on them (slow)" },
			{ .name = "CS_UPROF_WINDOW", .kind = Diagnostic, .description = "<zone>[,<zone>...]: AMD uProf samples only while one of these zones is open (BasicTelemetry scopes, UProfWindow::Scope); the collection must start paused. Not in Release" },
			{ .name = "CS_UPSCALE_UNFOCUSED", .type = Bool },
			{ .name = "CS_VK_CLIENT_PRIORITY", .kind = Diagnostic, .description = "<priority>: the residency priority of video memory other clients allocate (DLSS, DLSS-G, FidelityFX, Streamline); default 1, 0 leaves it alone and hooks nothing" },
			{ .name = "CS_VK_DRIVER_TRACE", .kind = Diagnostic, .description = "1: hooks the driver's memory calls and logs, every five seconds, the present rate and the device memory each module holds (walks the stack on every allocation)" },
			{ .name = "CS_VK_PRIORITY" },
			{ .name = "CS_VK_SPILL" },
			{ .name = "CS_VRAM_BUDGET_MIB", .key = "cs.vram_budget_mib", .type = Int, .defaultValue = "0", .kind = Test, .description = "<MiB>: the video memory target is a share of this budget where it is under the driver's, so a 1080p run reaches it" },
			{ .name = "CS_VRAM_DEBUG", .key = "cs.vram_debug", .type = Bool, .description = "1: the VRAM attribution's debug mode: creation call sites and ORG's allocation ledger" },
			{ .name = "CS_WRITER_OBSERVE", .key = "cs.writer_observe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every value writer publishes beside today's reads, and the sampling job compares each due mover's live row and bone world transforms with its newest publish; the log's [DCLF] writer publish lines count every mismatch by writer and name what mismatched (WriterPublish.h)" },
			{ .name = "DXVK_CONFIG" },
			{ .name = "DXVK_DEBUG", .key = "dxvk.debug", .description = "DXVK's debug options (hang: its hang markers; DRED on D3D12)" },
			{ .name = "DXVK_DEFER_TEXTURE_ALLOCATION" },
			{ .name = "DXVK_DEVICE_MEMORY_REPORT" },
			{ .name = "DXVK_FILTER_DEVICE_NAME", .key = "dxvk.filter_device_name", .description = "DXVK uses only the adapter whose name contains this" },
			{ .name = "DXVK_HDR" },
			{ .name = "DXVK_HUD" },
			{ .name = "DXVK_LOG_LEVEL" },
			{ .name = "DXVK_LOG_PATH" },
			{ .name = "DXVK_PIPELINE_STATS", .type = Bool, .description = "1: log each Vulkan graphics pipeline's driver statistics (registers, spills) as PipelineStats lines, under DCLF's pipeline names (pipelines.csv); the AMD GPU capture's profile modes set it" },
			{ .name = "DXVK_SHADER_DUMP_PATH" },
			{ .name = "DXVK_VIEW_TRACE" },
			{ .name = "ORG_BLOCK_REPORT", .key = "org.block_report", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "seconds between logs of what each block of ORG's video memory holds, what keeps it there, and which blocks more movable memory would free (0: none). The frame that logs takes milliseconds longer" },
			{ .name = "ORG_FRAME_PLACEMENT", .key = "org.frame_placement", .type = Bool, .defaultValue = "1", .description = "false: each graph packs its own transients, instead of ORG placing them across the whole frame" },
			{ .name = "ORG_FRAME_PLACEMENT_LOG", .key = "org.frame_placement_log", .type = Bool, .defaultValue = "0", .description = "true: log every frame-placement resource and slot" },
			{ .name = "ORG_GRAPH_REPLAY_OUTPUT" },
			{ .name = "ORG_INLINE_KEEP", .key = "org.inline_keep", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "native mode. 1 (default): an inline late batch keeps up to six recorded lists, keyed by its passes' skip answers and record keys, and submits a matching one again. 0: every inline late batch records again each run (the full recording cost, for measurement)" },
			{ .name = "ORG_INLINE_RECORD_TIMING", .key = "org.inline_record_timing", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "native mode: time each inline late batch recording and each of its passes' Record, and log the totals per batch every 600 recordings" },
			{ .name = "ORG_LATCH_OWNER_CHECK", .key = "org.latch_owner_check", .type = Int, .description = "1: log the first latch writes from a thread without the lease's write window; 2: log every distinct one with its stack; 3: also end the process. Default 1 in builds without NDEBUG, else 0" },
			{ .name = "ORG_LATCH_WRITE_CHECK", .key = "org.latch_write_check", .type = Int, .defaultValue = "0", .description = "1: log a host write into a stable run's latch or gate region while its last submission may still read it; 2: also end the process" },
			{ .name = "ORG_LIFETIME_CHECK", .key = "org.lifetime_check", .type = Bool, .defaultValue = "0", .description = "log each resource kept across frames (History or Persistent) that the frame writes before reading, so a Transient lifetime would do" },
			{ .name = "ORG_MEMCHECK", .key = "org.memcheck", .type = Enum, .defaultValue = "0", .choices = "0|guards|content", .kind = Diagnostic, .description = "native Vulkan, builds with CS_ORG_MEMCHECK: memory write validation. guards: pads after every allocation, checked once per frame, and each list's copies, clears and attachments checked against its passes; content: also, while armed, one GPU operation at a time and every device-local buffer hashed after each list (render-graph.md, \"Memory write validation\")" },
			{ .name = "ORG_MEMCHECK_DIR", .kind = Diagnostic, .description = "<dir>: where memcheck writes findings.jsonl and summary.json, instead of CommunityShaders-Memcheck\\<time> beside the log" },
			{ .name = "ORG_MEMCHECK_EXCLUDE", .key = "org.memcheck_exclude", .kind = Diagnostic, .description = "comma-separated resource name globs ('*', '?') that memcheck's content checks skip" },
			{ .name = "ORG_MEMCHECK_FRAMES", .key = "org.memcheck_frames", .kind = Diagnostic, .description = "<from>-<to>: memcheck's content checks run for those presents, counted from the first; the test command org.memcheck=<n> arms them too" },
			{ .name = "ORG_MEMCHECK_GUARD", .key = "org.memcheck_guard", .type = Int, .defaultValue = "4096", .kind = Diagnostic, .description = "bytes of pad memcheck keeps after every allocation in ORG's allocator blocks, rounded up to 256 (0: no pads)" },
			{ .name = "ORG_MEMCHECK_RESOURCES", .key = "org.memcheck_resources", .kind = Diagnostic, .description = "comma-separated resource name globs: memcheck's content checks look at these buffers only" },
			{ .name = "ORG_MEMCHECK_SELFTEST", .key = "org.memcheck_selftest", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "true: memcheck submits one pass that declares bytes 0-4096 of its own buffer and also writes bytes 8192-12288, and logs what it finds as \"[MEMCHECK] self-test found:\" lines, not errors" },
			{ .name = "ORG_MEMCHECK_STOP", .key = "org.memcheck_stop", .type = Enum, .defaultValue = "collect", .choices = "collect|first|break", .kind = Diagnostic, .description = "collect: memcheck logs findings and keeps going; first: the first error ends the game (fatal: memcheck: ...); break: as first, after breaking into an attached debugger" },
			{ .name = "ORG_MEMCHECK_STRICT", .key = "org.memcheck_strict", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "true: writes by command lists that declare nothing are memcheck errors, not warnings" },
			{ .name = "ORG_RELOCATION_OVERLAP_CHECK", .key = "org.relocation_overlap_check", .type = Bool, .defaultValue = "0", .description = "log every relocation batch admitted out of GPU order, taken without waiting for an earlier access on another queue, or raced by an uploader copy" },
			{ .name = "ORG_RELOCATION_POISON", .key = "org.relocation_poison", .type = Bool, .defaultValue = "0", .description = "fill the memory each relocation leaves with 0x7FC00000 when it is freed, and keep it 8 commits, so a late reader reads the pattern" },
			{ .name = "ORG_RELOCATION_STRESS", .key = "org.relocation_stress", .type = Int, .defaultValue = "0", .description = "<n>: ORG moves n ReadOnly graph backings at each relocation commit, to test the follow path" },
			{ .name = "ORG_RELOCATION_STRESS_FRAMES", .key = "org.relocation_stress_frames", .type = Int, .defaultValue = "0", .description = "<n>: the stress switch stops after n frames, so a run shows whether what its moves left behind is freed; 0: it never stops" },
			{ .name = "ORG_RELOCATION_STRESS_SEED", .key = "org.relocation_stress_seed", .type = Int, .description = "where the stress switch's turn through its candidates starts; logged at each run, so a run can be repeated" },
			{ .name = "SARP_D3D12_DRED" },
			{ .name = "SARP_D3D12_GPU_VALIDATION", .type = Bool },
			{ .name = "VK_INSTANCE_LAYERS" },
			{ .name = "VK_LAYER_PATH" },
			{ .name = "VK_LOADER_DEBUG" },
			{ .name = "VK_LOADER_LAYERS_DISABLE", .key = "vk.loader_layers_disable", .description = "the Vulkan loader leaves out these layers (comma-separated globs)" },
			{ .name = "VK_LOADER_LAYERS_ENABLE" },
		};

		static_assert([] {
			for (std::size_t i = 1; i < std::size(kSwitches); ++i)
				if (!(kSwitches[i - 1].name < kSwitches[i].name))
					return false;
			return true;
		}(), "kSwitches is in alphabetical order, each name once");
		static_assert([] {
			for (const auto& row : kSwitches)
				if ((row.type == Type::Enum) != !row.choices.empty())
					return false;
			return true;
		}(), "an Enum row has choices, and only an Enum row");

		// Families read by a computed name: any name with the prefix is known.
		constexpr std::string_view kPrefixes[] = { "CS_GPU_COUNTERS_", "CS_NVPERF_", "DXVK_", "VK_" };

		std::string_view Family(std::string_view a_name)
		{
			if (a_name.starts_with("CS_DCLF"))
				return "dclf";
			if (a_name.starts_with("CS_ORG") || a_name.starts_with("ORG_"))
				return "org";
			if (a_name.starts_with("BASICRHI_") || a_name.starts_with("SARP_"))
				return "basicrhi";
			if (a_name.starts_with("DXVK_"))
				return "dxvk";
			if (a_name.starts_with("VK_"))
				return "vk";
			return "cs";
		}

		std::string_view TypeName(Type a_type)
		{
			switch (a_type) {
			case Type::Bool:
				return "bool";
			case Type::Int:
				return "int";
			case Type::Enum:
				return "enum";
			default:
				return "string";
			}
		}

		/** @brief Whether DCLF's features registered a_name. */
		bool FeatureSwitch([[maybe_unused]] std::string_view a_name)
		{
			bool found = false;
			DCLF::ForEachFeatureSwitch([&](std::string_view a_row, std::string_view, bool, std::string_view) { found = found || a_row == a_name; });
			return found;
		}

		bool DclfComplete()
		{
			return DCLF::FeatureSwitchesRegistered();
		}
	}

	const Row* Find(std::string_view a_name)
	{
		const auto* end = std::end(kSwitches);
		const auto* row = std::lower_bound(std::begin(kSwitches), end, a_name, [](const Row& a_row, std::string_view a_wanted) { return a_row.name < a_wanted; });
		return row != end && row->name == a_name ? row : nullptr;
	}

	std::string_view KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::Feature:
			return "feature";
		case Kind::Parity:
			return "parity";
		case Kind::Diagnostic:
			return "diagnostic";
		case Kind::Test:
			return "test";
		default:
			return "other";
		}
	}

	Known Check(std::string_view a_name)
	{
		if (Find(a_name) || FeatureSwitch(a_name))
			return Known::Yes;
		for (const auto prefix : kPrefixes)
			if (a_name.starts_with(prefix) && a_name.size() > prefix.size())
				return Known::Yes;
		if (a_name.starts_with("CS_DCLF_") && !DclfComplete())
			return Known::Unchecked;
		return Known::No;
	}

	namespace
	{
		std::mutex readMutex;
		std::set<std::string, std::less<>> readNames;
		std::vector<std::string> pendingReads;  // read before DCLF's registry was complete: checked by CheckPendingReads
		bool pendingChecked = false;            // CheckPendingReads ran: later reads are checked at once
	}

	void NoteRead(std::string_view a_name)
	{
		{
			std::scoped_lock lock(readMutex);
			if (!readNames.emplace(a_name).second)
				return;
			// DCLF's features register on the main thread: their rows are read only once that is done.
			if (!DclfComplete() && !pendingChecked) {
				pendingReads.emplace_back(a_name);
				return;
			}
		}
		if (Check(a_name) == Known::No)
			logger::warn("[TEST] the switch {} was read but no switch registry lists it (src/Testing/SwitchRegistry.cpp)", a_name);
	}

	void CheckPendingReads()
	{
		std::vector<std::string> pending;
		{
			std::scoped_lock lock(readMutex);
			pending.swap(pendingReads);
			pendingChecked = true;
		}
		for (const auto& name : pending)
			if (Check(name) == Known::No)
				logger::warn("[TEST] the switch {} was read but no switch registry lists it (src/Testing/SwitchRegistry.cpp)", name);
	}

	void DumpIfAsked()
	{
		if (::Switches::Value("CS_TEST_LIST_SWITCHES") != "1")
			return;
		const auto path = ::Switches::Directory() / "CommunityShaders-Switches.json";
		auto choices = [](std::string_view a_text) {
			json list = json::array();
			for (std::size_t start = 0; start < a_text.size();) {
				const auto end = std::min(a_text.find('|', start), a_text.size());
				list.push_back(std::string(a_text.substr(start, end - start)));
				start = end + 1;
			}
			return list;
		};
		std::vector<json> rows;
		for (const auto& row : kSwitches)
			rows.push_back({ { "name", std::string(row.name) }, { "key", std::string(row.key) }, { "type", std::string(TypeName(row.type)) },
				{ "default", std::string(row.defaultValue) }, { "choices", choices(row.choices) }, { "kind", std::string(KindName(row.kind)) },
				{ "family", std::string(Family(row.name)) }, { "description", std::string(row.description) } });
		// A feature's switch has no key. One on by default is a bool, and so is one whose text starts "1:", which 1 turns on.
		DCLF::ForEachFeatureSwitch([&](std::string_view a_name, std::string_view a_kind, bool a_defaultOn, std::string_view a_description) {
			const bool offByDefault = !a_defaultOn && a_description.starts_with("1:");
			rows.push_back({ { "name", std::string(a_name) }, { "key", "" }, { "type", a_defaultOn || offByDefault ? "bool" : "string" },
				{ "default", a_defaultOn ? "1" : offByDefault ? "0" : "" }, { "choices", json::array() }, { "kind", std::string(a_kind) }, { "family", "dclf" },
				{ "description", std::string(a_description) } });
		});
		std::ranges::sort(rows, {}, [](const json& a_row) { return a_row["name"].get<std::string>(); });
		std::vector<std::string> features;
		for (auto* feature : ::Feature::GetFeatureList())
			features.push_back(feature->GetShortName());
		std::ranges::sort(features);
		std::vector<std::string> prefixes(std::begin(kPrefixes), std::end(kPrefixes));
		const json document{ { "version", 2 }, { "dclf_complete", DclfComplete() }, { "prefixes", prefixes }, { "features", features }, { "switches", rows } };
		const auto temporary = std::filesystem::path(path).concat(".tmp");
		{
			std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
			file << document.dump(1, '\t');
		}
		std::error_code error;
		std::filesystem::rename(temporary, path, error);
		const auto reason = fmt::format("CS_TEST_LIST_SWITCHES: {} switches written to {}{}", rows.size(), path.string(), error ? " (rename failed)" : "");
		logger::info("[TEST] {}; exiting", reason);
		// In a test run the outcome is written first, so cs-test can make the dump (configs/list-switches.toml).
		Testing::Finish(error ? "failed" : "passed", reason, 0u);
		spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& a_logger) { a_logger->flush(); });
		::TerminateProcess(::GetCurrentProcess(), 0);
	}
}
