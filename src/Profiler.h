#pragma once

#include <array>
#include <atomic>
#include <d3d11.h>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

/**
 * @brief GPU and CPU profiler: named ranges per frame with rolling statistics (average, p95, p99).
 *
 * GPU times come from two sources (GpuTimingSource::SelectedTimers, CS_GPU_TIMERS):
 * - d3d11 (default): a ring of frames with paired begin/end D3D11 timestamp queries around each range, plus the render
 *   graph's pass times (AddExternalSample).
 * - graph: the render graph's pass times only. Ranges keep their CPU times and have no GPU time. No D3D11 query is made,
 *   so this works without a D3D11 device or DXVK.
 */
class Profiler
{
public:
	static constexpr uint32_t kMaxTimers = 128;
	// Frames whose queries can be in flight at once. The render thread may run several frames ahead of the GPU
	// (nothing in the frame waits for it), and a frame's queries are read only once all of them are done.
	static constexpr uint32_t kFrameRing = 8;
	static constexpr uint32_t kHistorySize = 300;
	// Must exceed the longest legitimate gap between samples of a still-running pass;
	// the DynamicCubemaps state machine spreads its passes over 6 frames.
	static constexpr uint64_t kTimerRetireFrames = 60;

	using PerfEventCallback = std::function<void(std::string_view)>;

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

		/** @brief Gets the arithmetic mean of all buffered samples. */
		float GetAverage() const;

		/**
		 * @brief Gets an interpolated percentile from the buffered samples.
		 * @param p Percentile in [0, 100].
		 */
		float GetPercentile(float p) const;

	private:
		// Reuse one sorted snapshot for every percentile until the next sample arrives.
		mutable std::array<float, kHistorySize> sorted{};
		mutable bool sortedDirty = true;
	};

	/** @brief Snapshot of GPU/CPU timing data for a single named pass. */
	struct TimerResult
	{
		std::string name;
		float gpuTimeMs = 0.0f;
		// Rolling statistics, filled in only by GetStatistics.
		float avgMs = 0.0f;
		float p95Ms = 0.0f;
		float p99Ms = 0.0f;
		float cpuTimeMs = 0.0f;
		float cpuAvgMs = 0.0f;
		float cpuP95Ms = 0.0f;
		float cpuP99Ms = 0.0f;
		bool valid = false;
		// Share of recent samples whose begin and end timestamps landed in different DXVK submissions.
		// Such a span also counts any time the GPU sat idle waiting for the later submission, so it
		// overstates the pass; see Profiler.cpp.
		float splitFraction = 0.0f;

		const float* historyBuffer = nullptr;
		uint32_t historyHead = 0;
		uint32_t historyCount = 0;

		/**
		 * @brief Gets a history sample by age-ordered index (0 = oldest).
		 * @param index Zero-based index into the history ring buffer.
		 */
		float GetHistorySample(uint32_t index) const
		{
			if (!historyBuffer || index >= historyCount)
				return 0.0f;
			return historyBuffer[(historyHead - historyCount + index + kHistorySize) % kHistorySize];
		}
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

	/**
	 * @brief Creates timestamp query objects and prepares the frame ring buffer. With CS_GPU_TIMERS=graph it creates none,
	 * and the device and context may be null.
	 * @param device D3D11 device used to create query objects.
	 * @param context Device context used for issuing and collecting queries.
	 */
	void Initialize(ID3D11Device* device, ID3D11DeviceContext* context);

	/** @brief Releases all D3D11 query objects and resets state. */
	void Release();

	/**
	 * @brief Registers optional callbacks invoked at pass begin/end (e.g. for RenderDoc markers).
	 * @param beginCb Called with the pass name when a pass begins.
	 * @param endCb Called when a pass ends.
	 */
	void SetPerfEventCallbacks(PerfEventCallback beginCb, PerfEventCallback endCb)
	{
		beginPerfEvent = std::move(beginCb);
		endPerfEvent = std::move(endCb);
	}

	/**
	 * @brief Begins a new profiling frame and collects what finished since the last one. EndFrame calls it for the next frame
	 * while timing is active, so frames are contiguous and collection runs every frame, ranges or not.
	 */
	void BeginFrame();

	/**
	 * @brief Begins a named GPU/CPU timing pass within the current frame.
	 * @param name Pass identifier (e.g. "Feature::PassName"). Implicitly calls BeginFrame if needed.
	 */
	void BeginPass(std::string_view name);

	/** @brief Ends the current timing pass and records the CPU/GPU timestamps. */
	void EndPass();

	/**
	 * @brief Records a zero sample for a pass skipped on purpose this frame, so its row reads 0 instead of its last cost.
	 * @param name Pass identifier, as given to BeginPass or AddExternalSample. Ignored if that pass began this frame, has an
	 * external sample waiting for the next collection, or has no row yet.
	 * @note Needs an active profiler. A mark made while no profiling frame is open (before timing starts) waits for the next frame, and is dropped if none begins before EndFrame. Zero samples do not keep a row alive, so a pass skipped for kTimerRetireFrames retires. Ignored on a frame that ran out of timers.
	 */
	void MarkPassSkipped(std::string_view name);

	/** @brief Ends the current profiling frame, advances the ring buffer write cursor, and begins the next frame while timing is active. */
	void EndFrame();

	/**
	 * @brief Keeps GPU/CPU pass timing running for the next few frames; call it each frame a consumer reads the results.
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
	 * @brief True while a consumer asked for timings within its KeepActive window. Never before the first KeepActive: frame 0
	 * would otherwise read as inside an empty window, and the render graph would time every kept recording while a session loads.
	 */
	bool IsActive() const
	{
		const uint64_t until = activeUntilFrame.load(std::memory_order_relaxed);
		return until && frameCounter.load(std::memory_order_relaxed) <= until;
	}

	/**
	 * @brief Adds GPU time measured outside the D3D11 queries: the render graph's pass timestamps, and the
	 * Streamline interop buffers' own timestamps. Work submitted outside DXVK's command lists must not also be
	 * bracketed by a D3D11 timer, whose span would straddle the submission (see TimerResult::splitFraction).
	 *
	 * These timings are read back a frame or more late, several frames' at once or none in a frame. Each sample therefore names
	 * the render frame its work was submitted in, and the samples of one render frame make one history sample, taken once
	 * samples of kExternalSettleFrames later frames arrived. Times of one name within a frame add up.
	 * @param a_frame The render frame (State::frameCount) the work was submitted in.
	 */
	void AddExternalSample(std::string_view a_name, float a_gpuMs, uint64_t a_frame);

	/** @brief Whether the render graph times its passes on the GPU this session. Set once, when its runtime starts. */
	void SetGraphGpuTimes(bool a_on) { graphGpuTimes = a_on; }

	/** @brief False when no source can give a GPU time: no D3D11 queries, and the render graph times no pass. */
	bool GpuTimesAvailable() const { return d3d11Ranges || graphGpuTimes; }

	/** @brief Gets the live timings and history from the last collected frame. Rolling statistics are left at zero; see GetStatistics. */
	const std::vector<TimerResult>& GetResults() const { return results; }

	/**
	 * @brief Computes the rolling CPU and GPU statistics of every tracked pass.
	 * Re-sorts every history that gained samples since the last call, so callers should throttle it.
	 * Not synchronized: call it only on the thread that calls EndFrame, like GetResults.
	 * @param timerPrefix Includes only passes starting with this prefix, or all passes when empty.
	 */
	std::vector<TimerResult> GetStatistics(std::string_view timerPrefix = {}) const;

	/**
	 * @brief Gets the present-cadence frame interval statistics, tracked even while GPU timing is off.
	 * Re-sorts the history if it gained a sample, so callers should throttle it.
	 * Not synchronized: call it only on the thread that calls EndFrame, like GetResults.
	 */
	FrameStats GetFrameStats() const;

	/** @brief Gets the sum of every pass's current GPU time (the values GetResults gives), in milliseconds. */
	float GetTotalTimeMs() const { return totalTimeMs; }

	/** @brief Gets the sum of every pass's current CPU time, in milliseconds. */
	float GetCpuTotalTimeMs() const { return cpuTotalTimeMs; }

	/** @brief Resets all timer history and results. */
	void ClearTimers()
	{
		results.clear();
		knownTimers.clear();
		knownTimerIndex.clear();
		collectedFrames = 0;
		lastLoggedFrame = 0;
		totalTimeMs = 0.0f;
		cpuTotalTimeMs = 0.0f;
	}

	/**
	 * @brief Removes all timers whose names start with the given feature prefix.
	 * @param featureName Feature name; timers matching "featureName::*" are removed.
	 */
	void ClearTimersForFeature(const std::string& featureName)
	{
		std::string prefix = featureName + "::";
		std::erase_if(knownTimers, [&prefix](const KnownTimer& kt) {
			return kt.name.starts_with(prefix);
		});
		RebuildTimerIndex();
	}

private:
	/** @brief Pass names marked skipped for one frame. The string slots are reused, so marking allocates only on first use. */
	struct SkipMarks
	{
		std::vector<std::string> names;
		uint32_t count = 0;

		void Add(std::string_view name);
	};

	struct FrameQueries
	{
		winrt::com_ptr<ID3D11Query> disjoint;
		struct TimerPair
		{
			winrt::com_ptr<ID3D11Query> begin;
			winrt::com_ptr<ID3D11Query> end;
			std::string name;
			LARGE_INTEGER cpuBegin{};
			float cpuMs = 0.0f;
			uint64_t submissionAtBegin = 0;
			bool split = false;
		};
		std::vector<TimerPair> timers;
		uint32_t activeCount = 0;
		SkipMarks skipped;
		// A pass began past kMaxTimers, so a marked pass may have run untimed.
		bool overflowed = false;
		bool inFlight = false;
	};

	ID3D11DeviceContext* context = nullptr;
	// D3D11 timestamp queries around the ranges (CS_GPU_TIMERS=d3d11). Off, a range has its CPU time only.
	bool d3d11Ranges = true;
	bool graphGpuTimes = true;
	// Without D3D11 queries: the open range, the CPU times of the frame being recorded, and those of the frames ended
	// since the last collection.
	std::string cpuRangeName;
	LARGE_INTEGER cpuRangeBegin{};
	std::unordered_map<std::string, float> cpuFrame;
	// Graph mode: each closed frame's CPU times, one sample each at the next collection.
	std::vector<std::unordered_map<std::string, float>> closedCpuFrames;
	// Graph mode: the skip marks of the frame being recorded, and those of each closed frame, beside closedCpuFrames.
	SkipMarks cpuSkipped;
	std::vector<SkipMarks> closedCpuSkipped;

	FrameQueries frames[kFrameRing];
	uint32_t writeFrame = 0;
	uint32_t readFrame = 0;  // the oldest frame not yet collected
	bool initialized = false;
	bool frameActive = false;
	bool passOpen = false;
	// The current frame is not timed: every slot of the ring still holds a frame the GPU has not finished.
	// Its passes still emit their perf events.
	bool frameSkipped = false;
	static double QpcTicksToMs();

	uint64_t lastLoggedFrame = 0;
	double cpuTicksToMs = QpcTicksToMs();
	std::atomic<uint64_t> frameCounter{ 0 };
	std::atomic<uint64_t> activeUntilFrame{ 0 };
	RollingHistory frameHistory;
	int64_t lastFrameTicks = 0;

	PerfEventCallback beginPerfEvent;
	PerfEventCallback endPerfEvent;

	std::vector<TimerResult> results;

	struct KnownTimer
	{
		std::string name;
		RollingHistory gpu;
		RollingHistory cpu;
		RollingHistory split;
		uint64_t lastSampleFrame = 0;  // frameCounter at its last sample
	};
	// External samples by the render frame they were submitted in, until that frame settles (AddExternalSample).
	static constexpr uint64_t kExternalSettleFrames = 2;
	static constexpr size_t kMaxExternalFrames = 16;
	std::map<uint64_t, std::unordered_map<std::string, float>> pendingExternal;
	std::vector<KnownTimer> knownTimers;
	std::unordered_map<std::string, size_t> knownTimerIndex;
	/** @brief Skip marks made before the frame's first BeginPass; they join that frame. */
	SkipMarks pendingSkipped;
	uint64_t collectedFrames = 0;
	// DXVK's submission counter (dxvkGetSubmissionCounter), or null on native D3D11 or an older DXVK.
	const volatile uint64_t* submissionCounter = nullptr;
	float totalTimeMs = 0.0f;
	float cpuTotalTimeMs = 0.0f;

	/** @brief Without D3D11 queries: the CPU times of the frames ended since the last call; false when none ended. */
	bool CollectCpuFrame(std::unordered_map<std::string, std::pair<float, float>>& activeTimers);
	/** @brief Collects every frame the GPU has finished, oldest first, then rebuilds the results. */
	void CollectResults();
	/** @brief Pushes one history sample per name for each settled render frame of external samples; false when none settled. */
	bool CollectExternalFrames(std::unordered_map<std::string, std::pair<float, float>>& activeTimers);
	/** @brief Whether an external sample of this name waits for its frame to settle. */
	bool ExternalPending(const std::string& a_name) const;
	/** @brief The timer of this name, made on first use. */
	KnownTimer& Known(const std::string& a_name);
	/** @brief Reads one finished frame's queries into the timers' histories; false while the GPU is not done with it. */
	bool CollectFrame(FrameQueries& frame, std::unordered_map<std::string, std::pair<float, float>>& activeTimers);

	/** @brief Pushes a zero sample for each marked pass that has a row, did not run this frame (a_ran) and has no external sample waiting. */
	void PushSkipSamples(const SkipMarks& a_marks, const std::function<bool(const std::string&)>& a_ran);

	/** @brief Drops timers that have not been sampled for kTimerRetireFrames, so disabled passes stop reporting stale values. */
	void RetireStaleTimers();
	void LogResultsIfRequested();

	/** @brief Repoints knownTimerIndex at the current knownTimers positions after an erase. */
	void RebuildTimerIndex();
};
