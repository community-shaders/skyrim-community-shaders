#include "Testing/SwitchRegistry.h"

#include "Feature.h"
#include "Testing/Internal.h"
#include "Utils/SwitchFile.h"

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
			{ .name = "BASICRHI_DEVICE_MEMORY_REPORT" },
			{ .name = "BASICRHI_DX12_FULL_BARRIERS" },
			{ .name = "BASICRHI_DX12_SUBMIT_LOG", .description = "1: each D3D12 queue's last 64 submissions in the stall report" },
			{ .name = "BASICRHI_DX12_TEST_NO_DEPTH" },
			{ .name = "BASICRHI_HEAP_BIND_REPEAT" },
			{ .name = "BASICRHI_LIST_LIFETIME", .key = "org.list_lifetime", .type = Int, .defaultValue = "0", .description = "1: log a command list submitted again, or its allocator reset, before its last submission completed (D3D12, and ORG inline late lists); 2: also end the process" },
			{ .name = "BASICRHI_MEMORY_DUMP" },
			{ .name = "BASICRHI_PAD_LISTS" },
			{ .name = "BASICRHI_RELEASE_COMMAND_MEMORY" },
			{ .name = "BASICRHI_SPLIT_SUBMITS" },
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
			{ .name = "BASICRHI_VK_VALIDATE_LOWERING" },
			{ .name = "BASICRHI_VK_VIEW_REF_POISON", .description = "1: a released buffer view ref pair covers an unbound address range that names it, so a stale ref faults there and the fault report names the pair (snap7-devloss5)" },
			{ .name = "CS_AB_PROBE" },
			{ .name = "CS_D3D12_SOURCE_DUMP" },
			{ .name = "CS_DCLF", .key = "dclf.enabled", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "0: DCLF does not install" },
			{ .name = "CS_DCLF_CAPTURE", .kind = Diagnostic, .description = "<dir>: D3D12 native only. Records every view, sampler and pipeline; the cs-test command dclf:capture then dumps one frame of DCLF's Z-prepass and main opaque passes into <dir>/capture-<frame>/ for pascal-fetch-bench replay" },
			{ .name = "CS_DCLF_CAPTURE_PARITY", .key = "dclf.capture_parity", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: the tables against the engine's own lighting draws (run with CS_DCLF_PARITY_BOTH=1, so the engine draws what DCLF draws)" },
			{ .name = "CS_DCLF_COLD_REFRACTION_MS", .key = "dclf.cold_refraction_ms", .type = Int, .defaultValue = "0", .kind = Test, .description = "<ms>: the startup step skips Lighting keys with refraction raster flags, and their builds start this long after play asks for them, so a refraction toggle meets a cold key" },
			{ .name = "CS_DCLF_CPU_BATCH", .kind = Feature, .description = "the CPU pipeline's batch lanes (default 4096, rounded up to a multiple of 8; the live setting's seed: dclf:cpu-batch, the menu)" },
			{ .name = "CS_DCLF_CPU_RECORD", .kind = Feature, .description = "indirect|serial (default indirect on every vendor): the CPU pipeline's per-frame views as indirect draws the cull jobs write, or direct draws DXVK's CS thread records (live toggle's seed)" },
			{ .name = "CS_DCLF_CULL", .key = "dclf.cull", .type = Enum, .defaultValue = "occlusion", .choices = "off|frustum|occlusion", .kind = Feature, .description = "off|frustum|occlusion (default): GPU culling, the live toggle's seed" },
			{ .name = "CS_DCLF_PARITY", .key = "dclf.parity", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: set parity (the claims against the engine's registrations, and the visibility words read back after the colour epoch against the CPU's decisions), the kept stores against a rebuild every 60 frames, and the scene mirror against the live objects every frame" },
			{ .name = "CS_DCLF_PARITY_BOTH", .key = "dclf.parity_both", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: nothing is withheld from the engine, which draws everything while DCLF draws its set as well (capture parity compares the two; it double-draws)" },
			{ .name = "CS_DCLF_PASS_STATS", .key = "dclf.pass_stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: per-pass counts in the report" },
			{ .name = "CS_DCLF_PIPELINE", .kind = Feature, .description = "auto (default: exteriors GPU-driven, interiors CPU-driven)|manual|gpu|cpu: the draws culled and recorded on the GPU, or culled on the CPU and recorded as direct draws into DXVK's command buffer; gpu and cpu are manual with both kinds of cell (live toggle's seed)" },
			{ .name = "CS_DCLF_PIPELINE_PRECOMPILE", .key = "dclf.pipeline_precompile", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: no startup pipeline step; each DCLF pipeline builds when first drawn (the pipeline manifest is still read and saved)" },
			{ .name = "CS_DCLF_PLAIN_SNOW_SPARKLE", .key = "dclf.plain_snow_sparkle", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "0: a snow layer whose material is the plain class draws without sparkle instead of the Snow class's default (live toggle's seed)" },
			{ .name = "CS_DCLF_PLAYER_PARITY", .key = "dclf.player_parity", .type = Bool, .defaultValue = "0", .kind = Parity, .description = "1: the compatibility monitor starts on (the menu switches it live): engine state other plugins change with no hook DCLF sees, by reference and plugin" },
			{ .name = "CS_DCLF_PROFILE", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: scene-phase timings in the report" },
			{ .name = "CS_DCLF_PROGRAM_MANIFEST", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the engine draw families queue none of the program manifest's keys at setup, so each program builds at its first draw, as on a cold shader store's first run (the manifest is still read and saved)" },
			{ .name = "CS_DCLF_RELEASE_GUARD", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the engine objects' last releases on DCLF's threads (the scene lane, the pool) counted and named by class (NiRefObject::DeleteThis patched; T6b3e)" },
			{ .name = "CS_DCLF_SCENE_COPIES", .kind = Feature, .description = "the copies a frame's scene values keep per pool class (FrameValues' rows; default 3, 2 to the frames in flight): a frame's producer reuses the copy the oldest in-flight frame bound, its uploads waiting on the GPU for that frame" },
			{ .name = "CS_DCLF_SHADER_DEBUG", .kind = Diagnostic, .description = "default on (off in the release profile, 1 turns it on): SPIR-V with debug info, and the HLSL sources copied beside the log; 0: without" },
			{ .name = "CS_DCLF_SHADER_SOURCE_DIR", .kind = Diagnostic, .description = "where CS_DCLF_SHADER_DEBUG copies the HLSL sources" },
			{ .name = "CS_DCLF_SHADOW_SKIN_AUDIT", .key = "dclf.shadow_skin_audit", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every shadow epoch checks each skinned caster's input against the key slot table its latch holds, and logs one whose slot is drawn unskinned, lies past the table, or names another vertex layout or geometry ([DCLF] shadow skin audit)" },
			{ .name = "CS_DCLF_SHADOW_TRACE", .key = "dclf.shadow_trace", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: native: the sun trace for the whole session, as a DCLF capture runs it for its window. CommunityShaders-ShadowTrace.csv beside the log holds the cascades' fitted camera against the drawn one, each cascade's map draw against the mask's transform and whether the drawn view lies inside each map; every five seconds three shots of the shadow mask go to the ShadowTrace folder (both cascades' maps, and a flattened caster's object slot; the lighting is wrong while they are taken)" },
			{ .name = "CS_DCLF_SHRINK", .kind = Feature, .description = "when the growable scene buffers give memory back (one policy for all, PooledBackings::Shrink): default once a buffer was asked at most a quarter of its capacity for 5 s; off: grow-only; eager: at the first such ask (stress and parity runs)" },
			{ .name = "CS_DCLF_SITE_STATS", .type = Bool },
			{ .name = "CS_DCLF_STAGE_DUMP", .kind = Diagnostic, .description = "<dir>: every DCLF stage request's compile inputs, the Lighting programs' descriptor pairs and the pulled rewrite's options, as JSON lines in <dir>/stages.jsonl, for tools/shader-compare" },
			{ .name = "CS_DCLF_STATS", .key = "dclf.stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the periodic report" },
			{ .name = "CS_DCLF_TABLE_START", .kind = Diagnostic, .description = "small: the growable GPU tables start with a few rows, so that growth runs early and often" },
			{ .name = "CS_DISABLE_FEATURES", .key = "cs.disable_features", .description = "comma-separated feature short names disabled at boot (write [features] instead)" },
			{ .name = "CS_EDITOR" },
			{ .name = "CS_ENABLE_FEATURES" },
			{ .name = "CS_ENGINE_ZONES", .type = Bool, .kind = Diagnostic, .description = "1: the engine-render detector's call sites without its log (EngineZones.h): Tracy zones around the engine's render function calls in Tracy builds (AE 1.6.1170; SE 1.5.97 for sites with an SE match)" },
			{ .name = "CS_FEATURE_GPU_ZONES", .type = Bool, .kind = Diagnostic, .description = "1: Tracy GPU zones on CS's D3D11 work and each feature's frame callbacks (a D3D11 query pair each, Tracy builds)" },
			{ .name = "CS_FORCE_FSR_FG" },
			{ .name = "CS_FRAME_LATENCY" },
			{ .name = "CS_FSRFG_QDEPTH" },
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
			{ .name = "CS_GRASS_COLLISION_STATS", .type = Bool },
			{ .name = "CS_HANG_WATCHDOG", .key = "cs.hang_watchdog", .type = Int, .description = "seconds without progress before the hang watchdog writes its report (default 15)" },
			{ .name = "CS_HAVOK_ASYNC_BLOCK", .key = "cs.havok_async_block", .kind = Test, .description = "';'-separated DLL names; while one is loaded CS_HAVOK_SPLIT=async acts as queue (havok-design.md U-H3; default Precision and PLANCK from src/Compat, none for none; havokasync.md)" },
			{ .name = "CS_HAVOK_ASYNC_GATE", .key = "cs.havok_async_gate", .type = Enum, .defaultValue = "front", .choices = "front|now", .kind = Test, .description = "front (default)|now: with CS_HAVOK_SPLIT=async, the tail's Havok step starts after the next player phase ends, or as soon as none runs (havokasync.md)" },
			{ .name = "CS_HAVOK_KEEP_STEP_TIME", .key = "cs.havok_keep_step_time", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: a decoupled lane step loses the time over Havok's psi-step cap again (physics ran 20-25% slow with SSE Display Tweaks); on by default, whatever CS_HAVOK_SPLIT is (havokq.md)" },
			{ .name = "CS_HAVOK_LEASE", .key = "cs.havok_lease", .type = Enum, .defaultValue = "on", .choices = "on|off", .kind = Test, .description = "on (default)|off: with CS_HAVOK_SPLIT=async and Improved Camera loaded, the main tick and its HUDMenu::PostDisplay hook wait while a step runs (havok-design.md U-H2, Simulation/PhysicsCost.h); nothing waits without async" },
			{ .name = "CS_HAVOK_POOL", .key = "cs.havok_pool", .type = Enum, .defaultValue = "cs", .choices = "cs|engine", .kind = Test, .description = "cs (default)|engine: with CS_HAVOK_THREADS, the step's helpers are host jobs on CS's scheduler, or Havok's own hkCpuJobThreadPool threads (havokcost.md)" },
			{ .name = "CS_HAVOK_PROBES", .key = "cs.havok_probes", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: with CS_HAVOK_SPLIT=queue, S0's probes too (the world lock's users, keyframed drives, setters, callbacks); observe always has them (havok-design.md, havokq.md)" },
			{ .name = "CS_HAVOK_RAGDOLL_FANOUT", .key = "cs.havok_ragdoll_fanout", .type = Bool, .defaultValue = "0", .kind = Test, .description = "1: the Ragdoll animation job's per-actor loop (SE 40360 / AE 41373) runs one actor at a time on several host threads (havokcost.md)" },
			{ .name = "CS_HAVOK_SPLIT", .key = "cs.havok_split", .type = Enum, .defaultValue = "async", .choices = "off|observe|queue|async", .kind = Test, .description = "off|observe|queue|async (default): the Havok world split (Simulation/Physics.h, havok-design.md). observe: S0's probes only; queue: keyframed body drives and the lane step's time go through a per-step input set applied at the step's start; async: queue, and a decoupled overlapped lane step runs its Havok step, Ragdoll post physics and list 4's later rows in the tail (havokasync.md)" },
			{ .name = "CS_HAVOK_THREADS", .key = "cs.havok_threads", .type = Int, .defaultValue = "0", .kind = Test, .description = "N (1-8): the Havok world steps multithreaded (simType 3) on N threads; 0 (default) keeps the engine's single-threaded step. Changes the solver's ordering (havok-design.md U-H4, havokcost.md)" },
			{ .name = "CS_HAVOK_TIMING", .key = "cs.havok_timing", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the Havok step's and the ragdoll loop's timings in the [Physics] segment tables with CS_HAVOK_SPLIT off, for baselines (havokcost.md)" },
			{ .name = "CS_HAVOK_WATCH", .key = "cs.havok_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: with S0's probes, data breakpoints on the player's controller phantom, a player body, an NPC body and the Havok step time, re-armed every 5 s; hits counted by thread and world lock (not with CS_SIM_LANE_WATCH)" },
			{ .name = "CS_LAND_QUAD_BUILD", .key = "cs.land_quad_build", .kind = Test, .description = "0: the engine builds each land quadrant four times per land attach again (Land Quad Build Fix off; move-stalls.md)" },
			{ .name = "CS_MOTION_INTERP", .key = "cs.motion_interp", .type = Bool, .defaultValue = "1", .kind = Feature, .description = "Overrides the Motion Interpolation setting (Advanced, Simulation Lane) when set: 0 draws every source at its newest sample, 1 blends the camera, bodies, lights, grass bodies and texture transforms to presentation time (Snapshot/PresentationClock.h, presentation-interpolation.md). Unset: the setting decides (on by default). Native only" },
			{ .name = "CS_NATIVE_D3D11" },
			{ .name = "CS_NATIVE_INACTIVE_PACE", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: native's render thread keeps rendering at full rate while the game is deactivated (Main::SetActive(false)) instead of once every 50 ms, as the engine's loop passes (re.md)" },
			{ .name = "CS_NATIVE_PLACED_BUFFERS", .key = "cs.native_placed_buffers", .kind = Test, .description = "0: native engine buffers are committed resources again, one device allocation each (move-stalls.md)" },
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
			{ .name = "CS_ORG_BINK_SHOT", .key = "org.bink_shot" },
			{ .name = "CS_ORG_BUFFER_CENSUS", .key = "org.buffer_census", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: graph modes log which threads run the engine's buffer creators and releases, and which releases drop the last reference of a shape whose buffers ORG owns, every 600 frames (ra.md)" },
			{ .name = "CS_ORG_D3D12_KEEP_LISTS", .key = "org.d3d12_keep_lists", .type = Bool, .defaultValue = "0", .description = "native D3D12: keep inline late lists and submit them again (temporary, list lifetime diagnosis)" },
			{ .name = "CS_ORG_D3D12_SDK" },
			{ .name = "CS_ORG_D3D12_SDK_PATH" },
			{ .name = "CS_ORG_DEFRAG", .key = "org.defrag", .type = Bool, .defaultValue = "0", .description = "native: compact ORG's device-local memory at loading screens (GraphHost::DefragmentAtIdle)" },
			{ .name = "CS_ORG_ENGINE_CONSTANTS_LOG_FRAMES", .type = Int },
			{ .name = "CS_ORG_ENGINE_DRAW_TAP" },
			{ .name = "CS_ORG_FOG_DEBUG" },
			{ .name = "CS_ORG_GRAPH_RESOURCES_FRAME" },
			{ .name = "CS_ORG_KEPT_LIST_DELAY_US", .key = "org.kept_list_delay_us", .type = Int, .defaultValue = "0", .description = "<us>: spin this long at each kept inline list submitted again (temporary, list lifetime diagnosis)" },
			{ .name = "CS_ORG_MISMATCH_FATAL", .key = "org.mismatch_fatal", .description = "0: a frame anchor mismatch is not fatal (it is in every build but the Release profile)" },
			{ .name = "CS_ORG_NATIVE", .key = "org.native", .type = Bool, .defaultValue = "0", .description = "true: native mode, no DXVK; BasicRHI's device and ORG present (render-graph.md, \"Native mode\")" },
			{ .name = "CS_ORG_NATIVE_BACKEND", .key = "org.backend", .type = Enum, .defaultValue = "vulkan", .choices = "vulkan|d3d12", .description = "native mode's backend; d3d12 needs org.native" },
			{ .name = "CS_ORG_NATIVE_SYNC_PRESENT" },
			{ .name = "CS_ORG_NATIVE_VALIDATION", .key = "org.validation", .type = Bool, .defaultValue = "0", .description = "true: BasicRHI's API validation in native mode (Vulkan layers or the D3D12 debug layer)" },
			{ .name = "CS_ORG_OCCLUSION_QUERY_LOG", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_PASS_STATISTICS", .type = Bool, .defaultValue = "1", .description = "0: the render graph records no pass timestamps and reads none back (the performance overlay's pass graph has no GPU times)" },
			{ .name = "CS_ORG_PIPELINE_CACHE", .key = "org.pipeline_cache", .type = Bool, .defaultValue = "1", .description = "false: no on-disk pipeline cache (Data/ShaderCache/v3/pipelines-*.bin); every pipeline is built again each run" },
			{ .name = "CS_ORG_PRESENT_COPY_SKIP" },
			{ .name = "CS_ORG_RAW_ACCESS_CHECK", .key = "org.raw_access_check", .type = Bool, .defaultValue = "0", .description = "native: log and count work on graph-tracked images that skips the graph's state tracking ([ORG raw access] lines)" },
			{ .name = "CS_ORG_RECORDING_TIMESTAMPS", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_SHARED_CONSTANTS_CHECK", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_SHOT_PHYSSKY" },
			{ .name = "CS_ORG_SHOT_TARGET" },
			{ .name = "CS_ORG_SSGI_DEBUG" },
			{ .name = "CS_ORG_SSS_KEEP_APART" },
			{ .name = "CS_ORG_TAP_ERROR_TEST" },
			{ .name = "CS_ORG_TRIPWIRE_LOG", .key = "org.tripwire_log", .type = Bool, .defaultValue = "0", .description = "1: Tripwire logs every call site with its count" },
			{ .name = "CS_ORG_TRIPWIRE_LOG_INTERVAL", .key = "org.tripwire_log_interval", .type = Int, .description = "seconds between Tripwire's call site reports (default 60)" },
			{ .name = "CS_ORG_TRIPWIRE_SELFTEST", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_TRIPWIRE_WATCH_ALL", .type = Bool, .defaultValue = "0" },
			{ .name = "CS_ORG_VIEW_ATMOSPHERE_DEBUG" },
			{ .name = "CS_ORG_VRAM_SOURCE", .key = "org.vram_source", .description = "org: ORG's allocator counts beside DXVK's memory, for the VRAM heaps and texture streaming's budget" },
			{ .name = "CS_PACING_EXTERNAL_LIMIT", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: the engine's bLockFramerate wait and SSE Display Tweaks' FramerateLimit stay out of CS's Reflex limiter and pace on their own after the record, as before (re.md)" },
			{ .name = "CS_PASS_ROUNDS", .type = Int },
			{ .name = "CS_PASS_SAMPLE", .type = Bool },
			{ .name = "CS_PASS_SKIP" },
			{ .name = "CS_POSE_BACK", .key = "cs.pose_back", .type = Enum, .defaultValue = "off", .choices = "off|capture|redirect", .kind = Diagnostic, .description = "off (default)|capture|redirect: B4's NPC pose back copy in lockstep. capture keeps a back copy per NPC at the pose write's and the world pass's ends and copies it over the live skeleton after the frame-job wait, counting every byte that differs; redirect also makes the pose write write the back copy only, which the world pass's start copies in (Simulation/PoseBack.h, rw-b4.md)" },
			{ .name = "CS_POSE_BACK_PROBE", .key = "cs.pose_back_probe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1, with cs.pose_back on: at the sync point, every NPC's keyframed Havok bodies against their bones' world transforms of this update and the last (rw-b4.md, Q10)" },
			{ .name = "CS_POSE_WATCH", .key = "cs.pose_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1, with the stall probe on: every second the log gives the game updates and how many changed the player's and a nearby NPC's animated pose (three bones' local transforms, and their world transforms relative to the actor's 3D root), at the capture and at Main::Update's return, with the longest time without a change (PoseWatch.h, rel-playeranim.md)" },
			{ .name = "CS_PP_FUSION", .key = "cs.pp_fusion", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: Post Processing's graph chain runs Composite, Color Grading and the output copy as separate passes, for an A/B of the fused draws (#3199)" },
			{ .name = "CS_PRESENT_RELEASE", .key = "cs.present_release", .type = Bool, .defaultValue = "1", .kind = Test, .description = "0: the engine's jobs that wait for an update's draw start after its present, as before; 1 (default): in guest and d3d11 the update's copy group is sealed and stage event 9 is set right before the blocking present, so lists 4-7 run during the present's wait (guest-pacing.md)" },
			{ .name = "CS_PROFILER_LOG" },
			{ .name = "CS_REFLEX_PRESENT_ON_SUBMIT", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: native's PresentStart and PresentEnd come from the render thread around the queued present again, not from the submission thread around the swap chain's Present (fgcost.md)" },
			{ .name = "CS_REFLEX_RENDER_SIM", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: with native's render thread, Reflex's SimulationStart comes from the game thread's updates again instead of each render frame (fgcost.md)" },
			{ .name = "CS_REFLEX_REPORT", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every five seconds, the driver's Reflex frame report (GPU busy time and frame period, simulation and submit to GPU end) in the log's [Reflex] lines (fgcost.md)" },
			{ .name = "CS_REFLEX_SLEEP", .type = Bool, .defaultValue = "1", .kind = Diagnostic, .description = "0: Reflex's sleep is skipped while its mode and markers stay on, to measure what the sleep costs (fgcost.md)" },
			{ .name = "CS_RENDERDOC_CAPTURE_DIR", .kind = Test, .description = "a folder for RenderDoc's captures instead of the game's CommunityShaders/Captures, which lab slots clean after a run" },
			{ .name = "CS_RENDERDOC_DLL" },
			{ .name = "CS_RENDERDOC_REF_ALL" },
			{ .name = "CS_RHI_CENSUS" },
			{ .name = "CS_SCHED_STATS", .key = "cs.sched_stats", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every 10 s the log gives how long enqueues into the scheduler's arenas from threads outside them took (p50, p99, max), for cpu-scheduling.md's Q-4 (a launcher thread only if p99 passes 0.1 ms); how busy the workers and host threads were; how often work waited while a thread that could take it idled (the timer thread samples it every millisecond); and each job class's runs, run and wait times and runners started" },
			{ .name = "CS_SHADER_DXC", .key = "cs.shader_dxc", .description = "a regular expression on <path>:<target>:<descriptor>: the shaders that build with DXC; empty: every shader with FXC" },
			{ .name = "CS_SIM_LANE", .key = "cs.sim_lane", .kind = Test, .description = "lockstep|decoupled: overrides the simulation lane's mode setting (Simulation/Lane.h, rw-b5.md); unset keeps the setting (decoupled by default)" },
			{ .name = "CS_SIM_LANE_GROUND", .key = "cs.sim_lane_ground", .type = Bool, .defaultValue = "1", .kind = Test, .description = "0: the decoupled lane leaves the player's height to the engine between lane steps (it sinks by the animation's motion and jumps back at each step: a vertical camera shake); 1 (default): on decoupled passes the player's location stays on the character controller's ground plane (shake.md)" },
			{ .name = "CS_SIM_LANE_OVERLAP", .key = "cs.sim_lane_overlap", .kind = Test, .description = "0: the decoupled simulation lane joins its whole lane step inside the lane pass (rw-b5's multiplexed lane); unset (native, 8 or more CPUs): lists 5-7 of the step run beside the main passes that follow and are joined at the next lane pass (rw-b5c.md); force: also with fewer CPUs" },
			{ .name = "CS_SIM_LANE_OVERLAP_DEBUG", .key = "cs.sim_lane_overlap_debug", .type = Int, .defaultValue = "0", .kind = Diagnostic, .description = "bits, the overlapped lane's diagnostic (rw-b5c.md): 1 joins the tail at the lane pass's own tick, 2 leaves the tail's frame-delta reads on the globals, 4 leaves Garbage, Ref movement and Havok reset in list 5" },
			{ .name = "CS_SIM_LANE_PROBE", .key = "cs.sim_lane_probe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the simulation lane counts hit events (on the player, on others, by the player, by projectiles) for its exit report (rw-b5.md)" },
			{ .name = "CS_SIM_LANE_RATE", .key = "cs.sim_lane_rate", .type = Int, .kind = Test, .description = "the simulation lane's rate in Hz (20-240), overriding the setting (rw-b5.md)" },
			{ .name = "CS_SIM_LANE_STEP", .key = "cs.sim_lane_step", .type = Enum, .defaultValue = "grid", .choices = "grid|reset", .kind = Test, .description = "grid (default): decoupled lane steps follow a fixed grid of lane periods, at the pass nearest each grid point; reset: the time since the last step against the period, then a reset (rw-b5; about 51 steps a second at 60 Hz and 150 passes) (guest-pacing.md)" },
			{ .name = "CS_SIM_LANE_WATCH", .key = "cs.sim_lane_watch", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: data breakpoints on the frame-delta globals (and the Havok world's frame delta) count which threads read them while a lane step's jobs run beside or before the main thread's wait, for the exit report (rw-b5b.md, rw-b5c.md)" },
			{ .name = "CS_SIM_PLUGIN_WINDOW", .key = "cs.sim_plugin_window", .type = Bool, .defaultValue = "1", .kind = Test, .description = "0 opens no read window for CBPC (Main::Update's entry) or HDT-SMP (the temp effects call to the capture) while they are loaded (U1, snapsim-design.md section 9)" },
			{ .name = "CS_SIM_SNAPSHOT", .key = "cs.sim_snapshot", .type = Enum, .defaultValue = "free", .choices = "free|observe", .kind = Test, .description = "free (default)|observe: the simulation publication (Simulation/Publication.h, snapsim-design.md). free: engine writers publish what CS draws into per-lane-step records and CS's readers read them; observe, a diagnostic: the readers read the engine instead and compare each read with the newest record ([SimPub] lines), racing the lane's writers. Neither holds the engine; off and read were removed with the copy group's locks (lockremove.md) and are fatal. Not a mode: where the lane is not installed (AE 1.7.104, or Main::Update's sites patched by another plugin) there is no publication and the copy group's gate holds the engine instead, logged once at install" },
			{ .name = "CS_SL_VERBOSE" },
			{ .name = "CS_SNAPSHOT_CADENCE", .key = "snapshot.cadence", .kind = Test, .description = "repeat:N|drop:N (N 2-16), native only: the cadence test mode. repeat:N: the render thread keeps each routed snapshot until it rendered it N times, then takes the newest publish; an unrouted update runs Main::DrawFrame N times. drop:N: one update in N renders; the game thread publishes one routed update in N (the others' events go to the next one) and runs Main::DrawFrame for one unrouted update in N" },
			{ .name = "CS_SNAPSHOT_DETECT", .key = "cs.snapshot_detect", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the snapshot detectors' tables in the log, at each load and at exit: live engine reads by site, feature and category (Snapshot/EngineReads.h), and engine render calls by site and frame kind (EngineZones.h)" },
			{ .name = "CS_STALL_PROBE", .key = "cs.stall_probe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: the stall probe (StallProbe.h): each game update's parts (engine call sites in Main::Update, the grid update and its per-cell parts, and each serving-thread frame job, AE 1.6.1170 only; CS's capture, game frame, cap wait and main tick, with its steps of 4 ms or more) and each Present with the native render half's parts are timed, long update gaps and CS steps of 8 ms or more are logged, and stall-updates.csv and stall-renders.csv go to the run folder at exit (tools/cs-test/stall.py)" },
			{ .name = "CS_STREAMLINE_DLSS", .type = Bool },
			{ .name = "CS_STREAMLINE_REFLEX", .description = "0: Streamline does not load Reflex, PCL or DLSS-G (for Nsight captures)" },
			{ .name = "CS_SUBMIT_TRACE" },
			{ .name = "CS_TEST_CRASH" },
			{ .name = "CS_TEST_HANG" },
			{ .name = "CS_TEST_LIST_SWITCHES", .description = "1: the game writes CommunityShaders-Switches.json (every switch) at kPostPostLoad and exits" },
			{ .name = "CS_TEST_UNFOCUSED", .type = Bool, .kind = Test, .description = "1: the game window counts as unfocused whatever has the foreground, as when the player tabbed out (the tabout config)" },
			{ .name = "CS_TEX_CENSUS", .type = Bool },
			{ .name = "CS_UPSCALE_UNFOCUSED", .type = Bool },
			{ .name = "CS_VK_CLIENT_PRIORITY" },
			{ .name = "CS_VK_DRIVER_TRACE" },
			{ .name = "CS_VK_PRIORITY" },
			{ .name = "CS_VK_SPILL" },
			{ .name = "CS_VRAM_DEBUG", .key = "cs.vram_debug", .type = Bool, .description = "1: the VRAM attribution's debug mode: creation call sites and ORG's allocation ledger" },
			{ .name = "CS_WRITER_OBSERVE", .key = "cs.writer_observe", .type = Bool, .defaultValue = "0", .kind = Diagnostic, .description = "1: every value writer publishes beside today's reads, and the sampling job compares each due mover's live row and bone world transforms with its newest publish; the log's [DCLF] writer publish lines count every mismatch by writer and name what mismatched (WriterPublish.h, rw-b3.md)" },
			{ .name = "DXVK_CONFIG" },
			{ .name = "DXVK_DEBUG", .key = "dxvk.debug", .description = "DXVK's debug options (hang: its hang markers; DRED on D3D12)" },
			{ .name = "DXVK_DEFER_TEXTURE_ALLOCATION" },
			{ .name = "DXVK_DEVICE_MEMORY_REPORT" },
			{ .name = "DXVK_FILTER_DEVICE_NAME", .key = "dxvk.filter_device_name", .description = "DXVK uses only the adapter whose name contains this" },
			{ .name = "DXVK_HDR" },
			{ .name = "DXVK_HUD" },
			{ .name = "DXVK_LOG_LEVEL" },
			{ .name = "DXVK_LOG_PATH" },
			{ .name = "DXVK_PIPELINE_STATS", .type = Bool },
			{ .name = "DXVK_SHADER_DUMP_PATH" },
			{ .name = "DXVK_VIEW_TRACE" },
			{ .name = "ORG_FRAME_PLACEMENT", .key = "org.frame_placement", .type = Bool, .defaultValue = "0", .description = "true: ORG places graph transients across the whole frame (org-whole-frame-placement.md)" },
			{ .name = "ORG_FRAME_PLACEMENT_LOG", .key = "org.frame_placement_log", .type = Bool, .defaultValue = "0", .description = "true: log every frame-placement resource and slot" },
			{ .name = "ORG_GRAPH_REPLAY_OUTPUT" },
			{ .name = "ORG_LATCH_WRITE_CHECK", .key = "org.latch_write_check", .type = Int, .defaultValue = "0", .description = "1: log a host write into a stable run's latch or gate region while its last submission may still read it; 2: also end the process" },
			{ .name = "ORG_RELOCATION_STRESS", .key = "org.relocation_stress", .type = Int, .defaultValue = "0", .description = "<n>: ORG moves n ReadOnly graph backings at each relocation commit, to test the follow path (org-relocation.md, step 3)" },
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
		if (Util::SwitchFile::Value("CS_TEST_LIST_SWITCHES", true) != "1")
			return;
		const auto path = Util::SwitchFile::Directory() / "CommunityShaders-Switches.json";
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
