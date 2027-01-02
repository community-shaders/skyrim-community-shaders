#pragma once

#include "Menu.h"
#include "OverlayFeature.h"
#include "PerformanceOverlay/Metrics.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
				T("feature.performance_overlay.key_feature_draws", "Scene draw calls by view, with the frame time spent in passes and in Present"),
				T("feature.performance_overlay.key_feature_3", "VRAM usage monitoring with visual progress bars"),
				T("feature.performance_overlay.key_feature_4", "Frame time graphs for pre and post-frame generation analysis"),
				T("feature.performance_overlay.key_feature_5", "A/B testing support for performance comparison between configurations"),
				T("feature.performance_overlay.key_feature_6", "Color-coded performance metrics with customizable thresholds"),
				T("feature.performance_overlay.key_feature_7", "Movable overlay window with persistent positioning") } };
	}
	virtual void DrawSettings() override;

	/** @brief Once per present, drawn or not: a metric that stops while hidden would report that time as one long frame. */
	void UpdateMetrics();
	// Settings persistence and defaults
	void SaveSettings(json& j) override;
	void LoadSettings(json& j) override;
	void RestoreDefaultSettings() override;

	// ============================================================================
	// THE OVERLAY (PerformanceOverlay/OverlayStyles.cpp)
	// ============================================================================
	void DrawOverlay() override;

	/**
	 * @brief Draws the Classic layout's sections into the open overlay window: the FPS readout, frametime
	 * graphs, draw calls, render pass graph and VRAM, each under a heading, at a fixed content width.
	 */
	void DrawClassicStyle();
	void DrawOSDStyle();
	void DrawCompactBarStyle();
	void DrawAnalysisStyle();
	void DrawMinimalStyle();
	/** @brief The style the settings select, clamped to a valid value. */
	PerfOverlayStyle GetStyle() const;

	OverlayMetrics metrics;

	// ============================================================================
	// SETTINGS STRUCTURE
	// ============================================================================
	struct Settings
	{
		static constexpr float kMaxUpdateInterval = 2.0f;              // seconds - Maximum update interval
		static constexpr float kDefaultWindowPadding = 10.0f;          // pixels - Default window padding
		static constexpr float kClassicBaseWidth = 320.0f;             // pixels - Classic content width for FPS, graphs and VRAM
		static constexpr float kDrawCallsTableWidth = 460.0f;          // pixels - Classic content width with the draw calls table or pass graph
		static constexpr ImVec2 kClassicCellPadding = { 6.0f, 2.0f };  // pixels - Classic draw calls table cell padding
		static constexpr int kMinFrameHistorySize = 120;               // 2s @ 60fps, 0.5s @ 240fps
		static constexpr int kMaxFrameHistorySize = 1800;              // 30s @ 60fps, 7.5s @ 240fps
		static constexpr float kMinTargetFPS = 30.0f;                  // Target FPS slider range
		static constexpr float kMaxTargetFPS = 360.0f;
		static constexpr float kStutterRatio = 2.0f;  // A frame this many times the smoothed frametime counts as a stutter

		bool ShowWeatherPicker = false;  // standalone weather picker window, independent of the overlay
		bool ShowDrawCalls = true;
		bool ShowCSPasses = true;
		// Off by default: timing every pass costs GPU time.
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
	/// Where the window was put while no position is saved; cleared once one is.
	std::optional<ImVec2> defaultPlacement;

	/** @brief The settings' render pass picker: a filter chip per profiler group, with Show All / Hide All. */
	void DrawProfilerGroupFilter();
};
