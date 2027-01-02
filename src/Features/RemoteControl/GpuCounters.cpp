#if !defined(CS_RELEASE_PROFILE)  // Release builds compile the GPU counters out (GpuCounters.h).

#	include "Features/RemoteControl/GpuCounters.h"
#	include "Utils/FileSystem.h"
#	include "Utils/Format.h"
#	include "Utils/Switches.h"

#	include "Features/RemoteControl/GpuCountersBackend.h"

#	include "Globals.h"
#	include "RenderGraph/Backend.h"
#	include "RenderGraph/BuildManager.h"
#	include "State.h"

#	include <algorithm>
#	include <array>
#	include <atomic>
#	include <cassert>
#	include <cctype>
#	include <cmath>
#	include <cstdlib>
#	include <fstream>
#	include <limits>
#	include <map>
#	include <mutex>
#	include <optional>
#	include <ranges>
#	include <sstream>
#	include <utility>
#	include <vector>

#	include <OpenRenderGraph/Host/GraphHostClass.h>
#	include <OpenRenderGraph/Host/HostOptions.h>
#	include <Render/Runtime/IStatisticsService.h>

// The front end: requests, status, results, the CS_GPU_COUNTERS_* switches and the choice of backend (GpuCountersBackend.h).
namespace GpuCounters
{
	using namespace detail;

	namespace
	{
		constexpr std::array<std::string_view, 4> kRollupNames{ "avg", "max", "min", "sum" };
		constexpr std::array<std::string_view, 22> kSubmetricNames{ "", "peak_sustained", "peak_sustained_active", "peak_sustained_active.per_second",
			"peak_sustained_elapsed", "peak_sustained_elapsed.per_second", "peak_sustained_frame", "peak_sustained_frame.per_second", "peak_sustained_region",
			"peak_sustained_region.per_second", "per_cycle_active", "per_cycle_elapsed", "per_cycle_in_frame", "per_cycle_in_region", "per_second",
			"pct_of_peak_sustained_active", "pct_of_peak_sustained_elapsed", "pct_of_peak_sustained_frame", "pct_of_peak_sustained_region", "max_rate", "pct",
			"ratio" };

		struct MetricKind
		{
			std::string_view name;
			std::uint8_t metricType;
			std::uint8_t rollupOp;
			std::uint16_t submetric;
		};

		// "active" and "elapsed" average a counter as a percentage of its sustained peak over the unit's active cycles (occupancy:
		// sm__warps_active) or the elapsed ones (busy time: sm__cycles_active). "percycle" is the raw rate per active cycle.
		constexpr std::array<MetricKind, 6> kMetricKinds{ {
			{ "counter", kCounter, kRollupSum, kSubmetricNone },
			{ "ratio", kRatio, kRollupAvg, kSubmetricRatio },
			{ "throughput", kThroughput, kRollupAvg, kSubmetricPctOfPeakElapsed },
			{ "active", kCounter, kRollupAvg, kSubmetricPctOfPeakActive },
			{ "elapsed", kCounter, kRollupAvg, kSubmetricPctOfPeakElapsed },
			{ "percycle", kCounter, kRollupAvg, kSubmetricPerCycleActive },
		} };

		bool IsSummed(const MetricRequest& a_metric)
		{
			return a_metric.metricType == kPlainSummed || (a_metric.metricType == kCounter && a_metric.rollupOp == kRollupSum);
		}

		// A range's GPU time, the weight of averaged metrics.
		bool IsTimeMetric(const MetricRequest& a_metric)
		{
			return a_metric.name == "gpu__time_duration" || a_metric.name == "GpuTime";
		}

		// A trailing '*' matches a prefix.
		const std::string* MatchingFilter(const std::vector<std::string>& a_filters, std::string_view a_name)
		{
			const auto found = std::ranges::find_if(a_filters, [&](const std::string& filter) {
				return filter.ends_with('*') ? a_name.starts_with(std::string_view(filter).substr(0, filter.size() - 1)) : a_name == filter;
			});
			return found == a_filters.end() ? nullptr : &*found;
		}
	}

	std::vector<MetricRequest> detail::NvPerfDefaultMetrics()
	{
		std::vector<MetricRequest> metrics;
		std::string error;
		for (const char* text : { "gpu__time_duration:counter", "sm__throughput:throughput", "l1tex__throughput:throughput", "lts__throughput:throughput",
				 "dram__throughput:throughput", "smsp__inst_executed:counter", "sm__warps_active:active",
				 "smsp__warp_issue_stalled_long_scoreboard_per_warp_active:ratio", "smsp__warp_issue_stalled_short_scoreboard_per_warp_active:ratio",
				 "smsp__warp_issue_stalled_tex_throttle_per_warp_active:ratio", "smsp__warp_issue_stalled_math_pipe_throttle_per_warp_active:ratio",
				 "smsp__warp_issue_stalled_mio_throttle_per_warp_active:ratio", "smsp__warp_issue_stalled_lg_throttle_per_warp_active:ratio",
				 "smsp__warp_issue_stalled_wait_per_warp_active:ratio", "smsp__warp_issue_stalled_no_instruction_per_warp_active:ratio" })
			ParseMetric(text, metrics.emplace_back(), error);
		return metrics;
	}

	bool ParseMetric(std::string_view a_text, MetricRequest& a_metric, std::string& a_error)
	{
		const auto trim = [](std::string_view text) {
			while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
				text.remove_prefix(1);
			while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
				text.remove_suffix(1);
			return text;
		};
		const auto colon = a_text.find(':');
		const std::string_view name = trim(a_text.substr(0, colon));
		const std::string_view kind = colon == std::string_view::npos ? std::string_view("counter") : trim(a_text.substr(colon + 1));
		if (name.empty()) {
			a_error = "metric name cannot be empty";
			return false;
		}
		const auto found = std::ranges::find_if(kMetricKinds, [&](const MetricKind& entry) { return entry.name == kind; });
		if (found == kMetricKinds.end()) {
			a_error = std::format("unknown metric kind '{}' (counter, ratio, throughput, active, elapsed, percycle)", kind);
			return false;
		}
		a_metric.name = std::string(name);
		a_metric.metricType = found->metricType;
		a_metric.rollupOp = found->rollupOp;
		a_metric.submetric = found->submetric;
		return true;
	}

	std::string FormatMetric(const MetricRequest& a_metric)
	{
		const auto found = std::ranges::find_if(kMetricKinds, [&](const MetricKind& entry) {
			return entry.metricType == a_metric.metricType && entry.rollupOp == a_metric.rollupOp && entry.submetric == a_metric.submetric;
		});
		return found == kMetricKinds.end() ? MetricLabel(a_metric) : std::format("{}:{}", a_metric.name, found->name);
	}

	std::string MetricLabel(const MetricRequest& a_metric)
	{
		if (a_metric.metricType == kPlainSummed || a_metric.metricType == kPlainAveraged)
			return a_metric.name;
		std::string label = a_metric.name;
		if (a_metric.metricType != kRatio && a_metric.rollupOp < kRollupNames.size())
			label += std::format(".{}", kRollupNames[a_metric.rollupOp]);
		if (a_metric.submetric != kSubmetricNone && a_metric.submetric < kSubmetricNames.size())
			label += std::format(".{}", kSubmetricNames[a_metric.submetric]);
		return label;
	}

	namespace detail
	{
		bool RangeSelected(const std::vector<std::string>& a_filters, std::string_view a_name)
		{
			return a_filters.empty() || MatchingFilter(a_filters, a_name) != nullptr;
		}

		bool LoadHostLibrary(DeviceInfo& a_device)
		{
			a_device.libraryPath = Util::PathHelpers::GetRuntimeDir() / L"nvperf_grfx_host.dll";
			if (::GetModuleHandleW(L"nvperf_grfx_host.dll") || ::LoadLibraryW(a_device.libraryPath.c_str()))
				return true;
			a_device.error = std::format("could not load {}", Util::PathHelpers::ToUtf8(a_device.libraryPath));
			logger::info("[GpuCounters] {}", a_device.error);
			return false;
		}

		void WholeRebuild::Ask(org::GraphHost& a_host, std::string_view a_why)
		{
			builds.clear();
			for (std::size_t i = 0; i < a_host.GraphCount(); ++i)
				if (a_host.GraphAt(i))
					builds.emplace_back(a_host.EpochAt(i), a_host.BuildGeneration(a_host.EpochAt(i)));
			RenderGraph::Builds::Ask({ .all = true }, a_why);
		}

		bool WholeRebuild::Done(const org::GraphHost& a_host) const
		{
			return std::ranges::all_of(builds, [&](const auto& a_build) { return a_host.BuildGeneration(a_build.first) > a_build.second; });
		}
	}

	namespace
	{
		// Per filter and per frame, and each filter's values per sample.
		std::vector<RangeSummary> Summarize(const CaptureResult& a_result)
		{
			const auto& metrics = a_result.metrics;
			const std::size_t sampleCount = a_result.samples;
			std::size_t timeMetric = metrics.size();
			for (std::size_t m = 0; m < metrics.size(); ++m)
				if (IsTimeMetric(metrics[m]))
					timeMetric = m;
			struct Totals
			{
				std::uint32_t occurrences = 0;
				std::uint32_t incomplete = 0;
				std::vector<double> values, weights;
				std::vector<std::uint32_t> sampleOccurrences;
				std::vector<std::vector<double>> sampleValues, sampleWeights;  // [metric][sample]
			};
			std::map<std::string, Totals> byName;
			std::vector<std::string> order;
			const auto keyOf = [&](const std::string& a_name) -> const std::string& {
				const std::string* filter = MatchingFilter(a_result.ranges, a_name);
				return filter ? *filter : a_name;
			};
			for (const auto& range : a_result.rangeResults) {
				const std::string& key = keyOf(range.name);
				auto [entry, inserted] = byName.try_emplace(key);
				auto& totals = entry->second;
				if (inserted) {
					order.push_back(key);
					totals.sampleOccurrences.resize(sampleCount);
					totals.sampleValues.assign(metrics.size(), std::vector<double>(sampleCount));
					totals.sampleWeights.assign(metrics.size(), std::vector<double>(sampleCount));
				}
				totals.values.resize(metrics.size());
				totals.weights.resize(metrics.size());
				assert(range.sample < sampleCount);
				const bool inSample = range.sample < sampleCount;
				const double time = timeMetric < range.values.size() ? range.values[timeMetric] : 1.0;
				bool incomplete = false;
				for (std::size_t m = 0; m < metrics.size() && m < range.values.size(); ++m) {
					const double value = range.values[m];
					if (std::isnan(value)) {
						incomplete = true;
						continue;
					}
					const double weight = IsSummed(metrics[m]) || std::isnan(time) ? 1.0 : time;
					totals.values[m] += value * weight;
					totals.weights[m] += weight;
					if (inSample) {
						totals.sampleValues[m][range.sample] += value * weight;
						totals.sampleWeights[m][range.sample] += weight;
					}
				}
				totals.incomplete += incomplete;
				++totals.occurrences;
				if (inSample)
					++totals.sampleOccurrences[range.sample];
			}
			const double samples = std::max<double>(static_cast<double>(sampleCount), 1.0);
			std::vector<RangeSummary> summary;
			summary.reserve(order.size());
			for (const auto& name : order) {
				const auto& totals = byName[name];
				RangeSummary entry;
				entry.name = name;
				entry.occurrencesPerFrame = totals.occurrences / samples;
				entry.incomplete = totals.incomplete;
				entry.perSample.resize(metrics.size());
				for (std::size_t m = 0; m < metrics.size(); ++m) {
					const bool summed = IsSummed(metrics[m]);
					entry.values.push_back(totals.weights[m] ? totals.values[m] / (summed ? samples : totals.weights[m]) : std::nan(""));
					auto& series = entry.perSample[m];
					series.resize(sampleCount);
					for (std::size_t s = 0; s < sampleCount; ++s) {
						const double weight = totals.sampleWeights[m][s];
						if (weight)
							series[s] = summed ? totals.sampleValues[m][s] : totals.sampleValues[m][s] / weight;
						else
							series[s] = summed && !totals.sampleOccurrences[s] ? 0.0 : std::nan("");
					}
				}
				summary.push_back(std::move(entry));
			}
			return summary;
		}

		void LogResult(const CaptureResult& a_result)
		{
			if (!a_result.success && a_result.rangeResults.empty()) {
				logger::warn("[GpuCounters] capture {} failed: {}", a_result.id, a_result.error);
				return;
			}
			logger::info("[GpuCounters] capture {} (frames {}-{}, {} samples x {} passes, chip {}): {} ranges{}", a_result.id, a_result.startFrame,
				a_result.endFrame, a_result.samples, a_result.passesPerSample, a_result.chipName, a_result.rangeResults.size(),
				a_result.success ? "" : std::format(" ({})", a_result.error));
			if (const auto& names = a_result.otherQueueRanges; !names.empty())
				logger::warn("[GpuCounters]   {} selected passes ran on another queue and were not measured: {}", names.size(),
					names | std::views::join_with(std::string_view(", ")) | std::ranges::to<std::string>());
			for (const auto& entry : a_result.summary) {
				std::string text;
				for (std::size_t m = 0; m < a_result.metrics.size() && m < entry.values.size(); ++m)
					text += std::format("{}{}={:.4g}", text.empty() ? "" : ", ", MetricLabel(a_result.metrics[m]), entry.values[m]);
				logger::info("[GpuCounters]   {} (x{:.3g}/frame{}): {}", entry.name, entry.occurrencesPerFrame,
					entry.incomplete ? std::format(", {} incomplete", entry.incomplete) : "", text);
			}
		}

		void WriteCsv(const CaptureResult& a_result)
		{
			if (a_result.csvPath.empty() || a_result.rangeResults.empty())
				return;
			std::error_code ec;
			std::filesystem::create_directories(a_result.csvPath.parent_path(), ec);
			const bool header = !std::filesystem::exists(a_result.csvPath, ec) || std::filesystem::file_size(a_result.csvPath, ec) == 0;
			std::ofstream csv(a_result.csvPath, std::ios::app);
			if (!csv) {
				logger::warn("[GpuCounters] could not write {}", Util::PathHelpers::ToUtf8(a_result.csvPath));
				return;
			}
			// Metric columns change between captures, so each capture writes its header.
			if (!header)
				csv << '\n';
			csv << "capture,sample,start_frame,range,occurrence";
			for (const auto& metric : a_result.metrics)
				csv << ',' << Util::CsvField(MetricLabel(metric));
			csv << '\n';
			for (const auto& range : a_result.rangeResults) {
				csv << a_result.id << ',' << range.sample << ',' << a_result.startFrame << ',' << Util::CsvField(range.name) << ','
				    << range.occurrence;
				for (double value : range.values)
					csv << ',' << value;
				csv << '\n';
			}
		}

		std::string Switch(std::string_view a_suffix)
		{
			return Switches::Value(("CS_GPU_COUNTERS_" + std::string(a_suffix)).c_str());
		}

		constexpr std::uint32_t kVendorNvidia = 0x10DE, kVendorIntel = 0x8086;

		std::vector<std::string> Split(const std::string& a_text)
		{
			std::vector<std::string> parts;
			std::stringstream stream(a_text);
			for (std::string part; std::getline(stream, part, ',');) {
				while (!part.empty() && part.front() == ' ')
					part.erase(part.begin());
				while (!part.empty() && part.back() == ' ')
					part.pop_back();
				if (!part.empty())
					parts.push_back(part);
			}
			return parts;
		}

		struct Profiler
		{
			std::mutex mutex;  // everything up to `capture`
			DeviceInfo device;
			std::uint64_t nextCaptureId = 1;
			std::optional<std::pair<std::uint64_t, CaptureConfiguration>> pending;
			bool cancelRequested = false;
			Status status;
			std::shared_ptr<const CaptureResult> result;
			std::function<void(const CaptureResult&)> onComplete;

			// Render thread only.
			std::optional<Capture> capture;
			std::uint64_t presents = 0;
			bool environmentHandled = false;  // the CS_GPU_COUNTERS_RANGES capture
		};

		Profiler& Get()
		{
			static Profiler profiler;
			return profiler;
		}

		// Never destroyed: its callbacks stay installed in the graph host.
		std::atomic<Backend*> g_backend{ nullptr };

		// Caller holds the mutex.
		bool ProbeLocked(Profiler& a_profiler)
		{
			auto& device = a_profiler.device;
			if (device.probed)
				return device.gpuSupported;
			auto* backend = g_backend.load(std::memory_order_acquire);
			if (!backend) {
				if (RenderGraph::Backend::IsD3D12()) {
					device.probed = true;
					device.error = "the counters are read from Vulkan command buffers, and the game draws with D3D12";
				} else
					device.error = "the render graph has not started yet";
				return false;
			}
			return backend->Probe(device);
		}

		bool Validate(const CaptureConfiguration& a_configuration, bool a_limitDelay, std::string& a_error)
		{
			if (a_configuration.samples < 1 || a_configuration.samples > 64) {
				a_error = "samples must be between 1 and 64";
				return false;
			}
			if (a_limitDelay && a_configuration.delayFrames > 10000) {
				a_error = "delayFrames must be at most 10000";
				return false;
			}
			for (const auto& metric : a_configuration.metrics) {
				if (metric.name.empty()) {
					a_error = "metric name cannot be empty";
					return false;
				}
			}
			return true;
		}

		bool Queue(Profiler& a_profiler, const CaptureConfiguration& a_configuration, std::uint64_t& a_captureId, std::string& a_error)
		{
			std::lock_guard lock(a_profiler.mutex);
			const bool busy = a_profiler.pending || a_profiler.status.state == CaptureState::Waiting || a_profiler.status.state == CaptureState::Capturing ||
			                  a_profiler.status.state == CaptureState::Decoding;
			if (busy) {
				a_error = std::format("capture {} is still in progress", a_profiler.pending ? a_profiler.pending->first : a_profiler.status.captureId);
				return false;
			}
			a_captureId = a_profiler.nextCaptureId++;
			a_profiler.pending.emplace(a_captureId, a_configuration);
			a_profiler.cancelRequested = false;
			a_profiler.status = Status{};
			a_profiler.status.state = CaptureState::Waiting;
			a_profiler.status.captureId = a_captureId;
			a_profiler.status.samples = a_configuration.samples;
			return true;
		}

		void SetStatus(Profiler& a_profiler, const Capture& a_capture, CaptureState a_state)
		{
			std::lock_guard lock(a_profiler.mutex);
			a_profiler.status.state = a_state;
			a_profiler.status.captureId = a_capture.id;
			a_profiler.status.sample = a_capture.sample;
			a_profiler.status.samples = a_capture.configuration.samples;
			a_profiler.status.pass = a_capture.passesSubmitted;
			a_profiler.status.passes = a_capture.passesPerSample;
			a_profiler.status.error.clear();
		}

		void Finish(Profiler& a_profiler, std::string a_error)
		{
			auto& capture = *a_profiler.capture;
			if (auto* backend = g_backend.load(std::memory_order_acquire)) {
				backend->End(capture);
				for (auto& name : backend->TakeOtherQueueRanges())
					if (RangeSelected(capture.configuration.ranges, name))
						capture.result.otherQueueRanges.push_back(std::move(name));
			}

			auto& result = capture.result;
			result.endFrame = globals::state->frameCount;
			result.samples = capture.sample;
			result.passesPerSample = capture.passesPerSample;
			if (a_error.empty() && (result.droppedRanges || result.droppedTraceBytes))
				a_error = std::format("the profiler dropped {} ranges and {} trace bytes; select fewer ranges", result.droppedRanges, result.droppedTraceBytes);
			if (a_error.empty() && result.rangeResults.empty())
				a_error = "no selected range was measured";
			result.success = a_error.empty();
			result.error = std::move(a_error);
			result.summary = Summarize(result);
			LogResult(result);
			WriteCsv(result);

			auto published = std::make_shared<const CaptureResult>(std::move(result));
			std::function<void(const CaptureResult&)> onComplete;
			{
				std::lock_guard lock(a_profiler.mutex);
				a_profiler.status.state = published->success ? CaptureState::Done : CaptureState::Failed;
				a_profiler.status.error = published->error;
				a_profiler.result = published;
				// Nsight Perf names the chip at its first capture.
				if (a_profiler.device.chipName.empty())
					a_profiler.device.chipName = published->chipName;
				onComplete = a_profiler.onComplete;
			}
			a_profiler.capture.reset();
			if (onComplete)
				onComplete(*published);
		}

		void Start(Profiler& a_profiler, std::uint64_t a_id, CaptureConfiguration a_configuration)
		{
			auto& capture = a_profiler.capture.emplace();
			capture.id = a_id;
			capture.configuration = std::move(a_configuration);
			if (capture.configuration.metrics.empty())
				capture.configuration.metrics = DefaultMetrics();
			capture.delayFrames = capture.configuration.delayFrames;

			auto& result = capture.result;
			result.id = a_id;
			result.ranges = capture.configuration.ranges;
			result.startFrame = globals::state->frameCount;
			result.csvPath = CsvPath();

			std::string chipName;
			std::string error;
			Backend* backend = nullptr;
			{
				std::lock_guard lock(a_profiler.mutex);
				if (!ProbeLocked(a_profiler))
					error = a_profiler.device.error.empty() ? "no counter profiler is available" : a_profiler.device.error;
				chipName = a_profiler.device.chipName;
				backend = g_backend.load(std::memory_order_acquire);
			}
			result.chipName = chipName;
			if (error.empty() && !backend->Begin(capture, chipName, error) && error.empty())
				error = "could not configure the capture";
			if (!error.empty()) {
				Finish(a_profiler, std::move(error));
				return;
			}
			SetStatus(a_profiler, capture, CaptureState::Waiting);
		}

		void Advance(Profiler& a_profiler)
		{
			auto& capture = *a_profiler.capture;
			if (capture.delayFrames) {
				--capture.delayFrames;
				return;
			}
			auto step = g_backend.load(std::memory_order_acquire)->Advance(capture);
			if (step.finished)
				Finish(a_profiler, std::move(step.error));
			else
				SetStatus(a_profiler, capture, step.state);
		}

		// CS_GPU_COUNTERS_RANGES: a headless run's capture, queued once the backend is ready. CS_GPU_COUNTERS_START_FRAME (default 1200) is
		// the present it starts at. Also CS_GPU_COUNTERS_SAMPLES (default 3), _METRICS (ParseMetric's form, comma-separated) and _CSV
		// (overrides CsvPath()).
		void QueueEnvironmentCapture(Profiler& a_profiler)
		{
			static const bool requested = !Split(Switch("RANGES")).empty();
			if (a_profiler.environmentHandled || !requested)
				return;
			{
				std::lock_guard lock(a_profiler.mutex);
				if (!ProbeLocked(a_profiler)) {
					// The render graph may not have registered its device yet: try again next frame.
					if (a_profiler.device.probed) {
						a_profiler.environmentHandled = true;
						logger::warn("[GpuCounters] CS_GPU_COUNTERS_RANGES: no capture: {}", a_profiler.device.error);
					}
					return;
				}
			}
			a_profiler.environmentHandled = true;
			CaptureConfiguration configuration;
			configuration.ranges = Split(Switch("RANGES"));
			for (const auto& entry : Split(Switch("METRICS"))) {
				MetricRequest metric;
				std::string error;
				if (ParseMetric(entry, metric, error))
					configuration.metrics.push_back(std::move(metric));
				else
					logger::warn("[GpuCounters] CS_GPU_COUNTERS_METRICS: '{}' skipped: {}", entry, error);
			}
			std::uint64_t startFrame = 1200;
			if (const auto start = Switch("START_FRAME"); !start.empty())
				startFrame = std::strtoull(start.c_str(), nullptr, 10);
			configuration.samples = 3;
			if (const auto samples = Switch("SAMPLES"); !samples.empty())
				configuration.samples = static_cast<std::uint32_t>(std::strtoul(samples.c_str(), nullptr, 10));
			const std::uint64_t delay = startFrame > a_profiler.presents ? startFrame - a_profiler.presents : 0;
			configuration.delayFrames = static_cast<std::uint32_t>(std::min<std::uint64_t>(delay, std::numeric_limits<std::uint32_t>::max()));
			std::uint64_t captureId = 0;
			std::string error;
			if (!Validate(configuration, false, error) || !Queue(a_profiler, configuration, captureId, error)) {
				logger::warn("[GpuCounters] CS_GPU_COUNTERS_RANGES: no capture: {}", error);
				return;
			}
			logger::info("[GpuCounters] CS_GPU_COUNTERS_RANGES: capture {} of {} range filters from frame {}, {} samples, rows to {}", captureId, configuration.ranges.size(),
				startFrame, configuration.samples, Util::PathHelpers::ToUtf8(CsvPath()));
		}
	}

	std::vector<MetricRequest> DefaultMetrics()
	{
		Probe();
		if (const auto* backend = g_backend.load(std::memory_order_acquire))
			return backend->DefaultMetrics();
		return NvPerfDefaultMetrics();
	}

	std::vector<CounterInfo> Counters()
	{
		const auto* backend = g_backend.load(std::memory_order_acquire);
		return backend ? backend->Counters() : std::vector<CounterInfo>{};
	}

	std::filesystem::path CsvPath()
	{
		if (const auto csv = Switch("CSV"); !csv.empty())
			return std::filesystem::path(csv);
		return Util::PathHelpers::GetLogPath().parent_path() / "CommunityShaders-GpuCounters.csv";
	}

	bool Probe()
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		return ProbeLocked(profiler);
	}

	DeviceInfo GetDeviceInfo()
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		DeviceInfo info = profiler.device;
		info.built = true;
		return info;
	}

	void RegisterVulkanDevice(const NativeVulkanDeviceInfo& a_info, org::GraphHost& a_host)
	{
		const std::uint32_t vendor = VulkanVendor(a_info);
		auto backend = vendor == kVendorIntel  ? MakeIntelVulkanBackend(a_info, a_host) :
		               vendor == kVendorNvidia ? MakeNvPerfVulkanBackend(a_info, a_host) :
		                                         nullptr;
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		if (!backend) {
			// Final: this device gets no other backend.
			profiler.device.probed = true;
			profiler.device.error = vendor == kVendorNvidia ? std::string("built without Nsight Perf (configure with -DNVPERF_SUPPORT=ON -DNVPERF_SDK_ROOT=<sdk>)") :
			                                                  std::format("no counter profiler for this GPU (vendor {:#06x})", vendor);
			return;
		}
		profiler.device.backend = std::format("{} Vulkan", backend->Profiler());
		profiler.device.error.clear();
		g_backend.store(backend.release(), std::memory_order_release);
	}

	bool DriverCountersRequested()
	{
		static const bool headless = !Split(Switch("RANGES")).empty();
		return headless || Switches::On("CS_INTEL_GPU_CAPTURE");
	}

	bool RequestCapture(const CaptureConfiguration& a_configuration, std::uint64_t& a_captureId, std::string& a_error)
	{
		return Validate(a_configuration, true, a_error) && Queue(Get(), a_configuration, a_captureId, a_error);
	}

	void CancelCapture(std::uint64_t a_captureId)
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		if (!a_captureId || profiler.status.captureId == a_captureId)
			profiler.cancelRequested = true;
	}

	Status GetStatus()
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		return profiler.status;
	}

	std::shared_ptr<const CaptureResult> LatestResult()
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		return profiler.result;
	}

	void SetCompletionCallback(std::function<void(const CaptureResult&)> a_callback)
	{
		auto& profiler = Get();
		std::lock_guard lock(profiler.mutex);
		profiler.onComplete = std::move(a_callback);
	}

	void OnPresentBegin()
	{
		auto& profiler = Get();
		if (auto* backend = g_backend.load(std::memory_order_acquire))
			backend->PresentBegin(profiler.capture ? &*profiler.capture : nullptr);
	}

	void OnPresentEnd()
	{
		auto& profiler = Get();
		++profiler.presents;
		QueueEnvironmentCapture(profiler);
		std::optional<std::pair<std::uint64_t, CaptureConfiguration>> pending;
		bool cancel = false;
		{
			std::lock_guard lock(profiler.mutex);
			pending.swap(profiler.pending);
			cancel = std::exchange(profiler.cancelRequested, false);
		}
		if (pending && !profiler.capture)
			Start(profiler, pending->first, std::move(pending->second));
		if (!profiler.capture)
			return;
		if (cancel) {
			Finish(profiler, "cancelled");
			return;
		}
		Advance(profiler);
	}

	namespace
	{
		// The ranges open on this thread, innermost last (a pass records on one thread), and what each push began, for its pop.
		struct PushedRange
		{
			bool profiler = false;
			bool timestamps = false;
		};
		thread_local std::vector<PushedRange> t_pushedRanges;

		bool TimestampSubRangesActive() noexcept
		{
			return org::runtime::RecordingSubRangesActive();
		}
	}

	bool CommandBufferRangesActive() noexcept
	{
		const auto* backend = g_backend.load(std::memory_order_relaxed);
		return (backend && backend->CommandBufferRangesActive()) || TimestampSubRangesActive();
	}

	bool PushCommandBufferRange(void* a_nativeCommandBuffer, const char* a_name)
	{
		PushedRange pushed;
		auto* backend = g_backend.load(std::memory_order_relaxed);
		pushed.profiler = backend && a_nativeCommandBuffer && backend->PushCommandBufferRange(a_nativeCommandBuffer, a_name);
		// The same range in the graph's own timestamps, nested in the pass's.
		pushed.timestamps = org::runtime::BeginRecordingSubRange(a_name);
		if (!pushed.profiler && !pushed.timestamps)
			return false;
		t_pushedRanges.push_back(pushed);
		return true;
	}

	void PopCommandBufferRange(void* a_nativeCommandBuffer, bool a_pushed)
	{
		if (!a_pushed || t_pushedRanges.empty())
			return;
		const auto pushed = t_pushedRanges.back();
		t_pushedRanges.pop_back();
		if (pushed.profiler)
			if (auto* backend = g_backend.load(std::memory_order_relaxed))
				backend->PopCommandBufferRange(a_nativeCommandBuffer, true);
		if (pushed.timestamps)
			org::runtime::EndRecordingSubRange();
	}
}

#else  // CS_RELEASE_PROFILE

#	include "Features/RemoteControl/GpuCounters.h"

#	include <Render/Runtime/IStatisticsService.h>

namespace GpuCounters
{
	bool CommandBufferRangesActive() noexcept
	{
		return org::runtime::RecordingSubRangesActive();
	}

	bool PushCommandBufferRange(void*, const char* a_name)
	{
		return org::runtime::BeginRecordingSubRange(a_name);
	}

	void PopCommandBufferRange(void*, bool a_pushed)
	{
		if (a_pushed)
			org::runtime::EndRecordingSubRange();
	}
}

#endif
