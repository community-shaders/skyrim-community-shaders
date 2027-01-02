#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

template <typename T>
class CircularBuffer
{
	std::vector<T> data = {};
	size_t headIdx = 0;

public:
	CircularBuffer(size_t size)
	{
		size = std::max((size_t)1, size);
		data.resize(size);
	}
	CircularBuffer() :
		CircularBuffer(1) {}

	void Resize(size_t newSize)
	{
		if (data.size() == newSize)
			return;
		data.resize(newSize);
		if (headIdx >= newSize)
			headIdx = 0;
	}

	void Push(const T& val)
	{
		data[headIdx++] = val;
		if (headIdx >= data.size())
			headIdx = 0;
	}

	std::span<const T> GetData() const { return { data }; }
	size_t GetHeadIdx() const { return headIdx; }
};

/** @brief The numbers the performance overlay shows. Kept once a present on the render thread, which also draws them. */
class OverlayMetrics
{
public:
	/** @brief A stream of frame times and what the overlay shows of it. */
	struct Rates
	{
		CircularBuffer<float> history;  // ms, oldest at the head
		// Means over the last readout interval
		float ms = 0.0f;
		float fps = 0.0f;
		// Over the history. The 1% low shows uneven frames, which an average hides.
		float avgFps = 0.0f;
		float lowFps = 0.0f;
		float minMs = 0.0f;
		float maxMs = 0.0f;
		float graphTop = 50.0f;  // up at once, down slowly

		void SetMs(float a_ms);
		void Summarise();
	};
	Rates rendered;
	Rates presented;  // the generated frames too; only while frame generation runs
	Rates updates;    // passes of the game's main loop; only the history's numbers

	CircularBuffer<float> inputRates;  // mouse events a second, one a rendered frame
	float inputGraphTop = 1000.0f;

	bool frameGeneration = false;
	float frameMs = 0.0f;  // the last frame's own time

	/// The threads' CPU times are per frame or pass, busy is a share of the wall clock.
	struct Readout
	{
		float maxPresentMs = 0.0f;  // longest interval
		float rendersPerS = 0.0f;
		float renderCpuMs = 0.0f;
		float renderBusy = 0.0f;
		float waitMs = 0.0f;       // for the GPU or the display, a frame
		float submitCpuMs = 0.0f;  // native only
		float submitBusy = 0.0f;
		float mainCpuMs = 0.0f;
		float mainBusy = 0.0f;
		float mainPassesPerS = 0.0f;  // game updates
		float laneStepsPerS = 0.0f;   // simulation lane
		float mousePerS = 0.0f;
		float padPerS = 0.0f;        // while a pad is connected
		bool rendersOnMain = false;  // the main thread renders and presents
	};
	Readout readout;

	/** @brief What reaches the screen: with frame generation its frames too. */
	const Rates& Shown() const { return frameGeneration ? presented : rendered; }

	/**
	 * @brief Once a present.
	 * @param a_historySize The frames the histories hold.
	 * @param a_readoutSeconds How long the readouts average over.
	 * @param a_visible Whether the overlay is drawn. The graphs' tops are only kept then.
	 */
	void Update(int a_historySize, float a_readoutSeconds, bool a_visible);

private:
	/** @brief Running totals. A readout is the difference between two of them. */
	struct Counters
	{
		double waitMs = 0.0;  // the presenting thread blocked on the GPU or the display
		double renderCpuMs = 0.0;
		double mainCpuMs = 0.0;
		double submitCpuMs = 0.0;
		std::uint64_t passes = 0;
		std::uint64_t laneSteps = 0;
		std::uint64_t snapshot = 0;
		std::uint64_t mouseEvents = 0;
		std::uint64_t padPolls = 0;
		bool padConnected = false;

		static Counters Now();
	};

	/// What the readout interval added up so far.
	struct Window
	{
		Counters start;
		double seconds = 0.0;
		double presentMs = 0.0;
		std::uint32_t presents = 0;
		float maxPresentMs = 0.0f;
		std::uint32_t renders = 0;
		double generatedMs = 0.0;  // the time with frame generation on, and the frames it presented
		double generatedPresents = 0.0;
	};
	Window window;

	void Resize(int a_historySize);
	void UpdateInput(float a_seconds);
	/** @brief Sets presentedMs, and returns how many frames were presented since the last call. */
	double CountPresented(float a_seconds, std::size_t a_rendered);
	void MakeReadout();

	std::int64_t lastUpdate = 0;  // Util::ClockTicks
	std::optional<std::uint64_t> lastMouseEvents;

	float presentedMs = 0.0f;
	std::uint64_t lastPresentedFrames = 0;
	/// Seconds the FSR-FG presented-frame counter has not advanced. A swapchain recreate stops it for good.
	float presentedStalledSeconds = 0.0f;
};
