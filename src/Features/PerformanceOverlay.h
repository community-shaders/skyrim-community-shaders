#pragma once

#include "Menu.h"
#include "OverlayFeature.h"
#include "PerformanceOverlay/ABTesting/ABTestAggregator.h"
#include "Utils/PerfUtils.h"
#include <deque>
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
	virtual void DataLoaded() override;
	void DrawOverlay() override;
	// Settings persistence and defaults
	void SaveSettings(json& j) override;
	void LoadSettings(json& j) override;
	void RestoreDefaultSettings() override;

	// ============================================================================
	// CORE PERFORMANCE DISPLAY FUNCTIONS
	// ============================================================================
	/**
	* @brief Updates all runtime state related to the performance overlay graph.
	*
	* This function synchronizes the frame time history buffer, tracks min/max frame times,
	* and computes the normalized Y-axis range for the frame time graph using statistical analysis.
	*
	* Steps performed:
	*   1. Resizes the frameTimeHistory buffer if the user has changed the setting.
	*   2. Inserts the latest frame time into the circular history buffer.
	*   3. Updates instantaneous min/max frame time values, with full rescans if necessary.
	*   4. Calculates the average (mean) and standard deviation of frame times in the buffer.
	*   5. Sets the graph Y-axis range to be centered on the average, with a spread of ±2 standard deviations,
	*      clamped to user-friendly minimum and maximum values.
	*   6. Smooths the min/max Y-axis values for visual stability using exponential smoothing.
	*
	*
	* No parameters; uses settings from the singleton.
	*/
	void UpdateGraphValues();

	/** @brief Clears the smoothed FPS accumulator and the rolling Avg / 1% low window. */
	void ResetFrameStats();

	/** @brief Adds the current frame time to the smoothed FPS and the rolling window; resets on a frame gap. */
	void AccumulateFrameStats();

	/** @brief Recomputes Avg and 1% low FPS from the rolling window. */
	void UpdateFrameStats();
	void DrawFPS();
	void DrawVRAM();
	void DrawPostFGFrameTimeGraph();

	/**
	 * @brief Draws a Classic frame time graph that fills the content width, with frame time targets in its tooltip.
	 * @param id ImGui id of the plot.
	 * @param history Frame times to plot, in ms.
	 * @param overlayText Text drawn over the plot.
	 * @param color Line colour.
	 * @param note Optional first tooltip line, or nullptr.
	 */
	void DrawClassicFrameTimeGraph(const char* id, const CircularBuffer<float>& history, const char* overlayText, const ImVec4& color, const char* note);

	// ============================================================================
	// STYLED LAYOUTS (PerformanceOverlay/OverlayStyles.cpp)
	// ============================================================================
	/** @brief Draws the overlay window in one of the non-Classic styles. */
	void DrawStyledOverlay();
	void DrawOSDStyle();
	void DrawCompactBarStyle();
	void DrawAnalysisStyle();
	void DrawMinimalStyle();
	/** @brief The style the settings select, clamped to a valid value. */
	PerfOverlayStyle GetStyle() const;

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
	std::pair<std::vector<DrawCallRow>, std::vector<DrawCallRow>> BuildDrawCallRows() const;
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
		Util::GraphSampleGate graphSampleGate;

		// State flags
		bool isFrameGenerationActive = false;
		uint32_t lastGraphFrame = UINT32_MAX;  // Frame UpdateGraphValues last ran; it doesn't run while the overlay is hidden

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
		float postFGSmoothFps = 0.0f;
		float postFGSmoothFrameTimeMs = 0.0f;

		// Exponentially weighted frames / elapsed time: both sums decay with wall time, so a frame's weight halves
		// every UpdateInterval * ln 2 seconds and the shown FPS moves every frame without stepping
		double smoothTimeSumMs = 0.0;
		double smoothFrameWeight = 0.0;

		// Time-based rolling window of every frame, for Avg and 1% low
		std::deque<float> statsFrameTimes;
		double statsFrameTimeSumMs = 0.0;
		uint32_t lastStatsFrame = UINT32_MAX;
		float avgFps = 0.0f;
		float onePercentLowFps = 0.0f;
		float windowMinFrameTimeMs = 0.0f;  // Fastest frame in the rolling window
		float windowMaxFrameTimeMs = 0.0f;  // Slowest frame in the rolling window

		// Update timing using QueryPerformanceCounter
		float updateTimer = 0.0f;
		LARGE_INTEGER overlayTimingFrequency = { 0 };
		LARGE_INTEGER lastUpdateTime = { 0 };

		// Min/max tracking
		float minFrameTime = 1000.0f;
		float maxFrameTime = 0.0f;
		float smoothedMinFrameTime = 0.0f;
		float smoothedMaxFrameTime = 50.0f;
	};
	State state;

	// ============================================================================
	// SETTINGS STRUCTURE
	// ============================================================================
	struct Settings
	{
		// Performance threshold constants
		static constexpr float kSmoothingFactor = 0.15f;                 // Smoothing factor: 0.1f = slow, 0.3f = fast.
		static constexpr float kFrameTimeGoodThreshold = 2.0f;           // ms - Good performance threshold
		static constexpr float kFrameTimeWarningThreshold = 5.0f;        // ms - Warning performance threshold
		static constexpr float kCostPerCallGoodThreshold = 0.05f;        // ms/call - Good cost per call threshold
		static constexpr float kCostPerCallWarningThreshold = 0.2f;      // ms/call - Warning cost per call threshold
		static constexpr float kMicrosecondThreshold = 0.01f;            // ms - Threshold for showing microseconds
		static constexpr float kPercentDisplayThreshold = 0.01f;         // Minimum percent difference to display
		static constexpr float kGraphSpreadMultiplier = 2.0f;            // Standard deviation multiplier for graph range
		static constexpr float kGraphMinSpread = 2.0f;                   // ms - Minimum graph spread
		static constexpr float kGraphMaxSpread = 20.0f;                  // ms - Maximum graph spread
		static constexpr float kFrameGenerationMultiplier = 2.0f;        // Frame generation doubles frame rate
		static constexpr float kMaxUpdateInterval = 2.0f;                // seconds - Maximum update interval
		static constexpr float kDefaultWindowPadding = 10.0f;            // pixels - Default window padding
		static constexpr float kClassicBaseWidth = 300.0f;               // pixels - Classic content width for FPS, graphs and VRAM
		static constexpr float kDrawCallsTableWidth = 440.0f;            // pixels - Classic content width with the draw calls table or pass graph
		static constexpr float kClassicGraphHeight = 34.0f;              // pixels - Classic frame time graph height
		static constexpr ImVec2 kClassicWindowPadding = { 8.0f, 6.0f };  // pixels - Classic window padding
		static constexpr ImVec2 kClassicCellPadding = { 4.0f, 1.0f };    // pixels - Classic draw calls table cell padding
		static constexpr float kDefaultFrameTimeMs = 16.67f;             // ms - Default frame time (60 FPS)
		static constexpr float kStatsWindowSeconds = 5.0f;               // seconds - Rolling window for Avg / 1% low
		static constexpr float kStatsMinSeconds = 1.0f;                  // seconds - Minimum window before Avg / 1% low are shown
		static constexpr float kMinSmoothingSeconds = 0.01f;             // seconds - Shortest FPS smoothing time constant
		static constexpr float kMinStatsRefreshSeconds = 0.25f;          // seconds - Fastest Avg / 1% low refresh
		static constexpr int kMinFrameHistorySize = 120;                 // 2s @ 60fps, 0.5s @ 240fps
		static constexpr int kMaxFrameHistorySize = 1800;                // 30s @ 60fps, 7.5s @ 240fps
		static constexpr float kMinTargetFPS = 30.0f;                    // Target FPS slider range
		static constexpr float kMaxTargetFPS = 360.0f;
		static constexpr float kStutterRatio = 2.0f;  // A frame this many times the smoothed frametime counts as a stutter

		bool ShowWeatherPicker = false;  // standalone weather picker window, independent of the overlay
		bool ShowDrawCalls = true;
		bool ShowCSPasses = true;
		bool ShowVRAM = true;
		bool ShowFPS = true;
		bool ShowPreFGFrameTimeGraph = true;
		bool ShowPostFGFrameTimeGraph = true;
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