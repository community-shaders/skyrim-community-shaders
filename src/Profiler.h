#pragma once

#include <array>
#include <atomic>
#include <span>
#include <string>
#include <vector>

/**
 * @brief The render graph's GPU time per pass and present, with rolling statistics (average, p95, p99).
 *
 * Times are taken only while a consumer asks for them (KeepActive). Everything but KeepActive and IsActive belongs to the thread that
 * calls EndFrame.
 */
class Profiler
{
public:
	static constexpr uint32_t kHistorySize = 300;
	// Must exceed the longest legitimate gap between samples of a still-running pass;
	// the DynamicCubemaps state machine spreads its passes over 6 frames.
	static constexpr uint64_t kTimerRetireFrames = 60;

	/** @brief Circular buffer tracking per-timer timing samples with statistics. */
	struct RollingHistory
	{
		float history[kHistorySize]{};
		uint32_t head = 0;
		uint32_t count = 0;
		float lastMs = 0.0f;

		/** @brief Appends a timing sample, overwriting the oldest if full. */
		void PushSample(float ms)
		{
			history[head] = ms;
			head = (head + 1) % kHistorySize;
			if (count < kHistorySize)
				count++;
			lastMs = ms;
			sortedDirty = true;
		}

		/** @brief A sample by age, 0 for the oldest of count. */
		float GetSample(uint32_t index) const { return history[(head + kHistorySize - count + index) % kHistorySize]; }

		/** @brief Gets the arithmetic mean of all buffered samples. */
		float GetAverage() const;

		/**
		 * @brief Gets an interpolated percentile from the buffered samples. Sorts them again if one was added since the last call, so
		 * callers should throttle it.
		 * @param p Percentile in [0, 100].
		 */
		float GetPercentile(float p) const;

	private:
		// Reuse one sorted snapshot for every percentile until the next sample arrives.
		mutable std::array<float, kHistorySize> sorted{};
		mutable bool sortedDirty = true;
	};

	/** @brief One pass's GPU time in one present. */
	struct PassTime
	{
		std::string name;
		float ms = 0.0f;
	};

	/** @brief A pass and its times, one sample for each present that ran it. */
	struct Timer
	{
		std::string name;
		RollingHistory gpu;
		uint64_t lastFrame = 0;  // frameCounter at its last sample
	};

	/** @brief Rolling wall-clock statistics of the interval between EndFrame calls. */
	struct FrameStats
	{
		float lastMs = 0.0f;
		float avgMs = 0.0f;
		float p95Ms = 0.0f;
		float p99Ms = 0.0f;
		uint32_t count = 0;
	};

	/** @brief Ends a frame, and drops the timers that had no sample for kTimerRetireFrames. */
	void EndFrame();

	/**
	 * @brief Keeps pass timing running for the next few frames; call it each frame a consumer reads the results.
	 * @param frameCount Frames to stay active for. Timing stops once no consumer has asked within that window.
	 * A shorter request never cuts a longer one short, so the overlay cannot end a DevBench window.
	 */
	void KeepActive(uint32_t frameCount = 2)
	{
		const uint64_t until = frameCounter.load(std::memory_order_relaxed) + frameCount;
		uint64_t current = activeUntilFrame.load(std::memory_order_relaxed);
		while (current < until && !activeUntilFrame.compare_exchange_weak(current, until, std::memory_order_relaxed)) {
		}
	}
	/**
	 * @brief True while a consumer asked for timings within its KeepActive window. Never before the first KeepActive, or the render
	 * graph would time every kept recording while a session loads.
	 */
	bool IsActive() const
	{
		const uint64_t until = activeUntilFrame.load(std::memory_order_relaxed);
		return until && frameCounter.load(std::memory_order_relaxed) <= until;
	}

	/** @brief Adds one complete present's passes. The times of one name add up to one sample. */
	void AddFrame(std::span<const PassTime> a_passes);

	/** @brief Whether the render graph times its passes on the GPU this session. Set once, when its runtime starts. */
	void SetGraphGpuTimes(bool a_on) { graphGpuTimes = a_on; }

	/** @brief False when nothing gives a GPU time: the render graph times no pass. */
	bool GpuTimesAvailable() const { return graphGpuTimes; }

	/** @brief The passes in the order first seen. A pass that stopped keeps its last time until it is dropped. */
	const std::vector<Timer>& GetTimers() const { return timers; }

	/** @brief The sum of the last complete present's passes, in milliseconds. */
	float GetTotalTimeMs() const { return lastTotalMs; }

	/** @brief The frame interval's statistics, tracked even while GPU timing is off. Throttle it like GetPercentile. */
	FrameStats GetFrameStats() const;

private:
	bool graphGpuTimes = true;
	std::atomic<uint64_t> frameCounter{ 0 };
	std::atomic<uint64_t> activeUntilFrame{ 0 };
	RollingHistory frameHistory;
	int64_t lastFrameTicks = 0;
	std::vector<Timer> timers;
	float lastTotalMs = 0.0f;
};
