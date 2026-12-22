#pragma once

#include "Menu.h"
#include "OverlayFeature.h"
#include "PerformanceOverlay/ABTesting/ABTestAggregator.h"
#include "Utils/PerfUtils.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <variant>

// Forward declarations
struct DrawCallRow;

// Special shader type enum for summary rows
enum class SpecialShaderType
{
	Total = -1,
	Other = -2,
	CSPasses = -3,
	Present = -4
};

// Constants for special draw call values
static constexpr int kDrawCallsNotApplicable = -1;  // Special value to indicate draw calls are not applicable

struct DrawCallRow
{
	std::string label;
	int shaderType;  // Use int for consistency with the rest of the codebase
	int drawCalls;
	float frameTime;
	float percent;
	float costPerCall;
	std::string tooltip;
	bool enabled;
	std::optional<float> testFrameTime;
	std::optional<float> testCostPerCall;
};

struct ShaderRow
{
	std::string label;
	int type;
	std::string tooltip;
};

// Legend and configuration structures
struct ColumnLegend
{
	std::string header;
	Util::ColoredTextLines tooltip;
};

struct ABTestLegends
{
	ColumnLegend shaderType;
	ColumnLegend aAvg;
	ColumnLegend bAvg;
	ColumnLegend delta;
	ColumnLegend aMedian;
	ColumnLegend bMedian;
	ColumnLegend medianDelta;
};

struct DrawCallLegends
{
	ColumnLegend shaderType;
	ColumnLegend drawCalls;
	ColumnLegend frameTime;
	ColumnLegend costPerCall;
	ColumnLegend testFrameTime;
	ColumnLegend testCostPerCall;
};

struct ColumnConfig
{
	std::string header;
	std::function<void(const DrawCallRow&, int colIdx)> cellRender;
	std::function<bool(const DrawCallRow&, const DrawCallRow&, bool)> sortFunc;
	std::function<void()> headerTooltip;
};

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

	/** @brief Empties the buffer without changing its size: every slot back to T{}. */
	void Clear()
	{
		std::fill(data.begin(), data.end(), T{});
		headIdx = 0;
	}

	std::span<const T> GetData() const { return { data }; }
	size_t GetHeadIdx() const { return headIdx; }
};

/**
 * @brief Visual layout of the performance overlay window. Every style reads the same metrics; only the presentation differs.
 * Stored as an int in the settings, so the order is part of the saved format: append new styles before Count.
 */
enum class PerfOverlayStyle : int
{
	Classic = 0,  ///< The original layout: FPS table, draw call table, render pass graph, VRAM bar
	OSD,          ///< On-screen display: coloured labels, aligned values with units, a spike-style frametime graph
	CompactBar,   ///< A single line of key numbers with a small sparkline
	Analysis,     ///< Now / Avg / Min / Max table with a framed graph and a target frametime line
	Minimal,      ///< One large FPS number with frametime and 1% low beneath
	Count
};

struct PerformanceOverlay : OverlayFeature
{
	static constexpr std::string_view kWindowId = "###PerformanceOverlay";
	/// Window of the non-Classic styles: they auto-size to their content, so they don't share the Classic window's size.
	static constexpr std::string_view kStyledWindowId = "###PerformanceOverlayStyled";

	// ============================================================================
	// VIRTUAL OVERRIDES (Feature.h interface)
	// ============================================================================
	std::string GetName() override { return "Performance Overlay"; }
	virtual std::string GetDisplayName() override { return T("feature.performance_overlay.name", "Performance Overlay"); }
	std::string GetShortName() override { return "PerformanceOverlay"; }
	virtual bool IsCore() const override { return true; }
	virtual bool IsInMenu() const override { return true; }
	// Drawn on the Profiling page (ProfilingRenderer::RenderPage) as one of its tools, not as its own list entry.
	bool IsInFeatureList() const override { return false; }
	bool IsOverlayVisible() const override;
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.performance_overlay.description", "Real-time performance monitoring system that displays FPS, frame times, draw calls, VRAM usage, and detailed shader performance analysis."),
			{ T("feature.performance_overlay.key_feature_1", "Real-time FPS and frame time monitoring with configurable update intervals"),
				T("feature.performance_overlay.key_feature_2", "Interactive draw call analysis with per-shader type performance breakdown"),
				T("feature.performance_overlay.key_feature_3", "VRAM usage monitoring with visual progress bars"),
				T("feature.performance_overlay.key_feature_4", "Frame time graphs for pre and post-frame generation analysis"),
				T("feature.performance_overlay.key_feature_5", "A/B testing support for performance comparison between configurations"),
				T("feature.performance_overlay.key_feature_6", "Color-coded performance metrics with customizable thresholds"),
				T("feature.performance_overlay.key_feature_7", "Movable overlay window with persistent positioning") } };
	}
	virtual void DrawSettings() override;

	/** @brief Collects the frame metrics. Call once per present, independent of whether the
	 *         overlay is drawn -- a metric that only advances while visible reports the hidden
	 *         interval as one huge frame when it returns. */
	void UpdateMetrics();
	virtual void DataLoaded() override;
	void DrawOverlay() override;
	// Settings persistence and defaults
	void SaveSettings(json& j) override;
	void LoadSettings(json& j) override;
	void RestoreDefaultSettings() override;

	// ============================================================================
	// STYLED LAYOUTS (PerformanceOverlay/OverlayStyles.cpp)
	// ============================================================================
	/** @brief Draws the overlay window in one of the non-Classic styles. */
	void DrawStyledOverlay();

	/**
	 * @brief Draws the Classic layout's sections into the open overlay window: the FPS readout, frametime
	 * graphs, draw calls table, render pass graph and VRAM, each under a heading, at a fixed content width.
	 * @param mainRows Per shader type draw call rows.
	 * @param summaryRows CS passes, Present, Other and Total rows.
	 */
	void DrawClassicStyle(const std::vector<DrawCallRow>& mainRows, const std::vector<DrawCallRow>& summaryRows);
	void DrawOSDStyle();
	void DrawCompactBarStyle();
	void DrawAnalysisStyle();
	void DrawMinimalStyle();
	/** @brief The style the settings select, clamped to a valid value. */
	PerfOverlayStyle GetStyle() const;
	/** @brief The frame timing rows: present interval, each thread's CPU time, main passes against rendered frames. */
	void DrawFrameTiming(float a_width);
	/** @brief The game update graph: each main-loop pass's interval, with the update rate's average and 1% low. */
	void DrawUpdateGraph(float a_width);
	/** @brief The input rate graph: the input thread's mouse events a second at each rendered frame (native only). */
	void DrawInputGraph(float a_width);

	// ============================================================================
	// A/B TESTING FUNCTIONS
	// ============================================================================
	void DrawABTestSection(const std::vector<DrawCallRow>& allRows);
	void DrawABTestResultsTable();
	void DrawABTestStatisticalValidity(const Menu::ThemeSettings& theme, const ABTestAggregator& aggregator) const;
	void ConvertABTestResultsToRows(const std::vector<AggregatedDrawCallStats>& results, std::vector<DrawCallRow>& mainRows, std::vector<DrawCallRow>& summaryRows) const;
	ABTestLegends BuildABTestLegends(const Menu::ThemeSettings& theme) const;
	std::vector<ColumnConfig> BuildABTestResultsTableColumns(const Menu::ThemeSettings& theme, const ABTestLegends& legends) const;
	static ABTestAggregator& GetABTestAggregator();

	// ============================================================================
	// TABLE BUILDING AND RENDERING FUNCTIONS
	// ============================================================================
	void DrawDrawCallsTable(const std::vector<DrawCallRow>& mainRows, const std::vector<DrawCallRow>& summaryRows);
	DrawCallLegends BuildDrawCallLegends(const Menu::ThemeSettings& theme, bool anyTestData) const;
	std::vector<ColumnConfig> BuildDrawCallTableColumns(const Menu::ThemeSettings& theme, const DrawCallLegends& legends, bool anyTestData);
	std::pair<std::vector<DrawCallRow>, std::vector<DrawCallRow>> BuildDrawCallRows(bool a_timePasses) const;
	std::function<void(int, int, const DrawCallRow&)> CreateTableRowHandler(const std::vector<ColumnConfig>& columns);

	// ============================================================================
	// EVENT HANDLING FUNCTIONS
	// ============================================================================
	void HandleShaderToggle(const DrawCallRow& row, bool wasEnabled);
	void HandleTotalRowToggle();

	// ============================================================================
	// TEST DATA MANAGEMENT FUNCTIONS
	// ============================================================================
	void UpdateShaderTestData(int shaderType, float frameTime, float costPerCall);
	void UpdateAllShaderTestData();
	void UpdateShaderTestDataEntry(int shaderType, float frameTime, float costPerCall, float percent = 0.0f);
	void UpdateSummaryTestData(float smoothedFrameTime, float otherFrameTime, float otherPercent, float totalCostPerCall);
	std::string GetTestDataTooltip() const;

	// ============================================================================
	// PERFORMANCE OVERLAY STATE MANAGEMENT
	// ============================================================================

	struct State
	{
		// Frame time history buffers
		CircularBuffer<float> frameTimeHistory;
		CircularBuffer<float> postFGFrameTimeHistory;
		// Game update intervals (ms, one a main-loop pass) and input events a second (one a rendered frame)
		CircularBuffer<float> updateTimeHistory;
		CircularBuffer<float> inputRateHistory;

		// State flags
		bool isFrameGenerationActive = false;

		// Performance counters
		int64_t frequency = 0;
		int64_t lastFrameCounter = 0;
		int64_t currentFrameCounter = 0;

		// Current frame metrics
		float frameTimeMs = 0.0f;
		float fps = 0.0f;
		float postFGFrameTimeMs = 0.0f;
		float postFGFps = 0.0f;

		// Smoothed metrics
		float smoothFps = 0.0f;
		float smoothFrameTimeMs = 0.0f;
		uint64_t lastPresentedFrames = 0;
		/// Seconds the FSR-FG presented-frame counter has not advanced. A swapchain recreate stops
		/// it permanently, and holding the last derived rate then reports a stale figure forever.
		float presentedStalledSeconds = 0.0f;
		float presentedAccum = 0.0f;
		float presentedElapsed = 0.0f;
		float postFGSmoothFps = 0.0f;
		float postFGSmoothFrameTimeMs = 0.0f;

		// Average and 1% low, over the history the graphs draw. The 1% low is the mean of the worst
		// one percent of frame intervals expressed as a frame rate: a mean alone cannot distinguish
		// evenly delivered frames from the same average delivered unevenly, which is what is felt.
		float avgFps = 0.0f;
		float low1PctFps = 0.0f;
		float postFGAvgFps = 0.0f;
		float postFGLow1PctFps = 0.0f;
		float windowMinFrameTimeMs = 0.0f;  // Fastest frame in the history
		float windowMaxFrameTimeMs = 0.0f;  // Slowest frame in the history
		float postFGWindowMinFrameTimeMs = 0.0f;
		float postFGWindowMaxFrameTimeMs = 0.0f;

		// Update timing using QueryPerformanceCounter
		float updateTimer = 0.0f;
		LARGE_INTEGER overlayTimingFrequency = { 0 };
		LARGE_INTEGER lastUpdateTime = { 0 };

		// The frame time graph's range
		float smoothedMinFrameTime = 0.0f;
		float smoothedMaxFrameTime = 50.0f;
		// The update and input graphs' tops, as the frame time graph's: up at once, down slowly.
		float updateGraphMax = 50.0f;
		float inputGraphMax = 1000.0f;

		// The game update rate's average and 1% low, over the update graph's history.
		float avgUpdates = 0.0f;
		float low1PctUpdates = 0.0f;

		// The input thread's mouse events (Raw Input reports or its DirectInput reads) and gamepad polls at the last rendered frame.
		std::uint64_t lastMouseEvents = 0;
		std::uint64_t lastPadPolls = 0;
		bool inputSeen = false;

		/// The readouts' window (UpdateInterval): its presents, and each counter at its start.
		struct Window
		{
			double presentMs = 0.0;
			std::uint32_t presents = 0;
			float maxPresentMs = 0.0f;
			std::uint32_t renders = 0;  // render-thread frames (UpdateMetrics calls)
			double waitMs = 0.0;        // the presenting thread blocked on the GPU or the display
			double renderCpuMs = 0.0;
			double mainCpuMs = 0.0;
			double submitCpuMs = 0.0;
			std::uint64_t passes = 0;
			std::uint64_t laneSteps = 0;
			std::uint64_t snapshot = 0;
			std::uint64_t mouseEvents = 0;
			std::uint64_t padPolls = 0;
			bool started = false;
		};
		Window window;

		/// What the frame timing rows show, from the last whole window. Zero where nothing was measured.
		struct Readout
		{
			float presentMs = 0.0f;      // mean present-to-present interval
			float maxPresentMs = 0.0f;   // longest interval in the window
			float presentsPerS = 0.0f;
			float rendersPerS = 0.0f;
			float renderCpuMs = 0.0f;    // the render thread's CPU time a frame
			float renderBusy = 0.0f;     // its share of the wall clock
			float waitMs = 0.0f;         // the render thread's wait for the GPU or the display, a frame
			float submitCpuMs = 0.0f;    // the submission thread's CPU time a frame (native)
			float submitBusy = 0.0f;
			float mainCpuMs = 0.0f;      // the main thread's CPU time a pass
			float mainBusy = 0.0f;
			float mainPassesPerS = 0.0f; // main-loop passes (game updates) a second
			float laneStepsPerS = 0.0f;  // simulation lane steps a second
			float mousePerS = 0.0f;      // the input thread's mouse events a second
			float padPerS = 0.0f;        // its gamepad polls a second, while a pad is connected
			bool rendersOnMain = false;  // d3d11 and guest: the main thread renders and presents
		};
		Readout readout;
	};
	State state;

	// ============================================================================
	// SETTINGS STRUCTURE
	// ============================================================================
	struct Settings
	{
		// Performance threshold constants
		static constexpr float kSmoothingFactor = 0.15f;                  // Smoothing factor: 0.1f = slow, 0.3f = fast.
		static constexpr float kFrameTimeGoodThreshold = 2.0f;            // ms - Good performance threshold
		static constexpr float kFrameTimeWarningThreshold = 5.0f;         // ms - Warning performance threshold
		static constexpr float kCostPerCallGoodThreshold = 0.05f;         // ms/call - Good cost per call threshold
		static constexpr float kCostPerCallWarningThreshold = 0.2f;       // ms/call - Warning cost per call threshold
		static constexpr float kMicrosecondThreshold = 0.01f;             // ms - Threshold for showing microseconds
		static constexpr float kPercentDisplayThreshold = 0.01f;          // Minimum percent difference to display
		static constexpr float kGraphSpreadMultiplier = 2.0f;             // Standard deviation multiplier for graph range
		static constexpr float kGraphMinSpread = 2.0f;                    // ms - Minimum graph spread
		static constexpr float kGraphMaxSpread = 20.0f;                   // ms - Maximum graph spread
		static constexpr float kGraphMaxRangeMs = 100.0f;                 // ms - The frame time graph's highest top
		static constexpr float kUpdateGraphMaxRangeMs = 250.0f;           // ms - The update graph's highest top: a long update shows whole
		static constexpr float kInputGraphMinRange = 125.0f;              // events/s - The input graph's lowest top
		static constexpr float kMaxUpdateInterval = 2.0f;                 // seconds - Maximum update interval
		static constexpr float kDefaultWindowPadding = 10.0f;             // pixels - Default window padding
		static constexpr float kClassicBaseWidth = 320.0f;                // pixels - Classic content width for FPS, graphs and VRAM
		static constexpr float kDrawCallsTableWidth = 460.0f;             // pixels - Classic content width with the draw calls table or pass graph
		static constexpr float kDrawCallsTestTableWidth = 620.0f;         // pixels - Classic content width while the table shows test columns
		static constexpr ImVec2 kClassicWindowPadding = { 10.0f, 8.0f };  // pixels - Classic window padding
		static constexpr ImVec2 kClassicCellPadding = { 6.0f, 2.0f };     // pixels - Classic draw calls table cell padding
		static constexpr float kDefaultFrameTimeMs = 16.67f;              // ms - Default frame time (60 FPS)
		static constexpr int kMinFrameHistorySize = 120;                  // 2s @ 60fps, 0.5s @ 240fps
		static constexpr int kMaxFrameHistorySize = 1800;                 // 30s @ 60fps, 7.5s @ 240fps
		static constexpr float kMinTargetFPS = 30.0f;                     // Target FPS slider range
		static constexpr float kMaxTargetFPS = 360.0f;
		static constexpr float kStutterRatio = 2.0f;  // A frame this many times the smoothed frametime counts as a stutter

		bool ShowWeatherPicker = false;  // standalone weather picker window, independent of the overlay
		bool ShowDrawCalls = true;
		bool ShowCSPasses = true;
		// The per-pass rows and graph. Off by default: timing every pass costs GPU time while the overlay shows them.
		bool ShowPassBreakdown = false;
		bool ShowVRAM = true;
		bool ShowFPS = true;
		bool ShowPreFGFrameTimeGraph = true;
		bool ShowPostFGFrameTimeGraph = true;
		bool ShowUpdateGraph = true;
		bool ShowInputGraph = true;
		float UpdateInterval = 0.5f;
		int FrameHistorySize = 600;  // 10s @ 60fps, 2.5s @ 240fps
		float TextSize = 1.0f;

		float BackgroundOpacity = 0.5f;
		bool ShowBorder = true;
		ImVec2 Position = ImVec2(10.f, 10.f);
		bool PositionSet = false;

		// Visual style (PerfOverlayStyle) and the options the non-Classic styles share
		int Style = static_cast<int>(PerfOverlayStyle::Classic);
		float TargetFPS = 60.0f;        // Colours readouts and places the graph's target line
		bool ColorCodeValues = true;    // FPS and frametime coloured by how they compare to the target
		bool HighlightStutters = true;  // Graph columns with a stutter are drawn in the error colour

		// Profiler groups (a feature's short name, or another timer prefix) left out of the render pass graph.
		// A list of hidden groups, so a feature that starts reporting later shows up by default.
		std::vector<std::string> HiddenProfilerGroups;
	};
	Settings settings;

	/**
	 * @brief Whether the overlay's render pass graph includes a profiler group.
	 * @param group Profiler group: the timer name prefix before "::", a feature's short name for features.
	 */
	bool IsProfilerGroupShown(std::string_view group) const;

	/**
	 * @brief Shows or hides a profiler group in the overlay's render pass graph, and marks the settings changed.
	 * Safe to call from any feature's page, not only this one's.
	 * @param group Profiler group: the timer name prefix before "::", a feature's short name for features.
	 * @param shown True to include the group's passes.
	 */
	void SetProfilerGroupShown(std::string_view group, bool shown);

	/**
	 * @brief Turns the overlay window on or off (Menu::Settings::ShowPerformanceOverlay) and saves it at once.
	 * @param shown True to show the overlay while the global overlay toggle is on.
	 */
	void SetShowInOverlay(bool shown);

private:
	// ============================================================================
	// PRIVATE DATA STRUCTURES
	// ============================================================================
	struct TestData
	{
		float frameTime;
		float costPerCall;
		float percent;
	};

	enum class TestDataSource
	{
		None,
		ABTest_VariantB,
		ManualShaderToggle
	};

	// A/B testing settings diff data
	std::vector<SettingsDiffEntry> settingsDiff;
	bool settingsDiffLoaded = false;

	/// Where the window was put while no position is saved; cleared once one is.
	std::optional<ImVec2> defaultPlacement;

	/** @brief The settings' render pass picker: a filter chip per profiler group, with Show All / Hide All. */
	void DrawProfilerGroupFilter();

	// Test data management
	void CaptureTestData();
	void ClearTestData();
	TestDataSource testDataSource = TestDataSource::None;
	LARGE_INTEGER testDataLastUpdated = { 0 };
	std::unordered_map<int, TestData> testData;
};
