#include "Features/RemoteControl/DevBenchBridge.h"

// Registers our tools into the devbench test bench over its C-ABI. Gated by
// DEVBENCH_BRIDGE_ENABLED (set by CMake when the devbench-api port is available);
// otherwise this file compiles to an empty Install(). Inert at runtime when no
// devbench plugin is present (GetDevBenchInterface001() returns null).
//
// The communityshaders.* tools below (kTools) are reached through the single devbench
// host over both MCP and REST.
//
// What a tool may change: the features' settings and on/off state, the global settings, the developer flags and the shader cache. It may
// start captures and reload pipelines. The files these write lie in CS's own folders: a tool gives a label, never a
// path. Settings change on the render thread (RunOnRenderThread), and the shader cache's files are deleted on the main thread. Who may
// call is the DevBench plugin's business: without it, nothing here is registered.

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include "Feature.h"
#	include "Features/DeveloperTools.h"
#	include "Features/RemoteControl/DevFlags.h"
#	include "Features/RemoteControl/FrameRecorder.h"
#	include "Features/RemoteControl/GpuCounters.h"
#	include "Features/RenderDoc.h"
#	include "Features/ScreenshotFeature.h"
#	include "Features/Upscaling.h"
#	include "Globals.h"
#	include "Profiler.h"
#	include "CSEditor/SceneManager/SceneSettingsManager.h"
#	include "ShaderCache.h"
#	include "State.h"
#	include "Utils/FileSystem.h"

#	include "RenderGraph/Async/EventQueue.h"
#	include "RenderGraph/PipelineVersions.h"
#	include "RenderGraph/RenderGraphRuntime.h"
#	include <ORGModuleServices/PipelineRegistry.h>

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

	// Render thread only: the only features toggle may switch back on. One off for any other
	// reason was never loaded, or turned itself off during boot, and must stay off.
	std::unordered_set<Feature*> g_toggledOffFeatures;

	/** @brief The render thread's current frame, 0 before there is any state. A caller polls inspect(kind=state) until it is past this one. Any thread. */
	uint EnqueuedFrame()
	{
		return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
	}

	std::mutex g_lastRequestMutex;
	std::optional<DevBenchBridge::Request> g_lastRequest;

	// Exception text can hold ANSI-code-page bytes; a strict dump would throw past the C ABI.
	std::string DumpForDevBench(const json& a_json)
	{
		return a_json.dump(-1, ' ', false, json::error_handler_t::replace);
	}

	/**
	 * @brief Every tool's handler: parses the arguments, calls the tool's build and writes its answer. No exception crosses the DLL
	 * boundary: each becomes a JSON error. a_write is called exactly once.
	 *
	 * @param a_tool The registered DevBenchBridge::Tool.
	 * @param a_argsJson The arguments as JSON text; null or empty means none.
	 * @param a_sink Passed on to a_write.
	 */
	void HandleCall(void* a_tool, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		const auto& tool = *static_cast<const DevBenchBridge::Tool*>(a_tool);
		{
			std::scoped_lock lock(g_lastRequestMutex);
			g_lastRequest = DevBenchBridge::Request{ tool.name, std::filesystem::file_time_type::clock::now() };
		}
		json out;
		try {
			json args = json::object();
			if (a_argsJson && *a_argsJson)
				args = json::parse(a_argsJson);  // throws on malformed input
			if (!args.is_object())
				throw std::runtime_error("arguments must be a JSON object");
			out = tool.build(args);
		} catch (const std::exception& e) {
			out = json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			out = json{ { "error", "unknown handler error" } };
		}
		const std::string dumped = DumpForDevBench(out);
		a_write(a_sink, dumped.c_str());
	}

	/**
	 * @brief The jobs the tools hand to the render thread, which runs them at the end of its frame.
	 *
	 * The render thread owns the settings, Feature::loaded and the profiler: the menu and the scene settings change them there.
	 */
	RenderGraph::Frame::EventQueue<std::function<void()>, 256>& RenderJobs()
	{
		static auto* jobs = new RenderGraph::Frame::EventQueue<std::function<void()>, 256>();
		return *jobs;
	}

	/**
	 * @brief Runs a_run on the render thread and waits up to 5 seconds for its result. DevBench's listener thread.
	 *
	 * A job may change settings, so one that has not begun when the wait ends does nothing: its caller was told that it failed. One that
	 * has begun finishes, and its caller is told that.
	 *
	 * @return What a_run returned, or an error object when it threw or did not run in time.
	 */
	json RunOnRenderThread(std::function<json()> a_run)
	{
		auto prom = std::make_shared<std::promise<json>>();
		enum class Job : std::uint8_t
		{
			Waiting,
			Begun,
			Cancelled
		};
		auto state = std::make_shared<std::atomic<Job>>(Job::Waiting);
		auto fut = prom->get_future();
		RenderJobs().Push([prom, state, run = std::move(a_run)]() {
			if (auto waiting = Job::Waiting; !state->compare_exchange_strong(waiting, Job::Begun))
				return;
			try {
				prom->set_value(run());
			} catch (const std::exception& e) {
				prom->set_value(json{ { "error", "the job threw" }, { "detail", e.what() } });
			} catch (...) {
				prom->set_value(json{ { "error", "the job threw" }, { "detail", "non-std exception" } });
			}
		});
		if (fut.wait_for(std::chrono::milliseconds(5000)) != std::future_status::ready) {
			if (auto waiting = Job::Waiting; !state->compare_exchange_strong(waiting, Job::Cancelled))
				return json{ { "error", "the job began but did not end within 5000ms; it will finish" } };
			return json{ { "error", "the render thread did not run the job within 5000ms (no frame drawn?)" } };
		}
		return fut.get();
	}

	// ---- feature: list / get / set / reset / toggle -----------------------------------

	/**
	 * @brief A feature's entry in the answers: its metadata, and each setting that needs a restart with whether it differs from the value
	 * the game started with.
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
			// toggles and settings loads mutate on the render thread.
			return RunOnRenderThread([]() {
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
			// Feature::loaded is a public flag that the render pipeline reads every frame without synchronization, so it changes only on
			// the render thread. Flipping it reads it there too, or two calls at once could both see the old value.
			const auto enabled = a_args.contains("enabled") ? std::optional(a_args.value("enabled", false)) : std::nullopt;
			return RunOnRenderThread([target, enabled, shortName]() -> json {
				const bool applied = enabled.value_or(!target->loaded);
				if (applied && !target->loaded && !g_toggledOffFeatures.contains(target))
					return json{ { "error", "the feature did not load at the start, so it cannot be turned on now" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				if (target->loaded && !applied)
					g_toggledOffFeatures.insert(target);
				target->loaded = applied;
				if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
					const std::string payload = DumpForDevBench(json{ { "shortName", shortName }, { "enabled", applied } });
					dvb->EmitEvent("communityshaders.feature.changed", payload.c_str());
				}
				return json{ { "action", "toggle" }, { "shortName", shortName }, { "applied", true }, { "enabled", applied } };
			});
		}

		if (shortName.empty())
			return json{ { "error", "missing required parameter 'shortName'" }, { "action", action } };

		// get / set / reset operate on a loaded feature. FindFeatureByShortName filters on
		// Feature::loaded, which toggles change on the render thread — so resolve the
		// target INSIDE the job for each action, never on the listener thread.

		if (action == "get") {
			return RunOnRenderThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json blob;
				feature->SaveSettings(blob);
				return blob;
			});
		}

		// set / reset resolve + apply on the render thread and report the real outcome: an invalid
		// shortName must NOT come back as a fake success. Synchronous (LoadSettings is fast), so
		// the lookup race is avoided AND the caller learns whether the mutation actually applied.
		if (action == "set") {
			if (!a_args.contains("settings") || !a_args["settings"].is_object())
				return json{ { "error", "missing required object parameter 'settings'" } };
			json blob = a_args["settings"];
			return RunOnRenderThread([blob, shortName]() mutable -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				feature->LoadSettings(blob);
				logger::info("DevBenchBridge: feature(set, {}) applied", shortName);
				return json{ { "action", "set" }, { "shortName", shortName }, { "applied", true } };
			});
		}

		if (action == "reset") {
			return RunOnRenderThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				feature->RestoreDefaultSettings();
				logger::info("DevBenchBridge: feature(reset, {}) applied", shortName);
				return json{ { "action", "reset" }, { "shortName", shortName }, { "applied", true } };
			});
		}

		return json{ { "error", "unknown action (list|get|set|reset|toggle)" }, { "action", action } };
	}

	/**
	 * @brief Builds inspection data for the specified kind query (state, profiler, or shader cache).
	 *
	 * @param a_args JSON object containing the inspection query; must include a required `kind` field.
	 *               Optional `filter` parameter narrows profiler results to entries whose name contains the filter string.
	 * @return JSON object with the requested inspection data, or an error object if `kind` is missing or unsupported.
	 *         For `kind="state"`, includes plugin name and frame count.
	 *         For `kind="profiler"`, includes GPU timing statistics and per-pass history samples.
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
			return RunOnRenderThread([filter]() -> json {
				auto* profiler = globals::profiler;
				if (!profiler)
					return json{ { "error", "profiler unavailable" } };
				profiler->KeepActive(3600);
				json passes = json::array();
				for (const auto& timer : profiler->GetTimers()) {
					if (!filter.empty() && timer.name.find(filter) == std::string::npos)
						continue;
					json entry{
						{ "name", timer.name },
						{ "gpuMs", timer.gpu.lastMs },
						{ "gpuAvgMs", timer.gpu.GetAverage() },
						{ "gpuP95Ms", timer.gpu.GetPercentile(95.0f) },
						{ "gpuP99Ms", timer.gpu.GetPercentile(99.0f) },
					};
					json hist = json::array();
					for (uint32_t i = 0; i < timer.gpu.count; ++i)
						hist.push_back(timer.gpu.GetSample(i));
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
					{ "frame_count", EnqueuedFrame() },
					{ "passes", passes },
				};
			});
		}
		if (kind == "shadercache") {
			// The start's stages. communityshaders.pipelines reports a reload.
			auto* cache = globals::shaderCache;
			if (!cache)
				return json{ { "error", "shader cache unavailable" } };
			return json{
				{ "compiling", cache->IsCompiling() },
				{ "completedTasks", cache->GetCompletedTasks() },
				{ "totalTasks", cache->GetTotalTasks() },
				{ "frame_count", EnqueuedFrame() },
			};
		}
		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "state", "shadercache", "profiler" }) } };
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

		// The clear runs on the render thread at the frame's end, the deletion on the main thread. After a clear alone, unchanged shaders
		// come from the shader store.
		if (action == "clear") {
			cache->RequestClear();
			return json{ { "action", "clear" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "every live pipeline is built again; unchanged shaders come from the disk cache (use deleteDisk to force a cold recompile)" } };
		}
		if (action == "deleteDisk") {
			// The live pipelines must be built again too, as in PerformClearShaderCache.
			task->AddTask([cache]() {
				cache->DeleteDiskCache();
				cache->DeletePipelineCaches();
				cache->RequestClear();
			});
			return json{ { "action", "deleteDisk" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "disk cache deleted; every live pipeline is compiled again (cold-compile benchmark)" } };
		}
		return json{ { "error", "unknown action (clear|deleteDisk)" }, { "action", action } };
	}

	/**
	 * @brief Builds a JSON response for a capture request.
	 *
	 * Processes RenderDoc or screenshot capture operations based on the `kind` parameter.
	 * Validates feature availability and asks for the capture on the render thread.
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
			// All on the render thread: toggles change Feature::loaded there,
			// and TriggerCapture invalidates RenderDoc's non-atomic capture-list cache the
			// UI/render thread reads.
			return RunOnRenderThread([frameCount, frame]() -> json {
				auto* renderDoc = &globals::features::renderDoc;
				if (!globals::features::developerTools.loaded)
					return json{ { "error", "Developer Tools feature is not loaded" }, { "hint", "communityshaders.feature(action='list') shows DeveloperTools.loaded" } };
				if (!renderDoc->IsAvailable())
					return json{ { "error", "RenderDoc API not available — attach RenderDoc or load the in-app DLL" } };
				renderDoc->TriggerCapture(frameCount);
				return json{ { "queued", true }, { "kind", "renderdoc" }, { "frames", frameCount }, { "enqueued_at_frame", frame } };
			});
		}

		if (kind == "screenshot") {
			// loaded is read on the render thread (toggles change it there); the request flag is atomic.
			return RunOnRenderThread([frame]() -> json {
				auto* shot = &globals::features::screenshotFeature;
				if (!shot->loaded)
					return json{ { "error", "Screenshot feature is not loaded" } };
				shot->captureRequested.store(true, std::memory_order_release);
				return json{ { "queued", true }, { "kind", "screenshot" }, { "enqueued_at_frame", frame } };
			});
		}

		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "renderdoc", "screenshot" }) } };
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
				ranges.push_back(json{ { "sample", range.sample }, { "range", range.name }, { "occurrence", range.occurrence },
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
	 * device, so none goes to the render thread.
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

	/**
	 * @brief The render graph's pipeline hot reload. A reload publishes a new generation; the
	 * adopted generation follows when a frame revision takes the rebuilt graphs.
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

	/** @brief The global settings: save, load or reset them on the render thread, and answer with the outcome. */
	json BuildSettingsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };
		auto* state = globals::state;
		if (!state)
			return json{ { "error", "State singleton unavailable" } };

		// Both read or write the settings of every feature, which belong to the render thread.
		const auto save = [action, state]() -> json {
			if (!state->Save())
				return json{ { "error", "the settings were not saved; CommunityShaders.log says why" }, { "action", action } };
			logger::info("DevBenchBridge: settings({}) applied", action);
			return json{ { "action", action }, { "applied", true } };
		};
		if (action == "save")
			return RunOnRenderThread(save);
		if (action == "load") {
			return RunOnRenderThread([state]() -> json {
				if (!state->Load(/*allowReload=*/true))
					return json{ { "error", "the saved settings could not be read or applied, so defaults and Baselines may be in use; CommunityShaders.log says why" },
						{ "action", "load" }, { "applied", false } };
				logger::info("DevBenchBridge: settings(load) applied");
				return json{ { "action", "load" }, { "applied", true } };
			});
		}
		if (action == "reset") {
			// As the menu's global reset: every feature's defaults, then a save.
			return RunOnRenderThread([save]() -> json {
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json failed = json::array();
				for (auto* f : Feature::GetFeatureList()) {
					// One feature's failure does not stop the rest.
					try {
						f->RestoreDefaultSettings();
					} catch (const std::exception& e) {
						logger::error("DevBenchBridge: settings(reset) {} threw: {}", f->GetShortName(), e.what());
						failed.push_back(f->GetShortName());
					}
				}
				json result = save();
				if (!failed.empty())
					result["failed"] = std::move(failed);
				return result;
			});
		}
		return json{ { "error", "unknown action (save|load|reset)" }, { "action", action } };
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

	// The names carry the plugin's prefix, since devbench's registry is shared across plugins. Clients rely on the names, the actions and
	// the input schemas.
	constexpr DevBenchBridge::Tool kTools[] = {
		{ "communityshaders.feature", &BuildFeatureResult,
			R"({"description":"All Community Shaders graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off. Action-dispatched. list: returns an array of {name,shortName,loaded,version,category,isCore,inMenu}; features with restart-gated settings also include restartFields:[{key,label,pending}]. get: params shortName, returns the SaveSettings blob (null if the feature has no override; set/reset then no-op). set: params shortName, settings (object). reset: params shortName, calls RestoreDefaultSettings. toggle: params shortName, enabled (boolean, OPTIONAL — omit to flip the current loaded state); flips Feature::loaded -> {applied,enabled}; a feature that did not load at the start cannot be turned on. set, reset and toggle answer once applied, or with {error,detail}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","get","set","reset","toggle"]},"shortName":{"type":"string"},"settings":{"type":"object"},"enabled":{"type":"boolean"}}}})" },
		{ "communityshaders.inspect", &BuildInspectResult,
			R"({"description":"Read non-feature Community Shaders engine state. Kind-dispatched; response is a JSON object. kind=state -> {plugin,frame_count}. kind=shadercache -> {compiling,completedTasks,totalTasks,frame_count}. kind=profiler -> {frame:{ms,avgMs,p95Ms,p99Ms,samples,frameGeneration} (engine-frame wall clock; presents run ~2x when frameGeneration),totalGpuMs,frame_count,passes:[{name,gpuMs,gpuAvgMs,gpuP95Ms,gpuP99Ms,gpuHistory:[...]}]}; optional filter param to match pass names.","readOnly":true,"inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["state","shadercache","profiler"]},"filter":{"type":"string"}},"required":["kind"]}})" },
		{ "communityshaders.shadercache", &BuildShadercacheResult,
			R"({"description":"Manage Community Shaders' compiled shader cache. Action-dispatched, fire-and-forget on the main thread. clear: build every live pipeline again from the shader files; unchanged shaders come from Data/ShaderCacheORG, so this does NOT guarantee a recompile. deleteDisk: delete the on-disk cache too, which forces a full cold recompile (use this for compile benchmarks). communityshaders.inspect kind=shadercache and the communityshaders.shaderRecompiled event report the start's compiles.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["clear","deleteDisk"]}},"required":["action"]}})" },
		{ "communityshaders.capture", &BuildCaptureResult,
			R"({"description":"Trigger a frame capture on the next render. Kind-dispatched. kind=renderdoc: RenderDoc multi-frame capture via the in-app API, honors frames (1-120, default 1); RenderDoc must be attached/loaded (check communityshaders.feature list for DeveloperTools.loaded). kind=screenshot: lossless screenshot via the Screenshot feature; frames is ignored. Fire-and-forget — no artifact path is returned synchronously.","inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["renderdoc","screenshot"]},"frames":{"type":"number"}},"required":["kind"]}})" },
		{ "communityshaders.nvperf", &BuildNvPerfResult,
			R"({"description":"GPU hardware counters per render pass, with native Vulkan: Nsight Perf on NVIDIA GPUs (builds with NVPERF_SUPPORT), the driver's counters on Intel GPUs. Ranges are the render graph's passes. Action-dispatched. status -> {built,available,gpuSupported,device,chip,deviceError,library,capture:{state,captureId,sample,samples,pass,passes,error}}. metrics -> {defaults:[{metric,label}],kinds}. capture: optional metrics (array of name[:counter|ratio|throughput|active|elapsed|percycle] strings, default the defaults), ranges (array of names, trailing * = prefix; default every outermost range), samples (1-64, default 1), delayFrames (default 0) -> {queued,captureId}; runs over the next frames, one profiler pass per frame. cancel: stop the running capture. result: optional captureId (default latest), detail (boolean: include every range of every sample) -> {pending,capture} while running, else {captureId,success,error,chip,startFrame,endFrame,samples,passesPerSample,metrics:[{metric,label}],unsupportedMetrics,summary:[{range,perFrame,incomplete,values:{label:value},perSample:{label:[one value per sample]}}],csvPath}. Summary values are per frame: counters summed (gpu__time_duration in ns), rates weighted by range time. perSample: the same per sample (counters 0 in a sample without the range, rates null). Event communityshaders.nvperf.completed {captureId,success,error} fires when a capture ends.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","metrics","capture","cancel","result"]},"metrics":{"type":"array","items":{"type":"string"}},"ranges":{"type":"array","items":{"type":"string"}},"samples":{"type":"number"},"delayFrames":{"type":"number"},"captureId":{"type":"number"},"detail":{"type":"boolean"}},"required":["action"]}})" },
		{ "communityshaders.frames", &BuildFramesResult,
			R"({"description":"Per-frame timings for benchmarks: Present-to-Present frame time, CPU time of the Present thread and of the whole process, frame-generation flag. Idle until started. Action-dispatched. start -> {id} or {error} while a recording is pending or running; recording begins at the next Present and ends at stop or after 16384 frames (full). stop -> {id,recording,frames,full}; takes effect at the next Present, so poll status until recording is false. status -> {id,recording,frames,full}. read -> {id,recording,frames,full,tscHz,presentThreadId,columns:{frameMs,presentThreadCpuMs,processCpuMs,frameGeneration}}: equal-length arrays, one entry per frame, ms rounded to 4 decimals.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status","read"]}},"required":["action"]}})" },
		{ "communityshaders.settings", &BuildSettingsResult,
			R"({"description":"Save, load, or reset the GLOBAL Community Shaders user configuration (the *.json files in Data/SKSE/Plugins/CommunityShaders). Action-dispatched; each answers {action,applied} once it ran on the render thread, or {error,detail}. save: persist current settings (State::Save). load: re-read settings from disk and apply (State::Load); without a readable file, defaults and Baselines are applied and the answer is an error with applied false. reset: restore every feature to its defaults then persist. Use after communityshaders.feature set/reset to make changes durable, or to roll an A/B session back to the saved baseline.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset"]}},"required":["action"]}})" },
		{ "communityshaders.devflags", &BuildDevFlagsResult,
			R"({"description":"Named runtime booleans guarding temporary candidate code paths (DEV_FLAG(\"tmp::name\") in C++), for screening a change on and off in one launch. Flags read false until set and reset at every launch. Action-dispatched. set: params flags (object of name -> boolean; all validated before any is applied). list (default): every flag a call site has read or set. reset: every flag false. All return {flags:{name:bool}}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["set","list","reset"]},"flags":{"type":"object","additionalProperties":{"type":"boolean"}}}}})" },
		{ "communityshaders.pipelines", &BuildPipelinesResult,
			R"({"description":"Render graph pipeline hot reload (one registry for every ORG/DCLF pipeline: compute programs, DCLF's draw pipelines, Light Limit Fix's). reload: rebuild every live pipeline from the shader files as they are now (file: only those built from it, e.g. Lighting.hlsl; force: publish even unchanged ones) as new versions; every graph is rebuilt off the render thread and a frame revision adopts them -> {queued,reloadSerialBefore,generationBefore}. status -> {generation (moves when a reload publishes new versions),adoptedGeneration (moves when the frames bind them),sourcesGeneration,entries,lastReload:{serial,entries,rebuilt,failed,unchanged,generation,seconds,errors}}. Wait for lastReload.serial > reloadSerialBefore, then adoptedGeneration >= lastReload.generation (when rebuilt > 0) before measuring.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["reload","status"]},"file":{"type":"string"},"force":{"type":"boolean"}},"required":["action"]}})" },
	};
}

namespace DevBenchBridge
{
	void RunRenderJobs()
	{
		RenderJobs().Drain([](std::function<void()>&& a_job) { a_job(); });
	}

	void Register(const Tool& a_tool)
	{
		if (auto* dvb = DevBenchAPI::GetDevBenchInterface001())
			dvb->RegisterTool(a_tool.name, a_tool.descriptor, &HandleCall, const_cast<Tool*>(&a_tool));
	}

	void Install()
	{
		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (!dvb) {
			logger::info("DevBenchBridge: devbench not present; CS tools not registered");
			return;
		}
		logger::info("DevBenchBridge: devbench build {} present — registering CS tools", dvb->GetBuildNumber());
		for (const auto& tool : kTools)
			Register(tool);
		GpuCounters::SetCompletionCallback([](const GpuCounters::CaptureResult& a_result) {
			if (auto* host = DevBenchAPI::GetDevBenchInterface001()) {
				const std::string payload = DumpForDevBench(json{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error } });
				host->EmitEvent("communityshaders.nvperf.completed", payload.c_str());
			}
		});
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
	void Install() {}  // inert until built with DEVBENCH_BRIDGE_ENABLED

	void RunRenderJobs() {}

	std::optional<Request> GetLastRequest() { return std::nullopt; }
}

#endif
