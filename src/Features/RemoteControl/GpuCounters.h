#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct NativeVulkanDeviceInfo;

namespace org
{
	class GraphHost;
}

/**
 * @brief GPU hardware counters per named range, through the GPU vendor's profiler library.
 *
 * A capture measures metrics over the render graph's passes and the ranges pushed with PushCommandBufferRange. Each frame is one
 * profiler pass, bracketed around the swap chain's Present. The chip limits the counters per pass, so a sample takes several frames.
 * A capture of one or more samples publishes a CaptureResult and appends it to a CSV next to the log.
 *
 * There is a backend per GPU vendor, on the native Vulkan device only:
 * - NVIDIA: Nsight Perf (CMake NVPERF_SUPPORT). nvperf_grfx_host.dll is delay-loaded from Data/SKSE/Plugins/CommunityShaders/bin.
 *   Without it, profiling is off and the plugin still loads.
 * - Intel: the driver's own counters (VK_KHR_performance_query). They must be asked for when the device is created
 *   (DriverCountersRequested).
 *
 * Requests come from any thread, or from the CS_GPU_COUNTERS_* switches. Profiler calls run on the render thread or the graph's
 * recording threads.
 */
namespace GpuCounters
{
	/// One metric by the evaluator's name (e.g. "sm__throughput") and enums.
	struct MetricRequest
	{
		std::string name;
		std::uint8_t metricType = 0;  // NVPW_MetricType
		std::uint8_t rollupOp = 0;    // NVPW_RollupOp
		std::uint16_t submetric = 0;  // NVPW_Submetric
	};

	struct CaptureConfiguration
	{
		std::vector<MetricRequest> metrics;  // empty: DefaultMetrics()
		// Range names; a trailing '*' matches a prefix. Empty: every range.
		std::vector<std::string> ranges;
		std::uint32_t samples = 1;
		std::uint32_t delayFrames = 0;  // before the first pass
	};

	/// A counter the GPU has, as its driver describes it.
	struct CounterInfo
	{
		std::string name, category, description;
	};

	/// One measured range of one sample; values follow CaptureResult::metrics.
	struct RangeResult
	{
		std::uint32_t sample = 0;
		std::string name;
		std::uint32_t occurrence = 0;
		std::vector<double> values;
	};

	/// The ranges matching one filter (or one name, without filters), per frame. Counters are summed, rates weighted by each range's GPU
	/// time. A value that a pass could not complete (NaN) is left out and counted.
	struct RangeSummary
	{
		std::string name;
		double occurrencesPerFrame = 0.0;
		std::uint32_t incomplete = 0;
		std::vector<double> values;
		/// [metric][sample]. A sample without the range has 0 for a counter and NaN for a rate. NaN where every contribution was incomplete.
		std::vector<std::vector<double>> perSample;
	};

	struct CaptureResult
	{
		std::uint64_t id = 0;
		bool success = false;
		std::string error;
		std::string chipName;
		std::uint64_t startFrame = 0;
		std::uint64_t endFrame = 0;
		std::uint32_t samples = 0;
		std::size_t passesPerSample = 0;
		std::uint64_t droppedRanges = 0;
		std::uint64_t droppedTraceBytes = 0;
		std::vector<std::string> ranges;  // the requested filters
		std::vector<MetricRequest> metrics;
		std::vector<MetricRequest> unsupportedMetrics;
		std::vector<RangeResult> rangeResults;
		std::vector<RangeSummary> summary;
		// Selected passes that ran on a queue the profiler does not measure (compute, copy).
		std::vector<std::string> otherQueueRanges;
		std::filesystem::path csvPath;
	};

	enum class CaptureState
	{
		Idle,
		Waiting,  // for its first pass
		Capturing,
		Decoding,  // a sample's passes are submitted; waiting for the GPU
		Done,
		Failed,
	};

	struct Status
	{
		CaptureState state = CaptureState::Idle;
		std::uint64_t captureId = 0;
		std::uint32_t sample = 0;
		std::uint32_t samples = 0;
		std::size_t pass = 0;
		std::size_t passes = 0;
		std::string error;
	};

	struct DeviceInfo
	{
		bool built = false;      // false in Release builds
		bool probed = false;     // Probe()'s answer is final
		bool available = false;  // library loaded and initialized
		bool gpuSupported = false;
		// The profiler and API. Nsight Perf learns the chip at its first capture: until then chipName is empty, and gpuSupported
		// means only that the library initialized.
		std::string backend;
		std::string deviceName;
		std::string chipName;
		std::string error;
		std::filesystem::path libraryPath;
	};

	/// Loads the backend's library and identifies the GPU, once. Before the render graph registered its device it returns false and the
	/// next call tries again. Thread-safe. @return Whether the GPU is supported.
	bool Probe();
	DeviceInfo GetDeviceInfo();

	/// Every counter the GPU has, on Intel. Empty before Probe.
	std::vector<CounterInfo> Counters();
	/// The backend's defaults.
	std::vector<MetricRequest> DefaultMetrics();
	/// Parses "name[:counter|ratio|throughput|active|elapsed|percycle]" (default counter).
	bool ParseMetric(std::string_view text, MetricRequest& metric, std::string& error);
	std::string FormatMetric(const MetricRequest& metric);
	/// The name in reports (e.g. "sm__throughput.avg.pct_of_peak_sustained_elapsed").
	std::string MetricLabel(const MetricRequest& metric);

	/**
	 * @brief Makes the backend for the device's GPU, before the render graph's first frame. Its pass callbacks only test a flag until
	 * a capture arms. Not called on D3D12.
	 */
	void RegisterVulkanDevice(const NativeVulkanDeviceInfo& a_info, org::GraphHost& a_host);
	/// Whether to create the native Vulkan device with Intel's driver counters: the Intel GPU capture is on, or a headless run asks for
	/// counters.
	bool DriverCountersRequested();

	/// Queues a capture for the next Present. Fails while another is pending or running.
	bool RequestCapture(const CaptureConfiguration& configuration, std::uint64_t& captureId, std::string& error);
	/// The pending or running capture completes as failed. With a captureId only that one, so a later one of somebody else goes on.
	void CancelCapture(std::uint64_t captureId = 0);
	Status GetStatus();
	std::shared_ptr<const CaptureResult> LatestResult();
	/// Called on the render thread when a capture completes or fails.
	void SetCompletionCallback(std::function<void(const CaptureResult&)> callback);
	std::filesystem::path CsvPath();

	/// Render thread, before Present: ends the frame's pass, so the overlay is not measured.
	void OnPresentBegin();
	/// Render thread, after Present: decodes, then begins the next pass.
	void OnPresentEnd();

	/// Whether to push ranges: a capture is armed, or the graph times the parts of the pass this thread records. Cheap.
	bool CommandBufferRangesActive() noexcept;
	/**
	 * @brief A range inside a graph pass (e.g. a part of DCLF's colour pass), in its VkCommandBuffer, when a capture selects a_name.
	 * The profiler measures one nesting level, so select these names without the enclosing pass's. The graph's own
	 * timestamps take it as a nested range (GpuTimingSource::RangeKind::Sub).
	 * @return Whether it was pushed: pass it to PopCommandBufferRange in the same command buffer.
	 */
	bool PushCommandBufferRange(void* a_nativeCommandBuffer, const char* a_name);
	void PopCommandBufferRange(void* a_nativeCommandBuffer, bool a_pushed);
}

#if defined(CS_RELEASE_PROFILE)
// Release builds have no counters, and the panels say so (DeviceInfo::built).
namespace GpuCounters
{
	inline bool Probe() { return false; }
	inline DeviceInfo GetDeviceInfo() { return {}; }
	inline std::vector<CounterInfo> Counters() { return {}; }
	inline std::vector<MetricRequest> DefaultMetrics() { return {}; }
	inline bool ParseMetric(std::string_view, MetricRequest&, std::string& error)
	{
		error = "GPU counters are not in Release builds";
		return false;
	}
	inline std::string FormatMetric(const MetricRequest& metric) { return metric.name; }
	inline std::string MetricLabel(const MetricRequest& metric) { return metric.name; }
	inline void RegisterVulkanDevice(const NativeVulkanDeviceInfo&, org::GraphHost&) {}
	inline bool DriverCountersRequested() { return false; }
	inline bool RequestCapture(const CaptureConfiguration&, std::uint64_t&, std::string& error)
	{
		error = "GPU counters are not in Release builds";
		return false;
	}
	inline void CancelCapture(std::uint64_t) {}
	inline Status GetStatus() { return {}; }
	inline std::shared_ptr<const CaptureResult> LatestResult() { return nullptr; }
	inline void SetCompletionCallback(std::function<void(const CaptureResult&)>) {}
	inline std::filesystem::path CsvPath() { return {}; }
	inline void OnPresentBegin() {}
	inline void OnPresentEnd() {}
	// Timestamp sub-ranges need no backend, so Release has them too (GpuCounters.cpp).
	bool CommandBufferRangesActive() noexcept;
	bool PushCommandBufferRange(void*, const char* a_name);
	void PopCommandBufferRange(void*, bool a_pushed);
}
#endif
