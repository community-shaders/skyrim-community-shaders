#pragma once

#include "Features/RemoteControl/GpuCounters.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @brief Internal to GpuCounters: the capture in flight, and the interface of the profiler backends (NvPerfVulkan.cpp and
 * IntelVulkan.cpp). The front end (GpuCounters.cpp) owns requests, status, the delay, the summary, the log and the CSV. A backend
 * owns its profiler: the passes, the ranges, and decoding samples into CaptureResult::rangeResults.
 */
namespace GpuCounters::detail
{
	// NVPW's enums (nvperf_host.h), so the metric helpers build without the SDK.
	inline constexpr std::uint8_t kCounter = 0, kRatio = 1, kThroughput = 2;
	inline constexpr std::uint8_t kRollupAvg = 0, kRollupSum = 3;
	inline constexpr std::uint16_t kSubmetricNone = 0, kSubmetricPerCycleActive = 10, kSubmetricPctOfPeakActive = 15, kSubmetricPctOfPeakElapsed = 16,
								   kSubmetricRatio = 21;
	// Intel's counters, reported under their plain names: summed over ranges (times, counts, bytes), or averaged by time (percentages,
	// ratios).
	inline constexpr std::uint8_t kPlainSummed = 100, kPlainAveraged = 101;

	std::vector<MetricRequest> NvPerfDefaultMetrics();
	/// A filter's trailing '*' matches a prefix. No filters: every range.
	bool RangeSelected(const std::vector<std::string>& a_filters, std::string_view a_name);

	/// Loads nvperf_grfx_host.dll by path before the first NVPW call: a missing delay-loaded import raises instead of failing. Sets
	/// a_device.libraryPath, and its error on failure.
	bool LoadHostLibrary(DeviceInfo& a_device);

	/// A rebuild of every epoch's graph, so that recordings kept across frames are recorded again. The host replaces the epochs' graphs at
	/// different times. Render thread.
	class WholeRebuild
	{
	public:
		void Ask(org::GraphHost& a_host, std::string_view a_why);
		/// Whether every epoch that had a graph at the last Ask has a new one. True before the first.
		bool Done(const org::GraphHost& a_host) const;

	private:
		std::vector<std::pair<std::uint32_t, std::uint64_t>> builds;  // per epoch with a graph, its build at Ask
	};

	/// The capture in flight, on the render thread.
	struct Capture
	{
		std::uint64_t id = 0;
		CaptureConfiguration configuration;
		std::uint32_t delayFrames = 0;    // left before the backend's first Advance
		std::uint32_t sample = 0;         // samples completed
		std::size_t passesSubmitted = 0;  // of the current sample
		std::size_t passesPerSample = 0;
		CaptureResult result;
	};

	/// The capture after a backend's Advance: running in a state, or finished (failed when error is set).
	struct Step
	{
		CaptureState state = CaptureState::Capturing;
		bool finished = false;
		std::string error;
	};
	inline Step Finished(std::string a_error) { return { .finished = true, .error = std::move(a_error) }; }

	class Backend
	{
	public:
		virtual ~Backend() = default;

		virtual const char* Profiler() const noexcept = 0;
		virtual std::vector<MetricRequest> DefaultMetrics() const = 0;
		/// Fills a_device, and sets its probed once the answer is final. The front end's mutex is held.
		virtual bool Probe(DeviceInfo& a_device) = 0;
		virtual std::vector<CounterInfo> Counters() const { return {}; }

		/// Render thread. False with a_error: the capture finishes as failed.
		virtual bool Begin(Capture& a_capture, const std::string& a_chipName, std::string& a_error) = 0;
		/// Render thread, before every Present, with the capture in flight or null.
		virtual void PresentBegin(Capture* a_capture) = 0;
		/// Render thread, after Present, once the capture's delay elapsed: decode a finished sample, begin the next pass.
		virtual Step Advance(Capture& a_capture) = 0;
		/// Render thread: the capture finished, failed or was cancelled. Closes what is open and sets result.metrics.
		virtual void End(Capture& a_capture) = 0;

		/// The passes seen on other queues since the last call, for the result's otherQueueRanges.
		std::vector<std::string> TakeOtherQueueRanges()
		{
			std::lock_guard lock(otherQueueMutex);
			const auto taken = std::exchange(otherQueueRanges, {});
			return { taken.begin(), taken.end() };
		}

		virtual bool CommandBufferRangesActive() const noexcept { return false; }
		virtual bool PushCommandBufferRange(void*, const char*) { return false; }
		virtual void PopCommandBufferRange(void*, bool) {}

	protected:
		/// Any thread: a pass began on a queue that is not measured.
		void NoteOtherQueue(const char* a_pass)
		{
			std::lock_guard lock(otherQueueMutex);
			otherQueueRanges.emplace(a_pass);
		}

	private:
		std::mutex otherQueueMutex;
		std::set<std::string> otherQueueRanges;
	};

	/// Null without NVPERF_ENABLED.
	std::unique_ptr<Backend> MakeNvPerfVulkanBackend(const NativeVulkanDeviceInfo& a_info, org::GraphHost& a_host);
	std::unique_ptr<Backend> MakeIntelVulkanBackend(const NativeVulkanDeviceInfo& a_info, org::GraphHost& a_host);
	/// The physical device's name (empty: unknown) and PCI vendor (0: unknown).
	std::string VulkanDeviceName(const NativeVulkanDeviceInfo& a_info);
	std::uint32_t VulkanVendor(const NativeVulkanDeviceInfo& a_info);
}
