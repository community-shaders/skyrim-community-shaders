#include "Features/RemoteControl/DevBenchBridge.h"

// Registers our tools into the devbench test bench over its C-ABI. Gated by
// DEVBENCH_BRIDGE_ENABLED (set by CMake when the devbench-api port is available);
// otherwise this file compiles to an empty Install(). Inert at runtime when no
// devbench plugin is present (GetDevBenchInterface001() returns null).
//
// The communityshaders.* tools below expose Community Shaders' graphics-feature, inspect,
// capture, nvperf, shadercache, settings and dev-flag operations through the single devbench
// host over both MCP and REST. Each is namespaced to avoid collisions in devbench's
// shared registry; the action / kind / inputSchema shapes are stable so clients can
// rely on them.

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include "Feature.h"
#	include "Features/DeveloperTools.h"
#	include "Features/RemoteControl/DevFlags.h"
#	include "Features/RemoteControl/FrameRecorder.h"
#	include "Features/RemoteControl/GpuCounters.h"
#	include "Features/RemoteControl/GpuCountersTrace.h"
#	include "Features/RenderDoc.h"
#	include "Features/ScreenshotFeature.h"
#	include "Features/Upscaling.h"
#	include "Globals.h"
#	include "Profiler.h"
#	include "CSEditor/SceneManager/SceneSettingsManager.h"
#	include "ShaderCache.h"
#	include "State.h"
#	include "Utils/FileSystem.h"

#	include "RenderGraph/PipelineVersions.h"
#	include "RenderGraph/RenderGraphRuntime.h"
#	include "RenderGraph/ScheduleWindow.h"
#	include <ORGModuleServices/PipelineRegistry.h>
#	include "Testing/Testing.h"

#	include <DevBenchAPI.h>
#	include <nlohmann/json.hpp>

#	include <algorithm>
#	include <chrono>
#	include <cmath>
#	include <cstring>
#	include <functional>
#	include <future>
#	include <memory>
#	include <mutex>
#	include <optional>
#	include <stdexcept>
#	include <unordered_set>

namespace
{
	using json = nlohmann::json;

	// Main thread only: the only features toggle may switch back on. One off for any other
	// reason was never loaded, or turned itself off during boot, and must stay off.
	std::unordered_set<Feature*> g_toggledOffFeatures;

	// Current render frame, used as a coarse "enqueued at" stamp so callers can poll
	// inspect(kind=state) until frame_count advances past it (i.e. a queued main-thread
	/**
	 * @brief Retrieves the current render frame count.
	 *
	 * Safe to call from any thread.
	 *
	 * @return uint The current frame count, or 0 if global state is unavailable.
	 */
	uint EnqueuedFrame()
	{
		return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
	}

	// Shared C-ABI handler body. The whole request — parse, dispatch, dump — is wrapped
	// so NO exception ever crosses the DLL boundary, and a_write is called exactly once.
	// `a_build` is a plain function pointer (no captures) so this composes with the
	/**
	 * @brief Wraps a DevBench tool handler to safely marshal exceptions into JSON error responses.
	 *
	 * Parses JSON arguments from the input string, invokes the builder function, and writes
	 * the resulting JSON response to the sink via the provided callback. All exceptions are
	 * caught and converted to standardized JSON error objects to prevent C++ exceptions from
	 * crossing the DLL boundary.
	 *
	 * @param a_tool Registered tool name, recorded as the last request for the Developer Tools panel.
	 * @param a_build Function that builds a JSON response from parsed request arguments.
	 * @param a_argsJson JSON-formatted request arguments as a string; null or empty string
	 *                   defaults to an empty JSON object.
	 * @param a_sink Opaque destination handle passed to the write callback.
	 * @param a_write Callback function invoked exactly once to write the serialized JSON response.
	 */
	std::mutex g_lastRequestMutex;
	std::optional<DevBenchBridge::Request> g_lastRequest;

	// Exception text can hold ANSI-code-page bytes; a strict dump would throw past the C ABI.
	std::string DumpForDevBench(const json& a_json)
	{
		return a_json.dump(-1, ' ', false, json::error_handler_t::replace);
	}

	void RunHandler(const char* a_tool, json (*a_build)(const json&), const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		{
			std::scoped_lock lock(g_lastRequestMutex);
			g_lastRequest = DevBenchBridge::Request{ a_tool, std::filesystem::file_time_type::clock::now() };
		}
		json out;
		try {
			json args = json::object();
			if (a_argsJson && *a_argsJson)
				args = json::parse(a_argsJson);  // throws on malformed input
			if (!args.is_object())
				throw std::runtime_error("arguments must be a JSON object");
			out = a_build(args);
		} catch (const std::exception& e) {
			out = json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			out = json{ { "error", "unknown handler error" } };
		}
		const std::string dumped = DumpForDevBench(out);
		a_write(a_sink, dumped.c_str());
	}

	// Run a task on the main thread and return its result. Bridge handlers run on devbench's
	// listener thread; work that touches state the render/UI thread mutates (A/B fields, JSON
	// snapshots, feature settings, capture triggers) must marshal or it races. Blocks the
	// handler briefly, bounded so a stalled main thread (e.g. mid-load) can't hang it.
	//
	// The body may have SIDE EFFECTS (set/reset apply settings; capture triggers a frame), so a
	// `cancelled` flag is checked at task entry: if we already gave up waiting, the task skips
	// the body rather than mutating state after we reported a timeout. shared_ptr state so a
	// task that runs after we return doesn't dangle. (Best-effort: a task that starts exactly at
	/**
	 * @brief Executes a callable on the main thread and waits for its result.
	 *
	 * Schedules the callable to run on the main thread via SKSE's task interface with a 5-second
	 * timeout. If the timeout elapses, sets an internal flag to prevent delayed side effects.
	 *
	 * @param a_run Callable that returns a JSON result.
	 * @return The JSON result from `a_run()`, or an error JSON object if the task interface is
	 * unavailable, execution times out, or an exception is thrown.
	 */
	json RunOnMainThread(std::function<json()> a_run)
	{
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		auto prom = std::make_shared<std::promise<json>>();
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		auto fut = prom->get_future();
		task->AddTask([prom, cancelled, run = std::move(a_run)]() {
			if (cancelled->load(std::memory_order_acquire))
				return;  // handler already timed out and returned — don't run a side-effecting body late
			try {
				prom->set_value(run());
			} catch (const std::exception& e) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", e.what() } });
			} catch (...) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", "non-std exception" } });
			}
		});
		if (fut.wait_for(std::chrono::milliseconds(5000)) != std::future_status::ready) {
			cancelled->store(true, std::memory_order_release);
			return json{ { "error", "main thread did not run within 5000ms (mid-load?)" } };
		}
		return fut.get();
	}

	// ---- feature: list / get / set / reset / toggle -----------------------------------

	// Build one feature entry, including restart-gated metadata so `list` answers
	/**
	 * @brief Constructs a JSON object describing a feature's state and any pending restart-required changes.
	 *
	 * Includes feature metadata (name, version, category, load state, etc.) and, if the feature
	 * has restart-required fields, an array of those fields with their pending status determined
	 * by comparing boot values against current live settings.
	 *
	 * @return json Feature entry with metadata and optional restart fields array.
	 */
	json FeatureEntry(Feature* f)
	{
		json entry{
			{ "name", f->GetName() },
			{ "shortName", f->GetShortName() },
			{ "loaded", f->loaded },
			{ "version", f->version },
			{ "category", std::string(f->GetCategory()) },
			{ "isCore", f->IsCore() },
			{ "inMenu", f->IsInMenu() },
		};

		const auto fields = f->GetRestartRequiredFields();
		if (!fields.empty()) {
			json restartFields = json::array();
			const auto* liveBase = reinterpret_cast<const unsigned char*>(f->GetSettingsBlob());
			const size_t liveSize = f->GetSettingsBlobSize();
			for (const auto& field : fields) {
				bool pending = false;
				// Compare against remaining bytes (not offset+size, which can overflow and turn
				// a bad metadata entry into an out-of-bounds memcmp).
				if (liveBase && field.jsonKey && field.size != 0 &&
					field.offset <= liveSize && field.size <= liveSize - field.offset) {
					const void* boot = f->GetBootValue(field.jsonKey);
					if (boot && std::memcmp(boot, liveBase + field.offset, field.size) != 0)
						pending = true;
				}
				restartFields.push_back(json{
					{ "key", field.jsonKey ? field.jsonKey : "" },
					{ "label", field.label ? field.label : "" },
					{ "pending", pending },
				});
			}
			entry["restartFields"] = restartFields;
		}
		return entry;
	}

	/**
	 * @brief Dispatches feature management operations (list, get, set, reset, toggle).
	 *
	 * Validates parameters and executes the requested feature operation, returning
	 * success or error details in JSON format.
	 *
	 * @param a_args JSON object specifying the action and operation parameters.
	 * @return JSON object containing the operation result or error information.
	 */
	json BuildFeatureResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("list"));

		if (action == "list") {
			// Marshal: FeatureEntry reads Feature::loaded and restart-gated settings bytes that
			// main-thread toggles / settings-loads mutate.
			return RunOnMainThread([]() {
				// One guard for the whole listing: FeatureEntry diffs live settings bytes against
				// boot values, which a scene override would otherwise report as a pending restart.
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json out = json::array();
				for (auto* f : Feature::GetFeatureList())
					out.push_back(FeatureEntry(f));
				return out;
			});
		}

		const std::string shortName = a_args.value("shortName", std::string{});

		if (action == "toggle") {
			// Match over the full feature list (NOT FindFeatureByShortName, which only
			// matches *loaded* features — that makes toggle one-way: you could disable a
			// feature but never re-enable it).
			Feature* target = nullptr;
			if (!shortName.empty()) {
				for (auto* f : Feature::GetFeatureList()) {
					if (f->GetShortName() == shortName) {
						target = f;
						break;
					}
				}
			}
			if (!target)
				return json{ { "error", "unknown or missing shortName" }, { "shortName", shortName } };
			if (target->IsAlwaysEnabled())
				return json{ { "error", "feature is always enabled" }, { "shortName", shortName } };
			auto* task = SKSE::GetTaskInterface();
			if (!task)
				return json{ { "error", "SKSE task interface unavailable" }, { "shortName", shortName } };
			const uint frame = EnqueuedFrame();
			// If `enabled` is omitted we flip the CURRENT value — but that read must happen on
			// the main thread INSIDE the task: computing !target->loaded here on the listener
			// thread lets concurrent toggles all observe the same stale value and enqueue
			// identical results. With an explicit `enabled`, apply it verbatim.
			// Threading contract: Feature::loaded is a public flag the render pipeline reads
			// per-frame via ForEachLoadedFeature without synchronization, hot-toggled by direct
			// assignment — touch it ONLY on the main thread. The applied value is reported via
			// the communityshaders.feature.changed event (authoritative; the response can't know an
			// implicit flip's result synchronously).
			const bool hasExplicit = a_args.contains("enabled");
			const bool explicitVal = a_args.value("enabled", false);
			task->AddTask([target, hasExplicit, explicitVal, shortName]() {
				const bool applied = hasExplicit ? explicitVal : !target->loaded;
				if (applied && !target->loaded && !g_toggledOffFeatures.contains(target))
					return;
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				if (target->loaded && !applied)
					g_toggledOffFeatures.insert(target);
				target->loaded = applied;
				globals::shaderCache->ResetActiveShaderTracking();
				if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
					const std::string payload = DumpForDevBench(json{ { "shortName", shortName }, { "enabled", applied } });
					dvb->EmitEvent("communityshaders.feature.changed", payload.c_str());
				}
			});
			json r{ { "action", "toggle" }, { "shortName", shortName }, { "queued", true }, { "enqueued_at_frame", frame } };
			if (hasExplicit)
				r["requested"] = explicitVal;  // implicit flip's result arrives via the event
			return r;
		}

		if (shortName.empty())
			return json{ { "error", "missing required parameter 'shortName'" }, { "action", action } };

		// get / set / reset operate on a loaded feature. FindFeatureByShortName filters on
		// Feature::loaded, which queued toggle tasks mutate on the main thread — so resolve the
		// target INSIDE the main-thread path for each action, never on the listener thread.

		if (action == "get") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json blob;
				feature->SaveSettings(blob);
				return blob;
			});
		}

		// set / reset resolve + apply on the main thread and report the real outcome: an invalid
		// shortName must NOT come back as a fake success. Synchronous (LoadSettings is fast), so
		// the lookup race is avoided AND the caller learns whether the mutation actually applied.
		if (action == "set") {
			if (!a_args.contains("settings") || !a_args["settings"].is_object())
				return json{ { "error", "missing required object parameter 'settings'" } };
			json blob = a_args["settings"];
			return RunOnMainThread([blob, shortName]() mutable -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				try {
					feature->LoadSettings(blob);
					logger::info("DevBenchBridge: feature(set, {}) applied", shortName);
					return json{ { "action", "set" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "LoadSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		if (action == "reset") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				try {
					feature->RestoreDefaultSettings();
					logger::info("DevBenchBridge: feature(reset, {}) applied", shortName);
					return json{ { "action", "reset" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "RestoreDefaultSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		return json{ { "error", "unknown action (list|get|set|reset|toggle)" }, { "action", action } };
	}

	/**
	 * @brief Handles feature-related DevBench tool requests.
	 *
	 * Routes feature operations (list, get, set, reset, toggle) through the standard
	 * handler wrapper to ensure exceptions do not cross the DLL boundary and exactly
	 * one response is written to the output sink.
	 */
	void FeatureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.feature", &BuildFeatureResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds inspection data for the specified kind query (state, profiler, or shader cache).
	 *
	 * @param a_args JSON object containing the inspection query; must include a required `kind` field.
	 *               Optional `filter` parameter narrows profiler results to entries whose name contains the filter string.
	 * @return JSON object with the requested inspection data, or an error object if `kind` is missing or unsupported.
	 *         For `kind="state"`, includes plugin name and frame count.
	 *         For `kind="profiler"`, includes GPU/CPU timing statistics and per-pass history samples.
	 *         For `kind="shadercache"`, includes compilation status and task/failure counts.
	 */

	json BuildInspectResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };

		if (kind == "state") {
			return json{
				{ "plugin", "CommunityShaders" },
				{ "frame_count", EnqueuedFrame() },
			};
		}
		if (kind == "profiler") {
			const std::string filter = a_args.value("filter", std::string{});
			return RunOnMainThread([filter]() -> json {
				auto* profiler = globals::profiler;
				if (!profiler)
					return json{ { "error", "profiler unavailable" } };
				profiler->KeepActive(3600);
				json passes = json::array();
				for (const auto& r : profiler->GetStatistics()) {
					if (!r.valid)
						continue;
					if (!filter.empty() && r.name.find(filter) == std::string::npos)
						continue;
					json entry{
						{ "name", r.name },
						{ "gpuMs", r.gpuTimeMs },
						{ "gpuAvgMs", r.avgMs },
						{ "gpuP95Ms", r.p95Ms },
						{ "gpuP99Ms", r.p99Ms },
						{ "cpuMs", r.cpuTimeMs },
						{ "cpuAvgMs", r.cpuAvgMs },
					};
					json hist = json::array();
					for (uint32_t i = 0; i < r.historyCount; ++i)
						hist.push_back(r.GetHistorySample(i));
					entry["gpuHistory"] = hist;
					passes.push_back(entry);
				}
				const auto frame = profiler->GetFrameStats();
				return json{
					{ "frame", {
								   { "ms", frame.lastMs },
								   { "avgMs", frame.avgMs },
								   { "p95Ms", frame.p95Ms },
								   { "p99Ms", frame.p99Ms },
								   { "samples", frame.count },
								   { "frameGeneration", globals::features::upscaling.IsFrameGenerationActive() },
							   } },
					{ "totalGpuMs", profiler->GetTotalTimeMs() },
					{ "totalCpuMs", profiler->GetCpuTotalTimeMs() },
					{ "frame_count", EnqueuedFrame() },
					{ "passes", passes },
				};
			});
		}
		if (kind == "shadercache") {
			// Built from thread-safe ShaderCache accessors. Poll completedTasks against a
			// pre-deploy snapshot to know a hot-reloaded shader finished; a rising
			// failedTasks / currentFailedCount surfaces an otherwise-invisible failed compile.
			auto* cache = globals::shaderCache;
			if (!cache)
				return json{ { "error", "shader cache unavailable" } };
			// A changed total means matrix work began while standalonePending was read, so idle can't be claimed.
			const uint64_t totalBefore = cache->GetTotalTasks();
			const bool compiling = cache->IsCompiling();
			const uint32_t standalonePending = cache->GetStandalonePending();
			const uint64_t totalTasks = cache->GetTotalTasks();
			return json{
				{ "compiling", compiling || totalTasks != totalBefore },
				{ "standalonePending", standalonePending },
				{ "completedTasks", cache->GetCompletedTasks() },
				{ "totalTasks", totalTasks },
				{ "failedTasks", cache->GetFailedTasks() },
				{ "currentFailedCount", cache->GetCurrentFailedCount() },
				{ "frame_count", EnqueuedFrame() },
			};
		}
		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "state", "shadercache", "profiler" }) } };
	}

	/**
	 * @brief Handles DevBench inspection requests for plugin state, profiler metrics, and shader cache status.
	 */
	void InspectToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.inspect", &BuildInspectResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Dispatches shader cache operations (clear or deleteDisk) to the main thread.
	 *
	 * Validates that the shader cache and task interface are available, then enqueues
	 * the requested operation on the main thread. Returns immediately with a queued status
	 * or an error if preconditions are not met.
	 *
	 * @param a_args JSON object containing an optional "action" field ("clear" or "deleteDisk").
	 * @return JSON object with `{ action, queued, enqueued_at_frame, note }` on success,
	 *         or `{ error, ... }` if the shader cache is unavailable, task interface is unavailable,
	 *         or action is unrecognized.
	 */

	json BuildShadercacheResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		auto* cache = globals::shaderCache;
		if (!cache)
			return json{ { "error", "shader cache unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// Mutating cache ops touch the live ShaderCache (and, for deleteDisk, the filesystem)
		// — marshal to the main thread. Recompiles are observable via inspect(kind=shadercache)
		// + the communityshaders.shaderRecompiled event. NOTE clear vs deleteDisk: clear only drops
		// the in-memory maps, so with the disk cache enabled shaders reload from the shader store
		// rather than recompiling — only deleteDisk guarantees a cold recompile.
		if (action == "clear") {
			task->AddTask([cache]() { cache->Clear(); });
			return json{ { "action", "clear" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "in-memory cache dropped; shaders reload from the disk cache if present, else recompile (use deleteDisk to force a cold recompile)" } };
		}
		if (action == "deleteDisk") {
			// Delete on disk AND drop the in-memory cache — otherwise existing variants keep
			// serving from memory and the promised full recompile never happens (mirrors
			// PerformClearShaderCache and the ShaderCache invalidation path).
			task->AddTask([cache]() {
				cache->DeleteDiskCache();
				cache->Clear();
			});
			return json{ { "action", "deleteDisk" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "on-disk + in-memory shader cache cleared; a full recompile follows (cold-compile benchmark)" } };
		}
		return json{ { "error", "unknown action (clear|deleteDisk)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench requests for shader cache operations.
	 */
	void ShadercacheToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.shadercache", &BuildShadercacheResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for a capture request.
	 *
	 * Processes RenderDoc or screenshot capture operations based on the `kind` parameter.
	 * Validates feature availability and queues the capture on the main thread.
	 *
	 * @param a_args JSON object containing `kind` (required) and optional `frames` for RenderDoc.
	 * @return JSON response indicating queued state or error details.
	 */

	json BuildCaptureResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };
		const uint frame = EnqueuedFrame();

		if (kind == "renderdoc") {
			uint32_t frameCount = 1;
			if (a_args.contains("frames") && a_args["frames"].is_number())
				frameCount = static_cast<uint32_t>(std::clamp(a_args["frames"].get<int>(), 1, 120));
			// All on the main thread: Feature::loaded is mutated by queued toggle tasks there,
			// and TriggerCapture invalidates RenderDoc's non-atomic capture-list cache the
			// UI/render thread reads.
			return RunOnMainThread([frameCount, frame]() -> json {
				auto* renderDoc = &globals::features::renderDoc;
				if (!globals::features::developerTools.loaded)
					return json{ { "error", "Developer Tools feature is not loaded" }, { "hint", "communityshaders.feature(action='list') shows DeveloperTools.loaded" } };
				if (!renderDoc->IsAvailable())
					return json{ { "error", "RenderDoc API not available — attach RenderDoc or load the in-app DLL" } };
				if (frameCount == 1)
					renderDoc->TriggerCapture();
				else
					renderDoc->TriggerMultiFrameCapture(frameCount);
				return json{ { "queued", true }, { "kind", "renderdoc" }, { "frames", frameCount }, { "enqueued_at_frame", frame } };
			});
		}

		if (kind == "screenshot") {
			// loaded read on the main thread (toggle tasks mutate it); the request flag is atomic.
			return RunOnMainThread([frame]() -> json {
				auto* shot = &globals::features::screenshotFeature;
				if (!shot->loaded)
					return json{ { "error", "Screenshot feature is not loaded" } };
				shot->captureRequested.store(true, std::memory_order_release);
				return json{ { "queued", true }, { "kind", "screenshot" }, { "enqueued_at_frame", frame } };
			});
		}

		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "renderdoc", "screenshot" }) } };
	}

	/**
	 * @brief Processes capture requests for RenderDoc and screenshot operations.
	 *
	 * DevBench tool handler that triggers RenderDoc frame captures or screenshot
	 * captures based on the provided `kind` parameter.
	 */
	void CaptureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.capture", &BuildCaptureResult, a_argsJson, a_sink, a_write);
	}

	// ---- nvperf: status / metrics / capture / cancel / result ---------------------------

	const char* CaptureStateName(GpuCounters::CaptureState a_state)
	{
		switch (a_state) {
		case GpuCounters::CaptureState::Waiting:
			return "waiting";
		case GpuCounters::CaptureState::Capturing:
			return "capturing";
		case GpuCounters::CaptureState::Decoding:
			return "decoding";
		case GpuCounters::CaptureState::Done:
			return "done";
		case GpuCounters::CaptureState::Failed:
			return "failed";
		default:
			return "idle";
		}
	}

	json StatusJson(const GpuCounters::Status& a_status)
	{
		return json{ { "state", CaptureStateName(a_status.state) }, { "captureId", a_status.captureId }, { "sample", a_status.sample },
			{ "samples", a_status.samples }, { "pass", a_status.pass }, { "passes", a_status.passes }, { "error", a_status.error } };
	}

	json MetricJson(const GpuCounters::MetricRequest& a_metric)
	{
		return json{ { "metric", GpuCounters::FormatMetric(a_metric) }, { "label", GpuCounters::MetricLabel(a_metric) } };
	}

	/**
	 * @brief Serializes a capture result: the per-filter summary always, every range of every sample on request.
	 *
	 * Summary values are per frame and keyed by metric label, perSample holds them per sample; a value no replay pass completed is null.
	 */
	json CaptureResultJson(const GpuCounters::CaptureResult& a_result, bool a_detail)
	{
		json metrics = json::array();
		std::vector<std::string> labels;
		for (const auto& metric : a_result.metrics) {
			metrics.push_back(MetricJson(metric));
			labels.push_back(GpuCounters::MetricLabel(metric));
		}
		json unsupported = json::array();
		for (const auto& metric : a_result.unsupportedMetrics)
			unsupported.push_back(MetricJson(metric));
		const auto number = [](double a_value) { return std::isnan(a_value) ? json(nullptr) : json(a_value); };
		const auto values = [&](const std::vector<double>& a_values) {
			json out = json::object();
			for (std::size_t m = 0; m < labels.size() && m < a_values.size(); ++m)
				out[labels[m]] = number(a_values[m]);
			return out;
		};
		const auto perSample = [&](const std::vector<std::vector<double>>& a_series) {
			json out = json::object();
			for (std::size_t m = 0; m < labels.size() && m < a_series.size(); ++m) {
				json column = json::array();
				for (const double value : a_series[m])
					column.push_back(number(value));
				out[labels[m]] = std::move(column);
			}
			return out;
		};
		json summary = json::array();
		for (const auto& entry : a_result.summary)
			summary.push_back(json{ { "range", entry.name }, { "perFrame", entry.occurrencesPerFrame }, { "incomplete", entry.incomplete },
				{ "values", values(entry.values) }, { "perSample", perSample(entry.perSample) } });
		json out{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error }, { "chip", a_result.chipName },
			{ "startFrame", a_result.startFrame }, { "endFrame", a_result.endFrame }, { "samples", a_result.samples },
			{ "passesPerSample", a_result.passesPerSample }, { "droppedRanges", a_result.droppedRanges },
			{ "droppedTraceBytes", a_result.droppedTraceBytes }, { "ranges", a_result.ranges }, { "metrics", std::move(metrics) },
			{ "unsupportedMetrics", std::move(unsupported) }, { "summary", std::move(summary) }, { "csvPath", Util::PathHelpers::ToUtf8(a_result.csvPath) } };
		if (a_detail) {
			json ranges = json::array();
			for (const auto& range : a_result.rangeResults)
				ranges.push_back(json{ { "sample", range.sample }, { "range", range.name }, { "path", range.path }, { "occurrence", range.occurrence },
					{ "values", values(range.values) } });
			out["rangeResults"] = std::move(ranges);
		}
		return out;
	}

	/**
	 * @brief Builds the response of the communityshaders.nvperf tool.
	 *
	 * Captures run over the next frames on the render thread, so `capture` only queues one and returns its id; poll
	 * `result` (or wait for the communityshaders.nvperf.completed event) for its counters. No call here touches the
	 * immediate context, so none marshals to the main thread.
	 */
	json BuildNvPerfResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };

		if (action == "status") {
			GpuCounters::Probe();
			const auto device = GpuCounters::GetDeviceInfo();
			return json{ { "built", device.built }, { "available", device.available }, { "gpuSupported", device.gpuSupported },
				{ "backend", device.backend }, { "device", device.deviceName }, { "chip", device.chipName }, { "deviceError", device.error },
				{ "library", Util::PathHelpers::ToUtf8(device.libraryPath) }, { "capture", StatusJson(GpuCounters::GetStatus()) } };
		}

		if (action == "metrics") {
			json metrics = json::array();
			for (const auto& metric : GpuCounters::DefaultMetrics())
				metrics.push_back(MetricJson(metric));
			return json{ { "defaults", std::move(metrics) },
				{ "kinds", json::array({ "counter", "ratio", "throughput", "active", "elapsed", "percycle" }) } };
		}

		if (action == "capture") {
			GpuCounters::CaptureConfiguration configuration;
			if (a_args.contains("metrics")) {
				if (!a_args["metrics"].is_array())
					return json{ { "error", "metrics must be an array of \"name[:kind]\" strings" } };
				for (const auto& entry : a_args["metrics"]) {
					if (!entry.is_string())
						return json{ { "error", "metrics must be an array of \"name[:kind]\" strings" } };
					GpuCounters::MetricRequest metric;
					std::string error;
					if (!GpuCounters::ParseMetric(entry.get<std::string>(), metric, error))
						return json{ { "error", error } };
					configuration.metrics.push_back(std::move(metric));
				}
			}
			if (a_args.contains("ranges")) {
				if (!a_args["ranges"].is_array())
					return json{ { "error", "ranges must be an array of strings" } };
				for (const auto& entry : a_args["ranges"]) {
					if (!entry.is_string() || entry.get<std::string>().empty())
						return json{ { "error", "ranges must be an array of non-empty strings" } };
					configuration.ranges.push_back(entry.get<std::string>());
				}
			}
			configuration.samples = a_args.value("samples", 1u);
			configuration.delayFrames = a_args.value("delayFrames", 0u);
			configuration.nestingLevels = static_cast<std::uint16_t>(std::clamp(a_args.value("nestingLevels", 1u), 0u, 0xFFFFu));
			std::uint64_t captureId = 0;
			std::string error;
			if (!GpuCounters::RequestCapture(configuration, captureId, error))
				return json{ { "error", error } };
			return json{ { "queued", true }, { "captureId", captureId }, { "enqueued_at_frame", EnqueuedFrame() } };
		}

		if (action == "cancel") {
			GpuCounters::CancelCapture();
			return json{ { "cancelRequested", true }, { "capture", StatusJson(GpuCounters::GetStatus()) } };
		}

		if (action == "result") {
			const auto status = GpuCounters::GetStatus();
			const auto result = GpuCounters::LatestResult();
			const std::uint64_t wanted = a_args.value("captureId", result ? result->id : status.captureId);
			if (result && result->id == wanted)
				return CaptureResultJson(*result, a_args.value("detail", false));
			if (status.captureId == wanted && wanted)
				return json{ { "pending", true }, { "capture", StatusJson(status) } };
			return json{ { "error", "no such capture" }, { "captureId", wanted } };
		}

		return json{ { "error", "unknown action (status|metrics|capture|cancel|result)" }, { "action", action } };
	}

	void NvPerfToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.nvperf", &BuildNvPerfResult, a_argsJson, a_sink, a_write);
	}

	// ---- frames: start / stop / status / read --------------------------------------------

	constexpr double kMsRounding = 1e4;  // 4 decimals keeps a 10 s window around 60 KB

	/** @brief Serializes the recorder state without the frames. */
	json FrameStatusJson(const FrameRecorder::Status& a_status)
	{
		return json{ { "id", a_status.id }, { "recording", a_status.recording }, { "frames", a_status.frames }, { "full", a_status.full } };
	}

	/** @brief Rounds a duration to kMsRounding precision. */
	json RoundedMs(double a_ms)
	{
		return json(std::round(a_ms * kMsRounding) / kMsRounding);
	}

	/** @brief Serializes a recording as one array per column, one entry per frame. */
	json RecordingJson(const FrameRecorder::Recording& a_recording)
	{
		json frameMs = json::array(), threadCpu = json::array(), processCpu = json::array(), frameGeneration = json::array();
		for (const auto& frame : a_recording.frames) {
			frameMs.push_back(RoundedMs(frame.frameMs));
			threadCpu.push_back(RoundedMs(frame.presentThreadCpuMs));
			processCpu.push_back(RoundedMs(frame.processCpuMs));
			frameGeneration.push_back(frame.frameGeneration);
		}
		auto out = FrameStatusJson({ .id = a_recording.id, .recording = a_recording.recording, .full = a_recording.full, .frames = a_recording.frames.size() });
		out["tscHz"] = a_recording.tscHz;
		out["presentThreadId"] = a_recording.presentThreadId;
		out["columns"] = json{ { "frameMs", std::move(frameMs) }, { "presentThreadCpuMs", std::move(threadCpu) },
			{ "processCpuMs", std::move(processCpu) }, { "frameGeneration", std::move(frameGeneration) } };
		return out;
	}

	/**
	 * @brief Builds the response of the communityshaders.frames tool.
	 *
	 * Start and stop take effect at the next Present on the render thread; nothing here touches game state, so none
	 * marshals to the main thread.
	 */
	json BuildFramesResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action == "start") {
			std::uint64_t id = 0;
			std::string error;
			if (!FrameRecorder::Start(id, error))
				return json{ { "error", error } };
			return json{ { "id", id } };
		}
		if (action == "stop") {
			FrameRecorder::Stop();
			return FrameStatusJson(FrameRecorder::GetStatus());
		}
		if (action == "status")
			return FrameStatusJson(FrameRecorder::GetStatus());
		if (action == "read")
			return RecordingJson(*FrameRecorder::Read());
		return json{ { "error", "unknown action (start|stop|status|read)" }, { "action", action } };
	}

	/** @brief DevBench entry point of the communityshaders.frames tool. */
	void FramesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.frames", &BuildFramesResult, a_argsJson, a_sink, a_write);
	}

	const char* TraceStateName(GpuCounters::Trace::State a_state)
	{
		switch (a_state) {
		case GpuCounters::Trace::State::Running:
			return "running";
		case GpuCounters::Trace::State::Done:
			return "done";
		case GpuCounters::Trace::State::Failed:
			return "failed";
		default:
			return "idle";
		}
	}

	/**
	 * @brief The trace tool (GpuCountersTrace.h): a template's captures or timestamp samples run to one report. templates: their names
	 * and descriptions. start: a template by name, or "templateJson" (an object in a template file's form, which may extend a known
	 * one), with "label" and an optional "baseline" report label. status: the running trace's progress. result: the latest report
	 * (or a saved one by "label") as its JSON, and its text. cancel.
	 */
	json BuildTraceResult(const json& a_args)
	{
		namespace T = GpuCounters::Trace;
		const std::string action = a_args.value("action", std::string{});
		if (action == "templates") {
			json out = json::array();
			for (const auto& t : T::Templates())
				out.push_back({ { "name", t.name }, { "description", t.description }, { "source", t.source.string() } });
			return json{ { "templates", out } };
		}
		if (action == "start") {
			std::string error;
			const std::string label = a_args.value("label", std::string{});
			const std::string baseline = a_args.value("baseline", std::string{});
			bool started = false;
			if (a_args.contains("templateJson"))
				started = T::StartInline(a_args["templateJson"].is_string() ? a_args["templateJson"].get<std::string>() : a_args["templateJson"].dump(), label, baseline,
					error);
			else
				started = T::Start(a_args.value("template", std::string{}), label, baseline, error);
			if (!started)
				return json{ { "error", error } };
			return json{ { "started", true }, { "label", label }, { "enqueued_at_frame", EnqueuedFrame() } };
		}
		if (action == "status") {
			const auto status = T::GetStatus();
			return json{ { "state", TraceStateName(status.state) }, { "template", status.templateName }, { "label", status.label }, { "capture", status.capture },
				{ "captures", status.captures }, { "phase", status.phase }, { "error", status.error } };
		}
		if (action == "result") {
			std::shared_ptr<const T::Report> report;
			std::string error;
			if (const auto label = a_args.value("label", std::string{}); !label.empty())
				report = T::LoadReport(label, error);
			else
				report = T::Latest();
			if (!report)
				return json{ { "error", error.empty() ? "no report" : error } };
			return json{ { "report", json::parse(T::ReportToJson(*report), nullptr, false) }, { "text", T::FormatReport(*report) } };
		}
		if (action == "cancel") {
			T::Cancel();
			return json{ { "cancelled", true } };
		}
		return json{ { "error", "unknown action (templates|start|status|result|cancel)" }, { "action", action } };
	}

	void TraceToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.trace", &BuildTraceResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief The render graph's pipeline hot reload (docs/development/dclf-hot-reload.md). reload: every live pipeline built again
	 * from the shader files as they are now ("file": only those built from it; "force": publish even unchanged ones). status: the
	 * registry's generation (moves when a reload publishes new versions), the adopted generation (moves when the frame revision that
	 * carries it adopts the rebuilt graphs) and the last finished reload's counts and first errors.
	 */
	json BuildPipelinesResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		auto* registry = RenderGraphRuntime::PipelineRegistry();
		if (!registry)
			return json{ { "error", "no pipeline registry (the render graph is not running)" } };
		if (action == "reload") {
			const auto before = registry->LastReload().serial;
			RenderGraphRuntime::RequestShaderReload(a_args.value("file", std::string{}), a_args.value("force", false));
			return json{ { "queued", true }, { "reloadSerialBefore", before }, { "generationBefore", registry->Generation() } };
		}
		if (action == "status") {
			const auto reload = registry->LastReload();
			return json{ { "generation", registry->Generation() }, { "adoptedGeneration", RenderGraph::PipelineVersions::Adopted() },
				{ "sourcesGeneration", registry->SourcesGeneration() }, { "entries", registry->EntryCount() },
				{ "lastReload", { { "serial", reload.serial }, { "entries", reload.entries }, { "rebuilt", reload.rebuilt }, { "failed", reload.failed },
									{ "unchanged", reload.unchanged }, { "generation", reload.generation }, { "seconds", reload.seconds }, { "errors", reload.errors } } } };
		}
		return json{ { "error", "unknown action (reload|status)" }, { "action", action } };
	}

	void PipelinesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.pipelines", &BuildPipelinesResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief The render graph's persistent schedule (docs/development/render-graph-schedule.md). enable/disable: the graph traces its
	 * schedule while this tool or the menu's schedule window wants it. json: the snapshot (ScheduleTraceToJson). text: one executable's
	 * (label) or every executable's ScheduleTraceToText.
	 */
	json BuildScheduleResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action == "enable" || action == "disable") {
			RenderGraphSchedule::SetTracing(RenderGraphSchedule::Requester::DevBench, action == "enable");
			return json{ { "action", action }, { "tracing", RenderGraphSchedule::TracingEnabled() }, { "enqueued_at_frame", EnqueuedFrame() } };
		}
		if (action == "json" || action == "text") {
			const auto snapshot = RenderGraphSchedule::Snapshot();
			if (!snapshot)
				return json{ { "error", "no schedule snapshot (tracing off, no render graph, or no frame traced yet): run action=enable and wait a frame" },
					{ "tracing", RenderGraphSchedule::TracingEnabled() } };
			if (action == "json")
				return json::parse(org::ScheduleTraceToJson(*snapshot));
			const std::string label = a_args.value("label", std::string{});
			std::string text;
			json labels = json::array();
			for (const auto& executable : snapshot->executables) {
				if (!executable)
					continue;
				labels.push_back(executable->label);
				if (label.empty() || executable->label == label) {
					text += org::ScheduleTraceToText(*executable);
					text += '\n';
				}
			}
			if (text.empty())
				return json{ { "error", "no executable with that label" }, { "label", label }, { "labels", labels } };
			return json{ { "labels", labels }, { "text", text } };
		}
		return json{ { "error", "unknown action (enable|disable|json|text)" }, { "action", action } };
	}

	void ScheduleToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.schedule", &BuildScheduleResult, a_argsJson, a_sink, a_write);
	}

	/** @brief Test commands by their cs-test step names (src/Testing/Testing.h), queued for the next Present. */
	json BuildDclfResult(const json& a_args)
	{
		const std::string command = a_args.value("command", std::string{});
		if (command.empty())
			return json{ { "error", "no command" } };
		Testing::QueueCommandLine(command);
		return json{ { "queued", command }, { "enqueued_at_frame", EnqueuedFrame() } };
	}

	void DclfToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.dclf", &BuildDclfResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for global settings operations.
	 *
	 * Enqueues a main-thread task to perform the specified action on the global Community Shaders
	 * configuration. Returns immediately with queuing status and frame information.
	 *
	 * @param a_args JSON object containing an "action" field: `save`, `load`, or `reset`.
	 * @return JSON object with `action`, `queued`, and `enqueued_at_frame` on success;
	 *         `error` and optionally `action` on validation failure.
	 */

	json BuildSettingsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };
		auto* state = globals::state;
		if (!state)
			return json{ { "error", "State singleton unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// State::Save/Load read and write the on-disk USER config and touch every feature's
		// settings; both must run on the main thread for the same reason feature(set) does.
		// Contain failures inside the task: RunHandler's guard no longer applies once this runs
		// on SKSE's queue, so a malformed config / Save|Load throw would unwind on the game
		// thread after we already replied "queued". Degrade to a logged error instead.
		if (action == "save") {
			task->AddTask([state]() {
				try {
					state->Save();
					logger::info("DevBenchBridge: settings(save) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(save) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(save) failed (unknown)");
				}
			});
			return json{ { "action", "save" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "load") {
			task->AddTask([state]() {
				try {
					state->Load(/*allowReload=*/true);
					logger::info("DevBenchBridge: settings(load) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(load) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(load) failed (unknown)");
				}
			});
			return json{ { "action", "load" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "reset") {
			// Restore every feature to its defaults, then persist. Mirrors what the UI's
			// global reset does: per-feature RestoreDefaultSettings followed by a Save.
			task->AddTask([state]() {
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				for (auto* f : Feature::GetFeatureList()) {
					try {
						f->RestoreDefaultSettings();
					} catch (const std::exception& e) {
						logger::error("DevBenchBridge: settings(reset) {} threw: {}", f->GetShortName(), e.what());
					} catch (...) {
						logger::error("DevBenchBridge: settings(reset) {} threw (unknown)", f->GetShortName());
					}
				}
				try {
					state->Save();
					logger::info("DevBenchBridge: settings(reset) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(reset) save failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(reset) save failed (unknown)");
				}
			});
			return json{ { "action", "reset" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		return json{ { "error", "unknown action (save|load|reset)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench settings tool requests (save, load, reset).
	 */
	void SettingsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.settings", &BuildSettingsResult, a_argsJson, a_sink, a_write);
	}

	/** @brief Every known dev flag and its value, as {"flags": {name: value}}. */
	json DevFlagsJson()
	{
		json flags = json::object();
		for (const auto& [name, value] : DevFlags::List())
			flags[name] = value;
		return json{ { "flags", std::move(flags) } };
	}

	/**
	 * @brief Builds the response of the communityshaders.devflags tool.
	 *
	 * Flags are atomics read on any thread, so nothing marshals to the main thread.
	 */
	json BuildDevFlagsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{ "list" });
		if (action == "set") {
			const auto flags = a_args.find("flags");
			if (flags == a_args.end() || !flags->is_object())
				return json{ { "error", "set needs flags: {name: bool}" } };
			for (const auto& item : flags->items()) {
				if (!item.value().is_boolean())
					return json{ { "error", "flag values must be booleans" }, { "flag", item.key() } };
			}
			for (const auto& item : flags->items())
				DevFlags::Set(item.key(), item.value().get<bool>());
			return DevFlagsJson();
		}
		if (action == "reset")
			DevFlags::Reset();
		else if (action != "list")
			return json{ { "error", "unknown action (set|list|reset)" }, { "action", action } };
		return DevFlagsJson();
	}

	/** @brief DevBench entry point of the communityshaders.devflags tool. */
	void DevFlagsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.devflags", &BuildDevFlagsResult, a_argsJson, a_sink, a_write);
	}
}

namespace DevBenchBridge
{
	/**
	 * @brief Registers Community Shaders tools with the DevBench API if available.
	 *
	 * Registers tools for feature management, engine state inspection, shader cache control,
	 * frame capture, per-frame timing, settings persistence and dev flags, provided the DevBench interface is available.
	 */
	void Install()
	{
		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (!dvb) {
			logger::info("DevBenchBridge: devbench not present; CS tools not registered");
			return;
		}
		logger::info("DevBenchBridge: devbench build {} present — registering CS tools", dvb->GetBuildNumber());

		// Namespaced tool names — devbench's registry is shared across plugins, so bare
		// names ("feature", "inspect"…) could collide with devbench's own or another mod's.
		// Descriptors preserve the actions/kinds/inputSchema of CS's former embedded server
		// so existing MCP clients keep working under the new prefix.

		static constexpr const char* featureDesc =
			R"({"description":"All Community Shaders graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off. Action-dispatched. list: returns an array of {name,shortName,loaded,version,category,isCore,inMenu}; features with restart-gated settings also include restartFields:[{key,label,pending}]. get: params shortName, returns the SaveSettings blob (null if the feature has no override; set/reset then no-op). set: params shortName, settings (object). reset: params shortName, calls RestoreDefaultSettings. toggle: params shortName, enabled (boolean, OPTIONAL — omit to flip the current loaded state); flips Feature::loaded.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","get","set","reset","toggle"]},"shortName":{"type":"string"},"settings":{"type":"object"},"enabled":{"type":"boolean"}}}})";
		dvb->RegisterTool("communityshaders.feature", featureDesc, &FeatureToolHandler, nullptr);

		static constexpr const char* inspectDesc =
			R"({"description":"Read non-feature Community Shaders engine state. Kind-dispatched; response is a JSON object. kind=state -> {plugin,frame_count}. kind=shadercache -> {compiling,standalonePending (on-demand compiles that compiling does not count),completedTasks,totalTasks,failedTasks,currentFailedCount,frame_count}. kind=profiler -> {frame:{ms,avgMs,p95Ms,p99Ms,samples,frameGeneration} (engine-frame wall clock; presents run ~2x when frameGeneration),totalGpuMs,totalCpuMs,frame_count,passes:[{name,gpuMs,gpuAvgMs,gpuP95Ms,gpuP99Ms,cpuMs,cpuAvgMs,gpuHistory:[...]}]}; optional filter param to match pass names.","readOnly":true,"inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["state","shadercache","profiler"]},"filter":{"type":"string"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.inspect", inspectDesc, &InspectToolHandler, nullptr);

		static constexpr const char* shadercacheDesc =
			R"({"description":"Manage Community Shaders' compiled shader cache. Action-dispatched, fire-and-forget on the main thread. clear: drop the IN-MEMORY cache only; with the disk cache enabled shaders reload from Data/ShaderCache rather than recompiling, so this does NOT guarantee a recompile. deleteDisk: delete the on-disk cache AND drop the in-memory cache, forcing a full cold recompile (use this for compile benchmarks). Watch progress via communityshaders.inspect kind=shadercache and the communityshaders.shaderRecompiled event. Read-only status is communityshaders.inspect kind=shadercache.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["clear","deleteDisk"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.shadercache", shadercacheDesc, &ShadercacheToolHandler, nullptr);

		static constexpr const char* captureDesc =
			R"({"description":"Trigger a frame capture on the next render. Kind-dispatched. kind=renderdoc: RenderDoc multi-frame capture via the in-app API, honors frames (1-120, default 1); RenderDoc must be attached/loaded (check communityshaders.feature list for DeveloperTools.loaded). kind=screenshot: lossless screenshot via the Screenshot feature; frames is ignored. Fire-and-forget — no artifact path is returned synchronously.","inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["renderdoc","screenshot"]},"frames":{"type":"number"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.capture", captureDesc, &CaptureToolHandler, nullptr);

		static constexpr const char* nvperfDesc =
			R"({"description":"NVIDIA Nsight Perf GPU hardware counters per render pass (D3D11; builds with NVPERF_SUPPORT, NVIDIA GPUs only). Ranges are the perf events Community Shaders emits (engine passes need Frame Annotations enabled at startup). Action-dispatched. status -> {built,available,gpuSupported,device,chip,deviceError,library,capture:{state,captureId,sample,samples,pass,passes,error}}. metrics -> {defaults:[{metric,label}],kinds}. capture: optional metrics (array of name[:counter|ratio|throughput|active|elapsed|percycle] strings, default the defaults), ranges (array of names, trailing * = prefix; default every outermost range), samples (1-64, default 1), delayFrames (default 0), nestingLevels (1-8, default 1; each level multiplies the passes) -> {queued,captureId}; runs over the next frames, one profiler pass per frame. cancel: stop the running capture. result: optional captureId (default latest), detail (boolean: include every range of every sample) -> {pending,capture} while running, else {captureId,success,error,chip,startFrame,endFrame,samples,passesPerSample,metrics:[{metric,label}],unsupportedMetrics,summary:[{range,perFrame,incomplete,values:{label:value},perSample:{label:[one value per sample]}}],csvPath}. Summary values are per frame: counters summed (gpu__time_duration in ns), rates weighted by range time. perSample: the same per sample (counters 0 in a sample without the range, rates null). Event communityshaders.nvperf.completed {captureId,success,error} fires when a capture ends.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","metrics","capture","cancel","result"]},"metrics":{"type":"array","items":{"type":"string"}},"ranges":{"type":"array","items":{"type":"string"}},"samples":{"type":"number"},"delayFrames":{"type":"number"},"nestingLevels":{"type":"number"},"captureId":{"type":"number"},"detail":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.nvperf", nvperfDesc, &NvPerfToolHandler, nullptr);
		GpuCounters::SetCompletionCallback([](const GpuCounters::CaptureResult& a_result) {
			if (auto* host = DevBenchAPI::GetDevBenchInterface001()) {
				const std::string payload = DumpForDevBench(json{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error } });
				host->EmitEvent("communityshaders.nvperf.completed", payload.c_str());
			}
		});

		static constexpr const char* framesDesc =
			R"({"description":"Per-frame timings for benchmarks: Present-to-Present frame time, CPU time of the Present thread and of the whole process, frame-generation flag. Idle until started. Action-dispatched. start -> {id} or {error} while a recording is pending or running; recording begins at the next Present and ends at stop or after 16384 frames (full). stop -> {id,recording,frames,full}; takes effect at the next Present, so poll status until recording is false. status -> {id,recording,frames,full}. read -> {id,recording,frames,full,tscHz,presentThreadId,columns:{frameMs,presentThreadCpuMs,processCpuMs,frameGeneration}}: equal-length arrays, one entry per frame, ms rounded to 4 decimals.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status","read"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.frames", framesDesc, &FramesToolHandler, nullptr);

		static constexpr const char* settingsDesc =
			R"({"description":"Save, load, or reset the GLOBAL Community Shaders user configuration (the *.json files in Data/SKSE/Plugins/CommunityShaders). Action-dispatched, all fire-and-forget on the main thread. save: persist current settings (State::Save). load: re-read settings from disk and apply (State::Load). reset: restore every feature to its defaults then persist. Use after communityshaders.feature set/reset to make changes durable, or to roll an A/B session back to the saved baseline.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.settings", settingsDesc, &SettingsToolHandler, nullptr);

		static constexpr const char* devflagsDesc =
			R"({"description":"Named runtime booleans guarding temporary candidate code paths (DEV_FLAG(\"tmp::name\") in C++), for screening a change on and off in one launch. Flags read false until set and reset at every launch. Action-dispatched. set: params flags (object of name -> boolean; all validated before any is applied). list (default): every flag a call site has read or set. reset: every flag false. All return {flags:{name:bool}}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["set","list","reset"]},"flags":{"type":"object","additionalProperties":{"type":"boolean"}}}}})";
		dvb->RegisterTool("communityshaders.devflags", devflagsDesc, &DevFlagsToolHandler, nullptr);

		static constexpr const char* traceDesc =
			R"({"description":"Community Shaders traces (GpuCountersTrace.h): a template run to one report, either NvPerf captures merged or ORG pass timestamps sampled every frame until each range's mean converges (statistical sampler). Action-dispatched. templates -> {templates:[{name,description,source}]}. start: template (name) or templateJson (object in a template file's form: name, extends, source (nvperf|timestamps), ranges, groups, confidence, relativeHalfWidth, absoluteHalfWidthUs, minSamples, maxSamples, settlingFrames, timeoutFrames, samples, repeats, maxRepeats, metricGroups), label (the report's name), baseline (an earlier report's label) -> {started}. status -> {state:idle|running|done|failed,template,label,capture,captures,phase,error}. result: optional label (a saved report; default the latest) -> {report (the .json's content: rows and groups with mean, CI half-width, n_eff, converged, baseline delta), text}. cancel. Timestamp traces see sub-ranges a pass records inside itself (DCLF's shadow views cs.dclf.shadow.view-N, colour parts cs.dclf.colour.*), nested in their pass and out of the total.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["templates","start","status","result","cancel"]},"template":{"type":"string"},"templateJson":{"type":"object"},"label":{"type":"string"},"baseline":{"type":"string"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.trace", traceDesc, &TraceToolHandler, nullptr);

		static constexpr const char* pipelinesDesc =
			R"({"description":"Render graph pipeline hot reload (one registry for every ORG/DCLF pipeline: compute programs, DCLF's draw pipelines, Light Limit Fix's). reload: rebuild every live pipeline from the shader files as they are now (file: only those built from it, e.g. Lighting.hlsl; force: publish even unchanged ones) as new versions; every graph is rebuilt off the render thread and a frame revision adopts them -> {queued,reloadSerialBefore,generationBefore}. status -> {generation (moves when a reload publishes new versions),adoptedGeneration (moves when the frames bind them),sourcesGeneration,entries,lastReload:{serial,entries,rebuilt,failed,unchanged,generation,seconds,errors}}. Wait for lastReload.serial > reloadSerialBefore, then adoptedGeneration >= lastReload.generation (when rebuilt > 0) before measuring.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["reload","status"]},"file":{"type":"string"},"force":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.pipelines", pipelinesDesc, &PipelinesToolHandler, nullptr);

		static constexpr const char* scheduleDesc =
			R"({"description":"The render graph's persistent schedule, explained (docs/development/render-graph-schedule.md): every executable (the whole frame and each epoch) with its batches per queue, passes, each pass's accesses and the barriers before it, and every cross-queue wait with its causes, plus the last frame's submission waits. Action-dispatched. enable: start tracing (the graph traces while this tool or the menu's Render graph schedule window wants it) -> {tracing}; wait a frame before reading. disable: stop this tool's request -> {tracing}. json -> the snapshot as ScheduleTraceToJson writes it ({executables,lastSubmission}). text: optional label (an executable's, e.g. frame or epoch 3; default every executable concatenated) -> {labels,text}. json/text fail with an error while nothing is traced.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["enable","disable","json","text"]},"label":{"type":"string"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.schedule", scheduleDesc, &ScheduleToolHandler, nullptr);

		static constexpr const char* dclfDesc =
			R"({"description":"Test harness commands, run at the next Present: <command>[=<arg>] with a cs-test step name (tools/cs-test/README.md), such as shot=<name>, mark[=label], feature=<ShortName>=0|1, pov=first|third, draw=0|1, signal=<name>, dclf:<toggle>=0|1 (a live DCLF toggle), dclf:cull=<mode>, org:rebuild, org:reload-shaders[=all|=<file>]; any other line is a console command. -> {queued, enqueued_at_frame}","inputSchema":{"type":"object","properties":{"command":{"type":"string"}},"required":["command"]}})";
		dvb->RegisterTool("communityshaders.dclf", dclfDesc, &DclfToolHandler, nullptr);
	}

	std::optional<Request> GetLastRequest()
	{
		std::scoped_lock lock(g_lastRequestMutex);
		return g_lastRequest;
	}
}

#else

namespace DevBenchBridge
{
	/**
 * @brief Registers Community Shaders tools with the DevBench bridge if available.
 *
 * When the DevBench interface is present, registers tool handlers for feature management,
 * inspection, shader caching, capture operations, and settings persistence.
 * If DevBench is unavailable, no action is taken.
 */
	void Install() {}  // inert until built with DEVBENCH_BRIDGE_ENABLED

	std::optional<Request> GetLastRequest() { return std::nullopt; }
}

#endif
