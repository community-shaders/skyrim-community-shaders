/**
 * @file PerformanceOverlay.cpp
 * @brief Real-time performance monitoring system for Skyrim Community Shaders
 *
 * This module provides comprehensive performance monitoring capabilities including:
 * - Real-time FPS and frame time tracking with configurable update intervals
 * - Interactive draw call analysis with per-shader type performance breakdown
 * - VRAM usage monitoring with visual progress bars
 * - Frame time graphs for pre and post-frame generation analysis
 * - A/B testing support for performance comparison between configurations
 * - Color-coded performance metrics with customizable thresholds
 * - Movable overlay window with persistent positioning
 *
 * The overlay integrates with the A/B testing system to provide live performance
 * comparisons between different shader configurations, helping users optimize
 * their setup for maximum performance while maintaining visual quality.
 *
 */

#include "PerformanceOverlay.h"
#include "Snapshot/Publication.h"
#include "Utils/FrameTiming.h"
#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Feature.h"
#include "Features/PerformanceOverlay/ABTesting/ABTestAggregator.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Input/InputThread.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "State.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.perf_overlay."

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <numeric>

// --- Constants ---
constexpr float kDefaultFPS = 60.0f;
constexpr float kDefaultFrameTimeMs = 1000.0f / kDefaultFPS;

// --- Helper Structures and Functions ---

/**
 * @brief A graph's top: from zero to a little over the longest value in its history, at least twice the average, within a_floor and
 * a_ceiling. It grows at once to show a spike and shrinks slowly once the spike left the history. A range centred on the mean with a
 * small floor drew a 1 ms jitter at 140 fps as a swing across the whole graph.
 */
static float GraphTop(std::span<const float> a_history, float a_current, float a_empty, float a_floor, float a_ceiling)
{
	double sum = 0.0;
	std::size_t n = 0;
	float longest = 0.0f;
	for (float v : a_history) {
		if (v <= 0.0f)
			continue;
		sum += v;
		++n;
		longest = (std::max)(longest, v);
	}
	const float avg = n ? static_cast<float>(sum / static_cast<double>(n)) : a_empty;
	const float top = std::clamp((std::max)(avg * 2.0f, longest * 1.1f), a_floor, a_ceiling);
	return top > a_current ? top : a_current + PerformanceOverlay::Settings::kSmoothingFactor * (top - a_current);
}

// Helper function to create metric columns with consistent formatting
auto MakeMetricColumn(const auto& theme, auto valueGetter, auto colorGetter, auto formatter, const Util::ColoredTextLines& legend, const Util::ColoredTextLines* cellLegend = nullptr)
{
	return [theme, valueGetter, colorGetter, formatter, legend, cellLegend](const DrawCallRow& row, int) {
		using ValueType = decltype(valueGetter(row));
		if constexpr (std::is_same_v<ValueType, std::optional<float>>) {
			if (!valueGetter(row).has_value()) {
				ImGui::TextDisabled("-");
				return;
			}
			float value = *valueGetter(row);
			ImVec4 color = colorGetter(theme, value, row);
			std::string valueStr = formatter(value, row);
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			ImGui::Text("%s", valueStr.c_str());
			ImGui::PopStyleColor();
		} else {
			float value = valueGetter(row);
			ImVec4 color = colorGetter(theme, value, row);
			std::string valueStr = formatter(value, row);
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			ImGui::Text("%s", valueStr.c_str());
			ImGui::PopStyleColor();
		}
		if (ImGui::IsItemHovered()) {
			if (auto _tt = Util::HoverTooltipWrapper()) {
				const Util::ColoredTextLines& useLegend = cellLegend ? *cellLegend : legend;
				Util::DrawColoredMultiLineTooltip(useLegend);
			}
		}
	};
}

// --- Helper Functions ---
/** @brief Smoothed CPU wait in Present, capped at the unattributed frame time it is carved from. */
static float CalculatePresentTime(float unattributedTime)
{
	return std::min(globals::state->smoothPresentTimeMs, std::max(0.0f, unattributedTime));
}

/**
  * @brief Calculates summary data (Other frame time, percentages, cost per call) from measured sum
  * @param smoothedFrameTime The total smoothed frame time
  * @param measuredSum The sum of measured frame times
  * @return Tuple of (otherFrameTime excluding Present and clamped at zero, otherPercent, totalCostPerCall)
  */
static std::tuple<float, float, float> CalculateSummaryData(float smoothedFrameTime, float measuredSum)
{
	float totalSmoothedDrawCalls = globals::state->GetTotalSmoothedDrawCalls();
	float unattributedTime = Util::CalculateOtherFrameTime(smoothedFrameTime, measuredSum);
	float otherFrameTime = std::max(0.0f, unattributedTime - CalculatePresentTime(unattributedTime));
	float otherPercent = Util::CalculatePercentage(otherFrameTime, smoothedFrameTime);
	float totalCostPerCall = Util::CalculateCostPerCall(smoothedFrameTime, totalSmoothedDrawCalls);
	return { otherFrameTime, otherPercent, totalCostPerCall };
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PerformanceOverlay::Settings,
	ShowWeatherPicker,
	ShowDrawCalls,
	ShowVRAM,
	ShowCSPasses,
	ShowPassBreakdown,
	ShowFPS,
	ShowPreFGFrameTimeGraph,
	ShowPostFGFrameTimeGraph,
	ShowUpdateGraph,
	ShowInputGraph,
	UpdateInterval,
	FrameHistorySize,
	TextSize,
	BackgroundOpacity,
	ShowBorder,
	Position,
	PositionSet,
	HiddenProfilerGroups)

static const std::unordered_map<RE::BSShader::Type, std::string> kShaderTypeTooltips = {
	{ RE::BSShader::Type::Grass, "Draw calls using the Grass shader. Typically many, but each is usually cheap." },
	{ RE::BSShader::Type::Sky, "Draw calls for the sky dome, clouds, and related effects." },
	{ RE::BSShader::Type::Water, "Draw calls for water surfaces and effects." },
	{ RE::BSShader::Type::Lighting, "Draw calls for dynamic and static lighting passes." },
	{ RE::BSShader::Type::Effect, "Draw calls for special effects, particles, and post-processing." },
	{ RE::BSShader::Type::Utility, "Draw calls for utility passes, such as shadow masks or G-buffer fills." },
	{ RE::BSShader::Type::DistantTree, "Draw calls for distant tree rendering (LOD vegetation)." },
	{ RE::BSShader::Type::Particle, "Draw calls for particle systems (smoke, sparks, etc.)." },
	{ RE::BSShader::Type::BloodSplatter, "Draw calls for blood splatter effects." },
	{ RE::BSShader::Type::ImageSpace, "Draw calls for image space post-processing effects." }
};
// ============================================================================
// VIRTUAL OVERRIDES (Feature.h interface)
// ============================================================================

void PerformanceOverlay::DrawSettings()
{
	// The overlay itself is switched on and off by the power button on the Profiling page's card

	const auto weatherPicker = [&] {
		// Independent of the performance overlay: works with the overlay switched off.
		ImGui::Checkbox(T(TKEY("show_weather_picker"), "Enable Weather Picker Widget"), &this->settings.ShowWeatherPicker);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("show_weather_picker_tooltip"), "Opens the weather picker, with weather details and rain & wetness analysis,\nin a separate window that stays open even when the main menu is closed."));
		}
	};

	if (!IsOverlayVisible()) {
		weatherPicker();
		return;
	}

	{
		Util::SectionCard card("##OverlayDisplay", ICON_TI_EYE, T(TKEY("display_options"), "Display Options"));
		Util::SettingColumns columns("##OverlayDisplayColumns", 3, 9.0f);
		ImGui::Checkbox(T(TKEY("show_fps"), "Show FPS Counter"), &this->settings.ShowFPS);
		ImGui::Checkbox(T(TKEY("show_draw_calls"), "Show Draw Calls"), &this->settings.ShowDrawCalls);
		columns.Next();
		ImGui::Checkbox(T(TKEY("show_vram"), "Show VRAM Usage"), &this->settings.ShowVRAM);
		ImGui::Checkbox(T(TKEY("show_pass_breakdown"), "Show Pass Breakdown"), &this->settings.ShowPassBreakdown);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("show_pass_breakdown_tooltip"), "Times every render pass on the GPU and shows each one's cost in the overlay."));
		if (this->settings.ShowPassBreakdown)
			ImGui::Checkbox(T(TKEY("show_cs_passes"), "Show CS Render Passes"), &this->settings.ShowCSPasses);
		columns.Next();
		bool isFrameGenerationActive = globals::features::upscaling.IsFrameGenerationActive();
		if (this->settings.ShowFPS && isFrameGenerationActive) {
			ImGui::Checkbox(T(TKEY("show_render_graph"), "Show Render Frametime Graph"), &this->settings.ShowPreFGFrameTimeGraph);

			ImGui::Checkbox(T(TKEY("show_true_graph"), "Show True Frametime Graph"), &this->settings.ShowPostFGFrameTimeGraph);
			if (ImGui::IsItemHovered()) {
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("true_graph_tooltip"), "True timing is the presented frame interval. The frame-generation backend reports how many frames it actually presented; where it publishes no count, the interval is derived from the render frame time and the reported multiplier."));
				}
			}
		} else if (this->settings.ShowFPS) {
			ImGui::Checkbox(T(TKEY("show_frametime_graph"), "Show Frametime Graph"), &this->settings.ShowPreFGFrameTimeGraph);
		}
		if (this->settings.ShowFPS) {
			ImGui::Checkbox(T(TKEY("show_update_graph"), "Show Game Update Graph"), &this->settings.ShowUpdateGraph);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("show_update_graph_tooltip"), "The time between game updates (passes of the game's main loop), with the update rate. Uneven updates show as spikes even when the frame rate is steady."));
			if (Input::Thread::Running()) {
				ImGui::Checkbox(T(TKEY("show_input_graph"), "Show Input Rate Graph"), &this->settings.ShowInputGraph);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("show_input_graph_tooltip"), "Mouse events a second as the input thread reads them, at each rendered frame. The mouse reports only while it moves; a steady line at the mouse's polling rate is what late look draws from."));
			}
		}
		weatherPicker();
		if (this->settings.ShowPassBreakdown) {
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(Menu::GetSingleton()->GetTheme().StatusPalette.Warning, "%s",
				T(TKEY("pass_breakdown_warning"), "While the pass breakdown is shown, the game runs slower: timing every pass costs about 1-2 ms of GPU time a frame on NVIDIA cards. Turn it off when you are not reading it."));
			ImGui::PopTextWrapPos();
		}
	}

	// Collapsed by default: a chip per feature takes several rows
	if (this->settings.ShowPassBreakdown && this->settings.ShowCSPasses && ImGui::CollapsingHeader(T(TKEY("pass_filter"), "Pass Filter")))
		DrawProfilerGroupFilter();

	{
		Util::SectionCard card("##OverlayAppearance", ICON_TI_PALETTE, T(TKEY("appearance"), "Appearance"));
		{
			Util::SettingColumns columns("##OverlayAppearanceColumns", 2, 14.0f);
			Util::FitNextItemWithLabel(T(TKEY("text_size"), "Text Size"));
			ImGui::SliderFloat(T(TKEY("text_size"), "Text Size"), &this->settings.TextSize, 0.8f, 1.2f, "%.2f");
			Util::FitNextItemWithLabel(T(TKEY("bg_opacity"), "Background Opacity"));
			ImGui::SliderFloat(T(TKEY("bg_opacity"), "Background Opacity"), &this->settings.BackgroundOpacity, 0.0f, 1.0f, "%.2f");
			columns.Next();
			Util::FitNextItemWithLabel(T(TKEY("update_interval"), "FPS Smoothing"));
			ImGui::SliderFloat(T(TKEY("update_interval"), "FPS Smoothing"), &this->settings.UpdateInterval, 0.001f, PerformanceOverlay::Settings::kMaxUpdateInterval, "%.2f s");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("update_interval_tooltip"), "How long the FPS readout averages over. It updates every frame; higher values steady it, lower values follow changes faster. Avg and 1% low refresh at this rate too (at most 4 times a second)."));
			Util::FitNextItemWithLabel(T(TKEY("frame_history_size"), "Frame History Size"));
			ImGui::SliderInt(T(TKEY("frame_history_size"), "Frame History Size"), &this->settings.FrameHistorySize,
				this->settings.kMinFrameHistorySize, this->settings.kMaxFrameHistorySize, "%d", ImGuiSliderFlags_AlwaysClamp);
		}

		// Position is part of the appearance: the buttons share a line with the border toggle
		ImGui::Checkbox(T(TKEY("show_border"), "Show Border"), &this->settings.ShowBorder);
		ImGui::SameLine();
		if (Util::Button(T(TKEY("reset_position"), "Reset Position"))) {
			this->settings.PositionSet = false;
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("restore_defaults"), "Restore Defaults"))) {
			RestoreDefaultSettings();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("restore_defaults_tooltip"), "Restores Performance Overlay settings to defaults, including graphs, appearance, and update intervals."));
		}
	}
}

bool PerformanceOverlay::IsProfilerGroupShown(std::string_view group) const
{
	return std::ranges::find(this->settings.HiddenProfilerGroups, group) == this->settings.HiddenProfilerGroups.end();
}

void PerformanceOverlay::SetProfilerGroupShown(std::string_view group, bool shown)
{
	auto& hidden = this->settings.HiddenProfilerGroups;
	if (shown == IsProfilerGroupShown(group))
		return;
	if (shown)
		std::erase(hidden, group);
	else
		hidden.emplace_back(group);

	// Also reached from other features' pages, where nothing tracks this feature's edits.
	globals::sceneSettingsManager->CaptureExternalFeatureChanges(this, true);
	globals::state->CheckFeatureSettingsChanged(this);
	globals::state->InvalidateEditsUnderBaselines(this);
}

bool PerformanceOverlay::IsOverlayVisible() const
{
	return globals::menu->GetSettings().ShowPerformanceOverlay;
}

void PerformanceOverlay::SetShowInOverlay(bool shown)
{
	auto& menuSettings = globals::menu->GetSettings();
	if (menuSettings.ShowPerformanceOverlay == shown)
		return;
	menuSettings.ShowPerformanceOverlay = shown;
	// The hotkey works with the menu closed, so don't wait for it to close.
	globals::state->SaveCoreSettings(::State::SELF_SAVING_SETTINGS);
}

void PerformanceOverlay::DrawProfilerGroupFilter()
{
	// Groups reporting now, then hidden ones that are not, so those can still be shown again.
	auto groups = ProfilingRenderer::GetActiveGroups();
	for (const auto& group : this->settings.HiddenProfilerGroups) {
		if (std::ranges::find(groups, group) == groups.end())
			groups.push_back(group);
	}

	Util::SettingHint(T(TKEY("pass_filter_hint"), "Pick which features' passes the graph shows. Right-click a group on the Profiling page, or use a feature's cost chip, to do the same."), false);
	if (groups.empty()) {
		ImGui::TextDisabled("%s", T("menu.profiling.no_timing_data_world", "No timing data available (enter game world)"));
		return;
	}

	// Listed by the name shown, as (label, group) pairs
	std::vector<std::pair<std::string, std::string>> chips;
	chips.reserve(groups.size());
	for (const auto& group : groups)
		chips.emplace_back(ProfilingRenderer::GetGroupDisplayName(group), group);
	std::ranges::sort(chips);

	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	bool first = true;
	for (const auto& [label, group] : chips) {
		if (!first)
			BrowserUI::SameLineIfFits(BrowserUI::MeasureChip(label.c_str(), false) + spacing);
		first = false;
		ImGui::PushID(group.c_str());
		const bool shown = IsProfilerGroupShown(group);
		if (BrowserUI::FilterChip("##ProfilerGroup", { .label = label.c_str() }, shown))
			SetProfilerGroupShown(group, !shown);
		ImGui::PopID();
	}

	const bool anyHidden = !this->settings.HiddenProfilerGroups.empty();
	{
		Util::DisableGuard disable(!anyHidden);
		if (Util::Button(T(TKEY("show_all_passes"), "Show All")))
			this->settings.HiddenProfilerGroups.clear();
	}
	ImGui::SameLine();
	{
		const bool allHidden = std::ranges::none_of(groups, [this](const std::string& group) { return IsProfilerGroupShown(group); });
		Util::DisableGuard disable(allHidden);
		if (Util::Button(T(TKEY("hide_all_passes"), "Hide All")))
			this->settings.HiddenProfilerGroups = groups;
	}
}

void PerformanceOverlay::SaveSettings(json& j)
{
	// Persist all overlay settings to JSON
	j = this->settings;  // uses NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT
}

void PerformanceOverlay::LoadSettings(json& j)
{
	try {
		// Load all settings from JSON (missing fields use defaults)
		this->settings = j.get<PerformanceOverlay::Settings>();
	} catch (...) {
		// Fallback to defaults if JSON is invalid
		this->settings = PerformanceOverlay::Settings{};
	}
	this->settings.FrameHistorySize = std::clamp(this->settings.FrameHistorySize, Settings::kMinFrameHistorySize, Settings::kMaxFrameHistorySize);
	this->settings.UpdateInterval = std::isfinite(this->settings.UpdateInterval) ? std::clamp(this->settings.UpdateInterval, 0.001f, Settings::kMaxUpdateInterval) : Settings{}.UpdateInterval;
	// Hand-edited configs: drop empty and repeated groups
	auto& hidden = this->settings.HiddenProfilerGroups;
	std::erase_if(hidden, [](const std::string& group) { return group.empty(); });
	std::ranges::sort(hidden);
	hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
	// Ensure history buffers match loaded size
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
}

void PerformanceOverlay::RestoreDefaultSettings()
{
	this->settings = PerformanceOverlay::Settings{};
	// Reset runtime buffers/state to match defaults
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.smoothFps = 0.0f;
	this->state.smoothFrameTimeMs = 0.0f;
	this->state.postFGSmoothFps = 0.0f;
	this->state.postFGSmoothFrameTimeMs = 0.0f;
	this->state.smoothedMinFrameTime = 0.0f;
	this->state.smoothedMaxFrameTime = 50.0f;
}

void PerformanceOverlay::DataLoaded()
{
	// Initialize performance overlay state
	REX::W32::QueryPerformanceFrequency(&this->state.frequency);
	REX::W32::QueryPerformanceCounter(&this->state.lastFrameCounter);
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
}

void PerformanceOverlay::DrawOverlay()
{
	auto* menu = Menu::GetSingleton();

	if (!globals::state || !menu) {
		return;
	}
	if (!ImGui::GetCurrentContext()) {
		return;
	}
	if (!IsOverlayVisible()) {
		return;
	}

	// Build draw call rows ONCE per frame and reuse
	// Only the pass breakdown times passes: the profiler records a timestamp per pass while something keeps it active.
	auto [mainRows, summaryRows] = this->BuildDrawCallRows(this->settings.ShowPassBreakdown);
	std::vector<DrawCallRow> allRows = mainRows;
	allRows.insert(allRows.end(), summaryRows.begin(), summaryRows.end());

	// Set window flags - no decoration and only movable when ShowBorder is true
	ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoDecoration;

	// Only allow mouse interaction when the main menu is open
	if (!menu->IsOpen()) {
		windowFlags |= ImGuiWindowFlags_NoInputs;
	}

	if (!this->settings.ShowBorder) {
		windowFlags |= ImGuiWindowFlags_NoBackground;
	} else {
		windowFlags &= ~ImGuiWindowFlags_NoDecoration;
		windowFlags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse;
	}

	// Set background opacity
	ImGui::PushStyleColor(ImGuiCol_WindowBg,
		ImVec4(ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).x,
			ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).y,
			ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).z,
			this->settings.BackgroundOpacity));

	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, this->settings.ShowBorder ? ImGui::GetStyle().WindowBorderSize : 0.0f);

	const float scale = Util::GetUIScale();

	// Default placement is not a user edit: only a drag saves a position.
	if (this->settings.PositionSet) {
		defaultPlacement.reset();
		ImGui::SetNextWindowPos(this->settings.Position, ImGuiCond_FirstUseEver);
	} else if (!defaultPlacement) {
		// Whole pixels, as ImGui truncates window positions.
		const float defaultPad = std::floor(Settings::kDefaultWindowPadding * scale);
		defaultPlacement = ImVec2(defaultPad, defaultPad);
		ImGui::SetNextWindowPos(*defaultPlacement);
	}

	// Set window size based on whether graphs are shown, was rapidly changing size based on text
	bool hasGraphs = this->settings.ShowPreFGFrameTimeGraph ||
	                 (this->settings.ShowPostFGFrameTimeGraph && this->state.isFrameGenerationActive) ||
	                 this->settings.ShowUpdateGraph || (this->settings.ShowInputGraph && Input::Thread::Running());
	if (!hasGraphs) {
		// Calculate minimum width needed based on actual content
		float minWidth = 0.0f;

		// Calculate width needed for each enabled section
		if (this->settings.ShowFPS) {
			// Measure FPS text width
			std::string fpsText = std::format("{:.1f} ({:.2f} ms)", this->state.smoothFps, this->state.smoothFrameTimeMs);
			if (this->state.isFrameGenerationActive) {
				fpsText = std::format("Render FPS   {:.0f}   {:.0f}  1%", this->state.avgFps, this->state.low1PctFps);
			}
			float fpsWidth = ImGui::CalcTextSize(fpsText.c_str()).x;
			minWidth = std::max(minWidth, fpsWidth + Settings::kLabelPadding * scale);
		}
		if (this->settings.ShowDrawCalls) {
			minWidth = std::max(minWidth, Settings::kDrawCallsTableWidth * scale * this->settings.TextSize);
		}
		if (this->settings.ShowVRAM && menu->GetDXGIAdapter3()) {
			minWidth = std::max(minWidth, Settings::kVRAMSectionWidth * scale * this->settings.TextSize);
		}

		minWidth += Settings::kWindowBorderPadding * scale;

		// Set minimum width, but allow auto-resize for larger content
		ImGui::SetNextWindowSize(ImVec2(minWidth, 0), ImGuiCond_FirstUseEver);
	}

	// Create the window
	Util::BeginWithRoundedClose(std::format("{}{}", T(TKEY("overlay_title"), "Performance Overlay"), kWindowId).c_str(), nullptr, windowFlags);

	const ImVec2 placedPos = this->settings.PositionSet ? this->settings.Position : *defaultPlacement;
	if (ImGui::IsWindowAppearing()) {
		ImGui::SetWindowPos(placedPos);
	}

	ImVec2 currentPos = ImGui::GetWindowPos();
	if (currentPos.x != placedPos.x || currentPos.y != placedPos.y) {
		this->settings.Position = currentPos;
		this->settings.PositionSet = true;
	}

	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * scale, 1.0f * scale));
	ImGui::SetWindowFontScale(this->settings.TextSize);

	// Metrics are collected once per frame by UpdateMetrics(), whether or not the overlay is
	// drawn; drawing must not be what decides whether a frame is measured.

	bool needsSeparator = false;

	if (this->settings.ShowFPS) {
		DrawFPS();
		needsSeparator = true;
	}

	if (this->settings.ShowDrawCalls) {
		if (needsSeparator)
			ImGui::Separator();
		DrawDrawCallsTable(mainRows, summaryRows);
		needsSeparator = true;
	}

	if (this->settings.ShowPassBreakdown && this->settings.ShowCSPasses) {
		if (needsSeparator)
			ImGui::Separator();
		ProfilingRenderer::RenderOverlayGraph();
		needsSeparator = true;
	}

	if (this->settings.ShowVRAM && menu->GetDXGIAdapter3()) {
		if (needsSeparator)
			ImGui::Separator();
		DrawVRAM();
		needsSeparator = true;
	}

	ImGui::PopStyleVar();             // ItemSpacing
	ImGui::SetWindowFontScale(1.0f);  // Reset font scale

	// --- A/B Test Section ---
	DrawABTestSection(allRows);

	ImGui::End();
	ImGui::PopStyleVar();    // WindowBorderSize
	ImGui::PopStyleColor();  // WindowBg
}
// ============================================================================
// CORE PERFORMANCE DISPLAY FUNCTIONS
// ============================================================================

void PerformanceOverlay::DrawFPS()
{
	// Label, average, 1% low. The two figures sit in their own aligned columns rather than being
	// run together with a separator, so the rows line up and read as a small table.
	if (ImGui::BeginTable("FpsReadout", 3, ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, ImGui::GetTextLineHeight() * 5);
		ImGui::TableSetupColumn("##avg", ImGuiTableColumnFlags_WidthFixed, ImGui::GetTextLineHeight() * 2.5f);
		ImGui::TableSetupColumn("##low");

		// Same shape as the driver overlay: average, then the 1% low tagged as such. No separator
		// glyph between them -- the columns already keep the two figures apart and aligned.
		const auto row = [](const char* a_label, float a_avg, float a_low) {
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(a_label);
			ImGui::TableNextColumn();
			ImGui::Text("%.0f", a_avg);
			ImGui::TableNextColumn();
			ImGui::TextDisabled("%.0f (1%%L)", a_low);
		};

		row(this->state.isFrameGenerationActive ? T(TKEY("render_fps"), "Render FPS") : T(TKEY("fps"), "FPS"),
			this->state.avgFps, this->state.low1PctFps);
		if (this->state.isFrameGenerationActive)
			row(T(TKEY("true_fps"), "True FPS"), this->state.postFGAvgFps, this->state.postFGLow1PctFps);

		ImGui::EndTable();
	}

	DrawFrameTiming();

	// Show Pre-FG frametime graph if enabled
	if (this->settings.ShowPreFGFrameTimeGraph) {
		// Prepare overlay text
		char overlay_text[128];
		snprintf(overlay_text, IM_ARRAYSIZE(overlay_text),
			"%s%.1f FPS   %.2f ms",
			this->state.isFrameGenerationActive ? "Render   " : "",
			this->state.smoothFps, this->state.smoothFrameTimeMs);

		// Set graph colors
		ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(0.0f, 1.0f, 0.0f, 1.0f));  // Green line

		// Draw the graph
		float graphWidth = ImGui::GetWindowWidth() * 0.9f;
		ImGui::PlotLines("##frametime",
			this->state.frameTimeHistory.GetData().data(),
			this->settings.FrameHistorySize,
			static_cast<int>(this->state.frameTimeHistory.GetHeadIdx()),
			overlay_text,
			this->state.smoothedMinFrameTime, this->state.smoothedMaxFrameTime,
			ImVec2(graphWidth, 50.0f * Util::GetUIScale() * this->settings.TextSize));

		ImGui::PopStyleColor();

		// Draw frametime target reference lines
		if (ImGui::BeginTable("FrametimeTargets", 3, ImGuiTableFlags_SizingStretchSame)) {
			ImGui::TableNextColumn();
			ImGui::Text("30 FPS: 33.3 ms");

			ImGui::TableNextColumn();
			ImGui::Text("60 FPS: 16.7 ms");

			ImGui::TableNextColumn();
			ImGui::Text("120 FPS: 8.3 ms");

			ImGui::EndTable();
		}
	}

	if (this->settings.ShowPostFGFrameTimeGraph && this->state.isFrameGenerationActive)
		this->DrawPostFGFrameTimeGraph();

	if (this->settings.ShowUpdateGraph)
		this->DrawUpdateGraph();

	if (this->settings.ShowInputGraph && Input::Thread::Running())
		this->DrawInputGraph();

}

void PerformanceOverlay::DrawFrameTiming()
{
	const auto& r = this->state.readout;
	if (r.presentsPerS <= 0.0f && r.rendersPerS <= 0.0f)
		return;
	if (!ImGui::BeginTable("FrameTiming", 3, ImGuiTableFlags_SizingStretchProp))
		return;
	ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, ImGui::GetTextLineHeight() * 7);  // i18n-ignore: column id
	ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthFixed, ImGui::GetTextLineHeight() * 5);  // i18n-ignore: column id
	ImGui::TableSetupColumn("##detail");                                                                  // i18n-ignore: column id

	const auto row = [](const char* a_label, const char* a_tooltip, const std::string& a_value, const std::string& a_detail) {
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(a_label);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(a_tooltip);
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(a_value.c_str());
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", a_detail.c_str());
	};
	auto* i18n = I18n::GetSingleton();
	const auto ms = [](float a_ms) { return std::format("{:.2f} ms", a_ms); };  // i18n-ignore: unit
	const auto busy = [&](float a_share) {
		return i18n->Format(TKEY("busy"), { { "percent", std::format("{:.0f}", a_share * 100.0f) } }, "{percent}% busy");
	};

	row(T(TKEY("present_interval"), "Present interval"),
		T(TKEY("present_interval_tooltip"), "Time between frames handed to the swap chain, averaged over the update interval, with the longest one. Measured where the frame is presented: in native mode the submission thread, else the Present call."),
		ms(r.presentMs),
		i18n->Format(TKEY("present_max"), { { "max", std::format("{:.1f}", r.maxPresentMs) } }, "max {max} ms"));
	row(r.rendersOnMain ? T(TKEY("main_render_thread"), "Main thread (draws)") : T(TKEY("render_thread"), "Render thread"),
		T(TKEY("render_thread_tooltip"), "CPU time of the thread that renders and presents, per rendered frame, and its share of the wall clock. Wait is the time it spent blocked on the GPU or the display a frame: a wait near the present interval means the GPU sets the pace."),
		ms(r.renderCpuMs),
		i18n->Format(TKEY("render_detail"), { { "busy", busy(r.renderBusy) }, { "wait", std::format("{:.2f}", r.waitMs) } }, "{busy}, wait {wait} ms"));
	if (r.submitBusy > 0.0f)
		row(T(TKEY("submit_thread"), "Submit thread"),
			T(TKEY("submit_thread_tooltip"), "CPU time of the submission thread per rendered frame (native mode): it hands the recorded work and the present to the GPU."),
			ms(r.submitCpuMs), busy(r.submitBusy));
	if (!r.rendersOnMain && r.mainBusy > 0.0f)
		row(T(TKEY("main_thread"), "Main thread"),
			T(TKEY("main_thread_tooltip"), "CPU time of the game's main thread per pass of its loop. With the simulation lane decoupled the main thread runs more passes than frames are rendered; lane steps are the passes that advance the simulation."),
			ms(r.mainCpuMs), busy(r.mainBusy));
	row(T(TKEY("passes_frames"), "Passes / frames"),
		T(TKEY("passes_frames_tooltip"), "Main-loop passes a second (lane steps in brackets) against frames rendered a second. Rendered frames above the passes repeat a game update; passes above the frames are updates no frame showed."),
		std::format("{:.0f} / {:.0f}", r.mainPassesPerS, r.rendersPerS),  // i18n-ignore: numbers
		i18n->Format(TKEY("lane_steps"), { { "steps", std::format("{:.0f}", r.laneStepsPerS) } }, "({steps} lane steps)"));
	ImGui::EndTable();
}

void PerformanceOverlay::DrawVRAM()
{
	auto menu = Menu::GetSingleton();
	if (!menu)
		return;
	auto dxgiAdapter3 = menu->GetDXGIAdapter3();
	if (!dxgiAdapter3)
		return;
	DXGI_QUERY_VIDEO_MEMORY_INFO videoMemoryInfo{};
	HRESULT hr = dxgiAdapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &videoMemoryInfo);

	// Only proceed if the call succeeded and Budget is not zero
	if (SUCCEEDED(hr) && videoMemoryInfo.Budget > 0) {
		float currentGpuUsage = videoMemoryInfo.CurrentUsage / (1024.f * 1024.f * 1024.f);
		float totalGpuMemory = videoMemoryInfo.Budget / (1024.f * 1024.f * 1024.f);
		float percent = currentGpuUsage / totalGpuMemory;

		// Center the VRAM text
		ImGui::TextUnformatted(T(TKEY("vram_usage"), "VRAM Usage:"));

		// Use a centered text format for the numeric values
		std::string vramText = std::format("{:.2f}GB/{:.2f}GB ({:.1f}%)", currentGpuUsage, totalGpuMemory, 100 * percent);
		float textWidth = ImGui::CalcTextSize(vramText.c_str()).x;
		float windowWidth = ImGui::GetWindowWidth();

		// Center the text if it fits within the window
		if (textWidth < windowWidth) {
			ImGui::SetCursorPosX((windowWidth - textWidth) * 0.5f);
			ImGui::Text("%s", vramText.c_str());
		} else {
			ImGui::Text("%s", vramText.c_str());
		}

		// Only move the progress bar, not the text
		ImGui::ProgressBar(percent, ImVec2(ImGui::GetWindowWidth() * 0.9f, 0.0f), "");
	} else {
		// Display a fallback message if we couldn't get the VRAM info
		ImGui::Text("%s", T(TKEY("vram_not_available"), "VRAM Usage: Not available"));
	}
}

void PerformanceOverlay::DrawUpdateGraph()
{
	auto* i18n = I18n::GetSingleton();
	const auto text = i18n->Format(TKEY("update_graph"),
		{ { "rate", std::format("{:.0f}", state.avgUpdates) }, { "low", std::format("{:.0f}", state.low1PctUpdates) },
			{ "ms", std::format("{:.1f}", state.avgUpdates > 0.0f ? 1000.0f / state.avgUpdates : 0.0f) } },
		"Updates   {rate}/s   {low} (1%L)   {ms} ms");
	ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(1.0f, 0.6f, 0.1f, 1.0f));  // Orange line
	ImGui::PlotLines("##updatetime",
		state.updateTimeHistory.GetData().data(),
		static_cast<int>(state.updateTimeHistory.GetData().size()),
		static_cast<int>(state.updateTimeHistory.GetHeadIdx()),
		text.c_str(),
		0.0f, state.updateGraphMax,
		ImVec2(ImGui::GetWindowWidth() * 0.9f, 50.0f * Util::GetUIScale() * settings.TextSize));
	ImGui::PopStyleColor();
}

void PerformanceOverlay::DrawInputGraph()
{
	auto* i18n = I18n::GetSingleton();
	const auto& r = state.readout;
	std::string text = i18n->Format(TKEY("input_graph"), { { "rate", std::format("{:.0f}", r.mousePerS) } }, "Mouse input   {rate}/s");
	if (r.padPerS > 0.0f)
		text += i18n->Format(TKEY("input_graph_pad"), { { "rate", std::format("{:.0f}", r.padPerS) } }, "   pad {rate}/s");
	ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(0.8f, 0.4f, 1.0f, 1.0f));  // Purple line
	ImGui::PlotLines("##inputrate",
		state.inputRateHistory.GetData().data(),
		static_cast<int>(state.inputRateHistory.GetData().size()),
		static_cast<int>(state.inputRateHistory.GetHeadIdx()),
		text.c_str(),
		0.0f, state.inputGraphMax,
		ImVec2(ImGui::GetWindowWidth() * 0.9f, 50.0f * Util::GetUIScale() * settings.TextSize));
	ImGui::PopStyleColor();
}

void PerformanceOverlay::DrawPostFGFrameTimeGraph()
{
	// Prepare overlay text
	char overlay_text[128];
	snprintf(overlay_text, IM_ARRAYSIZE(overlay_text),
		"True   %.1f FPS   %.2f ms",
		state.postFGSmoothFps, state.postFGSmoothFrameTimeMs);

	// Set graph colors - blue for post-FG
	ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(0.0f, 0.5f, 1.0f, 1.0f));  // Blue line

	// Draw the graph
	float graphWidth = ImGui::GetWindowWidth() * 0.9f;
	ImGui::PlotLines("##postfgframetime",
		state.postFGFrameTimeHistory.GetData().data(),
		settings.FrameHistorySize,
		static_cast<int>(state.postFGFrameTimeHistory.GetHeadIdx()),
		overlay_text,
		state.smoothedMinFrameTime, state.smoothedMaxFrameTime,
		ImVec2(graphWidth, 50.0f * Util::GetUIScale() * settings.TextSize));

	ImGui::PopStyleColor();

	// Draw frametime target reference lines
	if (ImGui::BeginTable("PostFGFrametimeTargets", 3, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextColumn();
		ImGui::Text("30 FPS: 33.3 ms");

		ImGui::TableNextColumn();
		ImGui::Text("60 FPS: 16.7 ms");

		ImGui::TableNextColumn();
		ImGui::Text("120 FPS: 8.3 ms");

		ImGui::EndTable();
	}
}

// ============================================================================
// A/B TESTING FUNCTIONS
// ============================================================================

// --- ABTestAggregator integration ---
ABTestAggregator& PerformanceOverlay::GetABTestAggregator()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	return abTestingManager->GetAggregator();
}

/**
  * @brief Draws the A/B test results table with comprehensive performance comparison
  *
  * This function renders a detailed table showing performance metrics for both Variant A (USER config)
  * and Variant B (TEST config), including:
  * - Average and median frame times for each shader type
  * - Performance deltas and percentage differences
  * - Color-coded indicators for better/worse performance
  * - Statistical validity assessment with tooltips
  * - Sortable columns for easy analysis
  *
  * The table provides both main rows (individual shader types) and summary rows (Total, Other)
  * to give users a complete picture of performance differences between configurations.
  *
  * @note This function requires an active A/B test with aggregated results
  */
void PerformanceOverlay::DrawABTestResultsTable()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	auto& aggregator = abTestingManager->GetAggregator();
	auto results = aggregator.GetAggregatedResults();
	if (results.empty())
		return;

	auto* menu = Menu::GetSingleton();
	const auto& theme = menu->GetTheme();

	DrawABTestStatisticalValidity(theme, aggregator);

	std::vector<DrawCallRow> mainRows, summaryRows;
	ConvertABTestResultsToRows(results, mainRows, summaryRows);

	ABTestLegends legends = BuildABTestLegends(theme);

	auto columns = BuildABTestResultsTableColumns(theme, legends);

	std::vector<std::function<bool(const DrawCallRow&, const DrawCallRow&, bool)>> sorters;
	for (const auto& col : columns) sorters.push_back(col.sortFunc);
	std::vector<DrawCallRow> mainRowsCopy = mainRows;
	std::vector<DrawCallRow> summaryRowsCopy = summaryRows;
	Util::ShowSortedStringTableCustom<DrawCallRow>(
		"ABTestResultsTable",
		[&columns]() { std::vector<std::string> h; for (const auto& c : columns) h.push_back(c.header); return h; }(),
		mainRowsCopy,
		0,     // Default sort column (Shader Type)
		true,  // Default ascending
		sorters,
		[&columns](int rowIdx, int colIdx, const DrawCallRow& row) {
			(void)rowIdx;
			columns[colIdx].cellRender(row, colIdx);
		},
		summaryRowsCopy);
}

/**
  * @brief Draws statistical validity information for A/B test results
  *
  * This function displays test duration, valid frame counts, and exclusion rates
  * with color-coded indicators for statistical validity. It helps users understand
  * whether the A/B test results are reliable and statistically significant.
  *
  * @param theme The current UI theme settings
  * @param aggregator The A/B test aggregator containing test statistics
  */
void PerformanceOverlay::DrawABTestStatisticalValidity(const Menu::ThemeSettings& theme, const ABTestAggregator& aggregator) const
{
	float totalDuration = aggregator.GetTotalTestDuration();
	int totalFrames = aggregator.GetTotalFrameCount();
	int excludedFrames = 0;
	bool hasSamplesA = false;
	bool hasSamplesB = false;
	for (const auto& interval : aggregator.GetIntervals()) {
		excludedFrames += interval.excludedFrames;
		hasSamplesA = hasSamplesA || (interval.variant == ABVariant::A && !interval.frameRows.empty());
		hasSamplesB = hasSamplesB || (interval.variant == ABVariant::B && !interval.frameRows.empty());
	}
	int validFrames = totalFrames;
	int totalWithExcluded = totalFrames + excludedFrames;
	float validPercent = (totalWithExcluded > 0) ? (100.0f * validFrames / totalWithExcluded) : 100.0f;

	bool hasBothVariants = hasSamplesA && hasSamplesB;
	bool hasEnoughSamples = validFrames >= kMinimumSamplesForValidity;
	bool hasGoodDuration = totalDuration >= kMinimumTestDuration;
	bool hasLowExclusionRate = validPercent >= kMinimumValidFramesPercent;
	bool isStatisticallyValid = hasBothVariants && hasEnoughSamples && hasGoodDuration && hasLowExclusionRate;

	ImVec4 validityColor = theme.Palette.Text;
	if (isStatisticallyValid) {
		validityColor = theme.StatusPalette.SuccessColor;
	} else if (hasBothVariants && validFrames >= kMinimumSamplesForMarginal && totalDuration >= kMinimumDurationForMarginal) {
		validityColor = theme.StatusPalette.Warning;
	} else {
		validityColor = theme.StatusPalette.Error;
	}

	ImGui::PushStyleColor(ImGuiCol_Text, validityColor);
	ImGui::Text(T(TKEY("ab_test_summary"), "Test Duration: %.1f seconds | Valid Frames: %d/%d (%.1f%%) | Excluded: %d"),
		totalDuration, validFrames, totalWithExcluded, validPercent, excludedFrames);
	ImGui::PopStyleColor();
	if (ImGui::IsItemHovered()) {
		if (auto _tt = Util::HoverTooltipWrapper()) {
			char validStr[128], marginalStr[128];
			snprintf(validStr, sizeof(validStr), "Statistically valid (>%d samples, >%.0fs duration, >%.0f%% valid)", kMinimumSamplesForValidity, static_cast<float>(kMinimumTestDuration), kMinimumValidFramesPercent);
			snprintf(marginalStr, sizeof(marginalStr), "Marginal validity (>%d samples, >%.0fs duration)", kMinimumSamplesForMarginal, static_cast<float>(kMinimumDurationForMarginal));
			Util::ColoredTextLines validityLegend = {
				{ "Valid frames are those not excluded as outliers.\nA low percentage may indicate instability or test interruptions.\nExcluded frames are those with frame times > 3x median or > 100ms.\nThis removes shader compilation spikes, JSON loading overhead, and other anomalies\nthat would skew the performance comparison.", theme.Palette.Text },
				{ "", theme.Palette.Text },
				{ validStr, theme.StatusPalette.SuccessColor },
				{ marginalStr, theme.StatusPalette.Warning },
				{ "Insufficient data for reliable results", theme.StatusPalette.Error }
			};
			Util::DrawColoredMultiLineTooltip(validityLegend);
		}
	}
}

/**
  * @brief Converts A/B test aggregated results into table rows
  *
  * This function transforms aggregated A/B test statistics into DrawCallRow structures
  * suitable for display in the performance overlay table. It separates main shader type
  * rows from summary rows (Total, Other) and assigns appropriate tooltips.
  *
  * @param results The aggregated A/B test results
  * @param mainRows Output vector for individual shader type rows
  * @param summaryRows Output vector for summary rows (Total, Other)
  */
void PerformanceOverlay::ConvertABTestResultsToRows(const std::vector<AggregatedDrawCallStats>& results, std::vector<DrawCallRow>& mainRows, std::vector<DrawCallRow>& summaryRows) const
{
	mainRows.clear();
	summaryRows.clear();
	for (const auto& stat : results) {
		DrawCallRow row;
		row.label = stat.label;
		row.shaderType = stat.shaderType;
		row.frameTime = stat.meanA;
		row.percent = (stat.meanA > 0.0f) ? (stat.meanA / (stat.meanA + stat.meanB) * 100.0f) : 0.0f;
		row.costPerCall = stat.medianA;
		row.enabled = true;
		row.testFrameTime = stat.meanB;
		row.testCostPerCall = stat.medianB;
		if (row.shaderType >= 0) {
			auto shaderType = static_cast<RE::BSShader::Type>(row.shaderType);
			auto tipIt = kShaderTypeTooltips.find(shaderType);
			if (tipIt != kShaderTypeTooltips.end()) {
				row.tooltip = tipIt->second;
			} else {
				row.tooltip = "Draw calls for this shader type.";
			}
		} else {
			auto maybeSpecialType = magic_enum::enum_cast<SpecialShaderType>(row.shaderType);
			if (maybeSpecialType.has_value()) {
				switch (*maybeSpecialType) {
				case SpecialShaderType::Total:
					row.tooltip = "Total frame time.";
					break;
				case SpecialShaderType::Other:
					row.tooltip = "Frame time not attributed to any measured shader type. This includes UI, post-processing, engine work, and any GPU activity not directly measured by the overlay.";
					break;
				}
			}
		}
		if (row.shaderType < 0) {
			summaryRows.push_back(row);
		} else {
			mainRows.push_back(row);
		}
	}
}

/**
  * @brief Builds color-coded legends for A/B test table columns
  *
  * This function creates comprehensive tooltip legends for each A/B test column,
  * explaining the meaning of colors and values. The legends help users understand
  * performance comparisons between Variant A (USER) and Variant B (TEST) configurations.
  *
  * @param theme The current UI theme settings
  * @return ABTestLegends structure containing all column legends
  */
ABTestLegends PerformanceOverlay::BuildABTestLegends(const Menu::ThemeSettings& theme) const
{
	ABTestLegends legends;

	legends.shaderType = {
		"Shader Type",
		{ { "Shader Type: The type of shader being measured.", theme.Palette.Text },
			{ "Click to toggle shader on/off for performance testing.", theme.Palette.Text } }
	};

	legends.aAvg = {
		"A Avg (ms)",
		{ { "A Avg (ms): Average frame time for Variant A (USER config).", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to Variant B):", theme.Palette.Text },
			{ "  Better (lower than B)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than B)", theme.StatusPalette.Error },
			{ "  Same as B", theme.Palette.Text } }
	};

	legends.bAvg = {
		"B Avg (ms)",
		{ { "B Avg (ms): Average frame time for Variant B (TEST config).", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to Variant A):", theme.Palette.Text },
			{ "  Better (lower than A)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than A)", theme.StatusPalette.Error },
			{ "  Same as A", theme.Palette.Text } }
	};

	legends.delta = {
		"Delta (ms)",
		{ { "Delta (ms): Difference between Variant B and Variant A (B - A).", theme.Palette.Text },
			{ "Negative values indicate Variant B is better (lower frame time).", theme.Palette.Text },
			{ "Positive values indicate Variant A is better (lower frame time).", theme.Palette.Text },
			{ "Percentage shows relative performance difference.", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend:", theme.Palette.Text },
			{ "  Negative (B better)", theme.StatusPalette.SuccessColor },
			{ "  Positive (A better)", theme.StatusPalette.Error },
			{ "  Zero (same)", theme.Palette.Text } }
	};

	legends.aMedian = {
		"A Median (ms)",
		{ { "A Median: Median frame time for Variant A (USER config).", theme.Palette.Text },
			{ "Median is less sensitive to outliers than average.", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to Variant B median):", theme.Palette.Text },
			{ "  Better (lower than B)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than B)", theme.StatusPalette.Error },
			{ "  Same as B", theme.Palette.Text } }
	};

	legends.bMedian = {
		"B Median (ms)",
		{ { "B Median: Median frame time for Variant B (TEST config).", theme.Palette.Text },
			{ "Median is less sensitive to outliers than average.", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to Variant A median):", theme.Palette.Text },
			{ "  Better (lower than A)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than A)", theme.StatusPalette.Error },
			{ "  Same as A", theme.Palette.Text } }
	};

	legends.medianDelta = {
		"Median Delta (ms)",
		{ { "Median Delta: Difference between Variant B and Variant A medians (B - A).", theme.Palette.Text },
			{ "Negative values indicate Variant B is better (lower median).", theme.Palette.Text },
			{ "Positive values indicate Variant A is better (lower median).", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend:", theme.Palette.Text },
			{ "  Negative (B better)", theme.StatusPalette.SuccessColor },
			{ "  Positive (A better)", theme.StatusPalette.Error },
			{ "  Zero (same)", theme.Palette.Text } }
	};

	return legends;
}

/**
  * @brief Builds column configurations for the A/B test results table
  *
  * This function creates column configurations for displaying A/B test results,
  * including average and median frame times for both variants, performance deltas,
  * and color-coded indicators for better/worse performance comparisons.
  *
  * @param theme The current UI theme settings
  * @param legends The color-coded legends for tooltips
  * @return Vector of column configurations for the table
  */
std::vector<ColumnConfig> PerformanceOverlay::BuildABTestResultsTableColumns(const Menu::ThemeSettings& theme, const ABTestLegends& legends) const
{
	std::vector<ColumnConfig> columns = {
		{ legends.shaderType.header,
			[theme](const DrawCallRow& row, int) {
				ImGui::TextUnformatted(row.label.c_str());
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
						// Add FPS for Total row
						if (row.label == "Total:") {
							float fps = row.frameTime > 0.0f ? 1000.0f / row.frameTime : 0.0f;
							ImGui::Text("FPS: %.2f", fps);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.label < b.label) : (a.label > b.label); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.shaderType.tooltip);
					}
				}
			} },
		{ legends.aAvg.header,
			[theme, legends](const DrawCallRow& row, int) {
				float value = row.frameTime;
				// Color A relative to B
				ImVec4 color = theme.Palette.Text;
				if (row.testFrameTime.has_value()) {
					if (value < *row.testFrameTime) {
						color = theme.StatusPalette.SuccessColor;  // A is better (lower) than B
					} else if (value > *row.testFrameTime) {
						color = theme.StatusPalette.Error;  // A is worse (higher) than B
					}
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							ImGui::Text("A (USER) FPS: %.2f", Util::CalcFPS(value));
						} else {
							Util::DrawColoredMultiLineTooltip(legends.aAvg.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.frameTime < b.frameTime) : (a.frameTime > b.frameTime); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.aAvg.tooltip);
					}
				}
			} },
		{ legends.bAvg.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testFrameTime.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float value = *row.testFrameTime;
				// Color B relative to A
				ImVec4 color = theme.Palette.Text;
				if (value < row.frameTime) {
					color = theme.StatusPalette.SuccessColor;  // B is better (lower) than A
				} else if (value > row.frameTime) {
					color = theme.StatusPalette.Error;  // B is worse (higher) than A
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							ImGui::Text("B (TEST) FPS: %.2f", Util::CalcFPS(value));
						} else {
							Util::DrawColoredMultiLineTooltip(legends.bAvg.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aVal = a.testFrameTime.value_or(FLT_MAX);
				float bVal = b.testFrameTime.value_or(FLT_MAX);
				return asc ? (aVal < bVal) : (aVal > bVal);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.bAvg.tooltip);
					}
				}
			} },
		{ legends.delta.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testFrameTime.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float delta = *row.testFrameTime - row.frameTime;
				// Color based on delta
				ImVec4 color = theme.Palette.Text;
				if (delta < 0.0f) {
					color = theme.StatusPalette.SuccessColor;  // Better performance (negative delta)
				} else if (delta > 0.0f) {
					color = theme.StatusPalette.Error;  // Worse performance (positive delta)
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatDeltaWithPercent(row.frameTime, *row.testFrameTime, PerformanceOverlay::Settings::kPercentDisplayThreshold).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.testFrameTime.has_value()) {
							// Show detailed values for rows with test data
							if (row.label == "Total:") {
								ImGui::TextUnformatted(T(TKEY("ab_delta_header"), "Delta (B - A):"));
								ImGui::Separator();
								ImGui::Text("A (USER) FPS: %.2f", Util::CalcFPS(row.frameTime));
								ImGui::Text("B (TEST) FPS: %.2f", Util::CalcFPS(*row.testFrameTime));
							} else {
								ImGui::TextUnformatted(T(TKEY("ab_delta_header"), "Delta (B - A):"));
								ImGui::Separator();
								ImGui::Text(T(TKEY("ab_user_frame_time"), "A (USER): %.3f ms"), row.frameTime);
								ImGui::Text(T(TKEY("ab_test_frame_time"), "B (TEST): %.3f ms"), *row.testFrameTime);
							}
							ImGui::Separator();
						}
						// Always show the delta legend for explanation
						Util::DrawColoredMultiLineTooltip(legends.delta.tooltip);
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aDelta = a.testFrameTime.value_or(0.0f) - a.frameTime;
				float bDelta = b.testFrameTime.value_or(0.0f) - b.frameTime;
				return asc ? (aDelta < bDelta) : (aDelta > bDelta);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.delta.tooltip);
					}
				}
			} },
		{ legends.aMedian.header,
			[theme, legends](const DrawCallRow& row, int) {
				float value = row.costPerCall;
				// Color A median relative to B median (stored in testCostPerCall for now)
				ImVec4 color = theme.Palette.Text;
				if (row.testCostPerCall.has_value()) {
					if (value < *row.testCostPerCall) {
						color = theme.StatusPalette.SuccessColor;  // A is better (lower) than B
					} else if (value > *row.testCostPerCall) {
						color = theme.StatusPalette.Error;  // A is worse (higher) than B
					}
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							Util::ColoredTextLines fpsTooltip{
								{ std::format("A (USER) Median FPS: {:.2f}", Util::CalcFPS(value)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.aMedian.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.costPerCall < b.costPerCall) : (a.costPerCall > b.costPerCall); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.aMedian.tooltip);
					}
				}
			} },
		{ legends.bMedian.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testCostPerCall.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float value = *row.testCostPerCall;
				// Color B median relative to A median
				ImVec4 color = theme.Palette.Text;
				if (value < row.costPerCall) {
					color = theme.StatusPalette.SuccessColor;  // B is better (lower) than A
				} else if (value > row.costPerCall) {
					color = theme.StatusPalette.Error;  // B is worse (higher) than A
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							Util::ColoredTextLines fpsTooltip{
								{ std::format("B (TEST) Median FPS: {:.2f}", Util::CalcFPS(value)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.bMedian.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aVal = a.testCostPerCall.value_or(FLT_MAX);
				float bVal = b.testCostPerCall.value_or(FLT_MAX);
				return asc ? (aVal < bVal) : (aVal > bVal);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.bMedian.tooltip);
					}
				}
			} },
		{ legends.medianDelta.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testCostPerCall.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float delta = *row.testCostPerCall - row.costPerCall;
				// Color based on delta
				ImVec4 color = theme.Palette.Text;
				if (delta < 0.0f) {
					color = theme.StatusPalette.SuccessColor;  // Better performance (negative delta)
				} else if (delta > 0.0f) {
					color = theme.StatusPalette.Error;  // Worse performance (positive delta)
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				std::string deltaStr = (delta > 0.0f) ? "+" + Util::FormatMilliseconds(delta) : Util::FormatMilliseconds(delta);
				ImGui::Text("%s", deltaStr.c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:" && row.testCostPerCall.has_value()) {
							Util::ColoredTextLines fpsTooltip{
								{ "Median Delta (B - A):", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ "", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ std::format("A (USER) Median FPS: {:.2f}", Util::CalcFPS(row.costPerCall)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ std::format("B (TEST) Median FPS: {:.2f}", Util::CalcFPS(*row.testCostPerCall)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ "", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ "Median is less sensitive to outliers than average.", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.medianDelta.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aDelta = a.testCostPerCall.value_or(0.0f) - a.costPerCall;
				float bDelta = b.testCostPerCall.value_or(0.0f) - b.costPerCall;
				return asc ? (aDelta < bDelta) : (aDelta > bDelta);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.medianDelta.tooltip);
					}
				}
			} }
	};

	return columns;
}

/**
  * @brief Draws the A/B testing section of the performance overlay
  *
  * This function handles all A/B testing related UI including:
  * - A/B test state management and data collection
  * - Display of aggregated A/B test results
  * - Settings difference comparison table
  * - A/B test controls (clear results, show/hide settings diff)
  *
  * @param allRows The current draw call rows for data collection
  */
void PerformanceOverlay::DrawABTestSection(const std::vector<DrawCallRow>& allRows)
{
	auto* menu = Menu::GetSingleton();
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTestingEnabled = abTestingManager && abTestingManager->IsEnabled();
	static bool lastUsingTestConfig = false;
	static bool wasAbTestActive = false;
	bool currentUsingTestConfig = abTestingManager && abTestingManager->IsUsingTestConfig();
	static std::string lastSettingsA, lastSettingsB;
	std::string currentSettingsA, currentSettingsB;
	auto& aggregator = abTestingManager->GetAggregator();
	if (abTestingEnabled) {
		// Serialize current settings for A and B from the aggregator
		if (aggregator.HasSettingsA())
			currentSettingsA = aggregator.GetSettingsA().dump();
		if (aggregator.HasSettingsB())
			currentSettingsB = aggregator.GetSettingsB().dump();
	}
	// Detect A/B test start/stop and variant switches
	bool settingsChanged = (currentSettingsA != lastSettingsA) || (currentSettingsB != lastSettingsB);
	if (abTestingEnabled && (!wasAbTestActive || settingsChanged)) {
		aggregator.Clear();
		aggregator.OnABSwitch(currentUsingTestConfig ? ABVariant::B : ABVariant::A);
		lastSettingsA = currentSettingsA;
		lastSettingsB = currentSettingsB;
	}
	if (abTestingEnabled && (currentUsingTestConfig != lastUsingTestConfig)) {
		aggregator.OnABSwitch(currentUsingTestConfig ? ABVariant::B : ABVariant::A);
	}
	if (!abTestingEnabled && wasAbTestActive) {
		aggregator.OnTestEnd();
	}
	wasAbTestActive = abTestingEnabled;
	lastUsingTestConfig = currentUsingTestConfig;

	// --- A/B Test Data Collection ---
	if (abTestingEnabled) {
		aggregator.OnFrame(allRows);  // Pass both main and summary rows
	}

	// Display A/B test results if available
	if (aggregator.HasResults()) {
		this->DrawABTestResultsTable();
		ImGui::Separator();
		// --- A/B Results Controls ---
		static bool showSettingsDiff = false;
		ImGui::BeginGroup();
		if (Util::Button(showSettingsDiff ? "Hide Settings Diff" : "Show Settings Diff")) {
			showSettingsDiff = !showSettingsDiff;
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("ab_clear_results"), "Clear A/B Test Results"))) {
			aggregator.Clear();
			this->settingsDiff.clear();
			this->settingsDiffLoaded = false;
			showSettingsDiff = false;
			// Also clear cached snapshots so diff does not linger after user opts to clear
			if (abTestingManager) {
				abTestingManager->ClearCachedSnapshots();
			}
			ImGui::EndGroup();
			ImGui::Separator();
			return;
		}
		ImGui::EndGroup();
		// --- Settings diff section (inline, toggled) ---
		if (showSettingsDiff) {
			if (!this->settingsDiffLoaded) {
				// Diff the in-memory snapshots ABTestingManager keeps of both configs
				if (abTestingManager && abTestingManager->HasCachedSnapshots())
					this->settingsDiff = abTestingManager->GetConfigDiffEntries();
				else
					this->settingsDiff.clear();
				this->settingsDiffLoaded = true;
			}
			ImGui::TextUnformatted(T(TKEY("ab_differences_header"), "Differences between USER (A) and TEST (B) configs:"));
			if (this->settingsDiff.empty()) {
				ImGui::TextUnformatted(T(TKEY("ab_no_differences"), "No setting changes detected between USER (A) and TEST (B) configs."));
			} else if (ImGui::BeginTable("ABSettingsDiffTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Sortable)) {
				ImGui::TableSetupColumn(T(TKEY("ab_column_setting_path"), "Setting Path"), ImGuiTableColumnFlags_DefaultSort);
				ImGui::TableSetupColumn(T(TKEY("ab_column_a_value"), "A Value"));
				ImGui::TableSetupColumn(T(TKEY("ab_column_b_value"), "B Value"));
				ImGui::TableHeadersRow();

				// Determine which variant performed better based on Total row
				bool variantABetter = false;
				bool variantBBetter = false;
				auto results = aggregator.GetAggregatedResults();
				for (const auto& stat : results) {
					auto maybeSpecialType = magic_enum::enum_cast<SpecialShaderType>(stat.shaderType);
					if (maybeSpecialType.has_value() && *maybeSpecialType == SpecialShaderType::Total) {  // Total row
						if (stat.meanA < stat.meanB) {
							variantABetter = true;  // A has lower frame time (better)
						} else if (stat.meanB < stat.meanA) {
							variantBBetter = true;  // B has lower frame time (better)
						}
						break;
					}
				}

				// Get theme for color coding
				const auto& theme = menu->GetTheme();

				// Sort the settings diff if needed
				std::vector<SettingsDiffEntry> sortedDiff = this->settingsDiff;
				static const std::vector<Util::TableRowSortFunc<SettingsDiffEntry>> diffSorts = {
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.path < b.path) : (a.path > b.path); },
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.aValue < b.aValue) : (a.aValue > b.aValue); },
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.bValue < b.bValue) : (a.bValue > b.bValue); },
				};
				Util::SortTableRows(sortedDiff, Util::ReadTableSortSpec(0, true), diffSorts);
				for (const auto& entry : sortedDiff) {
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(entry.path.c_str());
					// Only show the path as text, no custom tooltip guessing
					ImGui::TableSetColumnIndex(1);
					// Color A value based on performance
					if (variantABetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.SuccessColor);
						ImGui::TextUnformatted(entry.aValue.c_str());
						ImGui::PopStyleColor();
					} else if (variantBBetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Error);
						ImGui::TextUnformatted(entry.aValue.c_str());
						ImGui::PopStyleColor();
					} else {
						ImGui::TextUnformatted(entry.aValue.c_str());
					}
					ImGui::TableSetColumnIndex(2);
					// Color B value based on performance
					if (variantBBetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.SuccessColor);
						ImGui::TextUnformatted(entry.bValue.c_str());
						ImGui::PopStyleColor();
					} else if (variantABetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Error);
						ImGui::TextUnformatted(entry.bValue.c_str());
						ImGui::PopStyleColor();
					} else {
						ImGui::TextUnformatted(entry.bValue.c_str());
					}
				}
				ImGui::EndTable();
			}
			ImGui::Separator();
		}
	}
}
// ============================================================================
// TABLE BUILDING AND RENDERING FUNCTIONS
// ============================================================================

// Private helper for table rendering
void PerformanceOverlay::DrawDrawCallsTable(const std::vector<DrawCallRow>& mainRows, const std::vector<DrawCallRow>& summaryRows)
{
	static bool clearTestDataRequested = false;
	auto& overlay = globals::features::performanceOverlay;
	auto* menu = Menu::GetSingleton();
	const auto& theme = menu->GetTheme();

	// Capture test data and handle clear button
	overlay.CaptureTestData();
	bool anyTestData = !overlay.testData.empty();
	if (anyTestData) {
		if (Util::Button(T(TKEY("clear_test_data"), "Clear Test Data"))) {
			clearTestDataRequested = true;
		}
	}

	// Build legends and column configurations
	auto legends = overlay.BuildDrawCallLegends(theme, anyTestData);
	auto columns = overlay.BuildDrawCallTableColumns(theme, legends, anyTestData);

	// Build sorters
	std::vector<std::function<bool(const DrawCallRow&, const DrawCallRow&, bool)>> sorters;
	for (const auto& col : columns) sorters.push_back(col.sortFunc);

	// Create non-const copies for the table function
	std::vector<DrawCallRow> mainRowsCopy = mainRows;
	std::vector<DrawCallRow> summaryRowsCopy = summaryRows;

	// Create table row handler
	auto rowHandler = overlay.CreateTableRowHandler(columns);

	// Render the table
	Util::ShowSortedStringTableCustom<DrawCallRow>(
		"DrawCallOverlayTable",
		[&columns]() { std::vector<std::string> h; for (const auto& c : columns) h.push_back(c.header); return h; }(),
		mainRowsCopy,
		0,     // Default sort column (Shader Type)
		true,  // Default ascending
		sorters,
		rowHandler,
		summaryRowsCopy);

	// Handle clear test data request
	if (clearTestDataRequested) {
		overlay.ClearTestData();
		clearTestDataRequested = false;
	}
}

DrawCallLegends PerformanceOverlay::BuildDrawCallLegends(const Menu::ThemeSettings& theme, bool anyTestData) const
{
	(void)anyTestData;
	DrawCallLegends legends;

	legends.shaderType = {
		"Shader Type",
		{ { "Shader Type: The type of shader being measured.", theme.Palette.Text },
			{ "Click to toggle shader on/off for performance testing.", theme.Palette.Text } }
	};

	legends.drawCalls = {
		"Draw Calls",
		{ { "Draw Calls: Number of draw calls for this shader type in the current frame.", theme.Palette.Text } }
	};

	legends.frameTime = {
		"Frame Time (%)",
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Performance Color Legend (ms):", theme.Palette.Text },
			{ "  <= 2 ms", theme.StatusPalette.SuccessColor },
			{ "  > 2 ms and <= 5 ms", theme.StatusPalette.Warning },
			{ "  > 5 ms", theme.StatusPalette.Error } }
	};

	legends.costPerCall = {
		"Cost/Call",
		{ { "Cost/Call: Average time per draw call for this shader type.", theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (ms/call):", theme.Palette.Text },
			{ "  <= 0.05 ms/call", theme.StatusPalette.SuccessColor },
			{ "  > 0.05 ms and <= 0.2 ms/call", theme.StatusPalette.Warning },
			{ "  > 0.2 ms/call", theme.StatusPalette.Error } }
	};

	legends.testFrameTime = {
		"Test Frame Time (%)",
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to live data):", theme.Palette.Text },
			{ "  Better (lower than live)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than live)", theme.StatusPalette.Error },
			{ "  Same as live", theme.Palette.Text } }
	};

	legends.testCostPerCall = {
		"Test Cost/Call",
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ "Color Legend (compared to live data):", theme.Palette.Text },
			{ "  Better (lower than live)", theme.StatusPalette.SuccessColor },
			{ "  Worse (higher than live)", theme.StatusPalette.Error },
			{ "  Same as live", theme.Palette.Text } }
	};

	return legends;
}

std::vector<ColumnConfig> PerformanceOverlay::BuildDrawCallTableColumns(const Menu::ThemeSettings& theme, const DrawCallLegends& legends, bool anyTestData)
{
	// Build column configurations
	std::vector<ColumnConfig> columns = {
		{ legends.shaderType.header,
			[theme, this](const DrawCallRow& row, int) {
				if (!row.enabled)
					ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Disable);
				bool wasEnabled = row.enabled;
				if (Util::Selectable(row.label.c_str(), false)) {
					auto maybeType = magic_enum::enum_cast<RE::BSShader::Type>(row.shaderType);
					if (maybeType.has_value()) {
						auto classIndex = magic_enum::enum_integer(*maybeType) - 1;
						if (classIndex >= 0 && classIndex < magic_enum::enum_integer(RE::BSShader::Type::Total) - 1) {
							HandleShaderToggle(row, wasEnabled);
						}
					}
				}
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
					}
				}
				if (!row.enabled)
					ImGui::PopStyleColor();
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.label < b.label) : (a.label > b.label); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.shaderType.tooltip);
					}
				}
			} },
		{ legends.drawCalls.header,
			[](const DrawCallRow& row, int) {
				if (row.drawCalls == kDrawCallsNotApplicable) {
					ImGui::TextDisabled("-");
				} else {
					ImGui::Text("%d", row.drawCalls);
				}
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.drawCalls == kDrawCallsNotApplicable) {
							ImGui::TextUnformatted(T(TKEY("draw_calls_not_applicable"), "Draw Calls: Not applicable for unmeasured GPU time."));
						} else {
							ImGui::TextUnformatted(T(TKEY("draw_calls_tooltip"), "Draw Calls: Number of draw calls for this shader type in the current frame."));
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.drawCalls < b.drawCalls) : (a.drawCalls > b.drawCalls); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.drawCalls.tooltip);
					}
				}
			} }
	};

	columns.push_back(ColumnConfig{
		legends.frameTime.header,
		MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.frameTime; }, [](const auto& theme, float value, const DrawCallRow& row) {
			if (magic_enum::enum_cast<SpecialShaderType>(row.shaderType).has_value()) {
				return theme.Palette.Text;
			}
			return Util::GetThresholdColor(value, PerformanceOverlay::Settings::kFrameTimeGoodThreshold, PerformanceOverlay::Settings::kFrameTimeWarningThreshold, theme.StatusPalette.SuccessColor, theme.StatusPalette.Warning, theme.StatusPalette.Error); }, [](float /*value*/, const DrawCallRow& row) { return Util::FormatMilliseconds(row.frameTime) + " (" + Util::FormatPercent(row.percent) + ")"; }, legends.frameTime.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.percent < b.percent) : (a.percent > b.percent); }, [legends]() {
			 if (ImGui::IsItemHovered()) {
				 if (auto _tt = Util::HoverTooltipWrapper()) {
					 Util::DrawColoredMultiLineTooltip(legends.frameTime.tooltip);
				 }
			 } } });

	columns.push_back(ColumnConfig{
		legends.costPerCall.header,
		MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.costPerCall; }, [](const auto& theme, float value, const DrawCallRow& row) {
			if (magic_enum::enum_cast<SpecialShaderType>(row.shaderType).has_value()) {
				return theme.Palette.Text;
			}
			return Util::GetThresholdColor(value, PerformanceOverlay::Settings::kCostPerCallGoodThreshold, PerformanceOverlay::Settings::kCostPerCallWarningThreshold, theme.StatusPalette.SuccessColor, theme.StatusPalette.Warning, theme.StatusPalette.Error); }, [](float value, const DrawCallRow&) { return (value < PerformanceOverlay::Settings::kMicrosecondThreshold && value > 0.0f) ? Util::FormatMicroseconds(value * 1000.0f) : Util::FormatMilliseconds(value); }, legends.costPerCall.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.costPerCall < b.costPerCall) : (a.costPerCall > b.costPerCall); }, [legends]() {
			 if (ImGui::IsItemHovered()) {
				 if (auto _tt = Util::HoverTooltipWrapper()) {
					 Util::DrawColoredMultiLineTooltip(legends.costPerCall.tooltip);
				 }
			 } } });

	// Add test columns if present
	if (anyTestData) {
		columns.push_back(ColumnConfig{
			legends.testFrameTime.header,
			MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.testFrameTime; }, [](const auto& theme, float value, const DrawCallRow& row) {
					 if (value < row.frameTime)
						 return theme.StatusPalette.SuccessColor;
					 if (value > row.frameTime)
						 return theme.StatusPalette.Error;
					 return theme.Palette.Text; }, [this](float value, const DrawCallRow& row) { return Util::FormatMilliseconds(value) + " (" + Util::FormatPercent(testData[row.shaderType].percent) + ")"; }, legends.testFrameTime.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				 float aVal = a.testFrameTime.value_or(FLT_MAX);
				 float bVal = b.testFrameTime.value_or(FLT_MAX);
				 return asc ? (aVal < bVal) : (aVal > bVal); }, [legends]() {
				 if (ImGui::IsItemHovered()) {
					 if (auto _tt = Util::HoverTooltipWrapper()) {
						 Util::DrawColoredMultiLineTooltip(legends.testFrameTime.tooltip);
					 }
				 } } });

		columns.push_back(ColumnConfig{
			legends.testCostPerCall.header,
			MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.testCostPerCall; }, [](const auto& theme, float value, const DrawCallRow& row) {
					 if (value < row.costPerCall)
						 return theme.StatusPalette.SuccessColor;
					 if (value > row.costPerCall)
						 return theme.StatusPalette.Error;
					 return theme.Palette.Text; }, [](float value, const DrawCallRow&) { return (value < PerformanceOverlay::Settings::kMicrosecondThreshold && value > 0.0f) ? Util::FormatMicroseconds(value * 1000.0f) : Util::FormatMilliseconds(value); }, legends.testCostPerCall.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				 float aVal = a.testCostPerCall.value_or(FLT_MAX);
				 float bVal = b.testCostPerCall.value_or(FLT_MAX);
				 return asc ? (aVal < bVal) : (aVal > bVal); }, [legends]() {
				 if (ImGui::IsItemHovered()) {
					 if (auto _tt = Util::HoverTooltipWrapper()) {
						 Util::DrawColoredMultiLineTooltip(legends.testCostPerCall.tooltip);
					 }
				 } } });
	}

	return columns;
}

std::pair<std::vector<DrawCallRow>, std::vector<DrawCallRow>> PerformanceOverlay::BuildDrawCallRows(bool a_timePasses) const
{
	std::vector<DrawCallRow> mainRows;
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;

	globals::state->ForEachShaderTypeWithMetrics([&mainRows, &measuredSum, smoothedFrameTime, this](auto type, int typeIndex, float drawCalls, float frameTime, float percent, float costPerCall) {
		bool enabled = globals::state->enabledClasses[typeIndex - 1];
		std::optional<float> testFrameTime, testCostPerCall;
		auto it = this->testData.find(typeIndex);
		if (it != this->testData.end()) {
			testFrameTime = it->second.frameTime;
			testCostPerCall = it->second.costPerCall;
		}
		std::string label = std::string(magic_enum::enum_name(type)) + ":";
		std::string tooltip = "Draw calls for this shader type.";
		auto tipIt = kShaderTypeTooltips.find(type);
		if (tipIt != kShaderTypeTooltips.end()) {
			tooltip = tipIt->second;
		}
		mainRows.push_back({ label, typeIndex, static_cast<int>(drawCalls), frameTime, percent, costPerCall, tooltip, enabled, testFrameTime, testCostPerCall });
		measuredSum += frameTime;
	});

	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
	if (std::abs(otherFrameTime) < 1e-4f)
		otherFrameTime = 0.0f;

	if (a_timePasses)
		globals::profiler->KeepActive();
	float csPassesTime = a_timePasses ? globals::profiler->GetTotalTimeMs() : 0.0f;
	float csPercent = smoothedFrameTime > 0.0f ? (csPassesTime / smoothedFrameTime) * 100.0f : 0.0f;
	float presentTime = CalculatePresentTime(Util::CalculateOtherFrameTime(smoothedFrameTime, measuredSum));
	float presentPercent = smoothedFrameTime > 0.0f ? (presentTime / smoothedFrameTime) * 100.0f : 0.0f;

	std::optional<float> otherTestFrameTime, otherTestCostPerCall, totalTestFrameTime, totalTestCostPerCall;
	auto itOther = this->testData.find(magic_enum::enum_integer(SpecialShaderType::Other));
	if (itOther != this->testData.end()) {
		otherTestFrameTime = itOther->second.frameTime;
		otherTestCostPerCall = itOther->second.costPerCall;
	}
	auto itTotal = this->testData.find(magic_enum::enum_integer(SpecialShaderType::Total));
	if (itTotal != this->testData.end()) {
		totalTestFrameTime = itTotal->second.frameTime;
		totalTestCostPerCall = itTotal->second.costPerCall;
	}
	DrawCallRow csPassesRow = {
		"CS Passes:", magic_enum::enum_integer(SpecialShaderType::CSPasses), kDrawCallsNotApplicable, csPassesTime, csPercent,
		0.0f,
		std::string("GPU time spent in Community Shaders compute passes (profiled)."),
		true, std::nullopt, std::nullopt
	};
	DrawCallRow presentRow = {
		"Present:", magic_enum::enum_integer(SpecialShaderType::Present), kDrawCallsNotApplicable, presentTime, presentPercent,
		0.0f,
		std::string("CPU time spent waiting inside the swap chain Present call. Capped at the frame time not attributed to shader types, so it can read lower than the measured wait."),
		true, std::nullopt, std::nullopt
	};
	DrawCallRow otherRow = {
		"Other:", magic_enum::enum_integer(SpecialShaderType::Other), kDrawCallsNotApplicable, otherFrameTime, otherPercent,
		0.0f,
		std::string("Frame time not attributed to any measured shader type or to Present. This includes UI, post-processing, engine work, and CS compute passes (whose GPU time is shown separately)."),
		true, otherTestFrameTime, otherTestCostPerCall
	};
	float totalFrameTime = smoothedFrameTime;
	float totalPercent = 100.0f;

	DrawCallRow totalRow = {
		"Total:", magic_enum::enum_integer(SpecialShaderType::Total), static_cast<int>(globals::state->GetTotalSmoothedDrawCalls()), totalFrameTime, totalPercent,
		totalCostPerCall,
		std::string("Total frame time."),
		true, totalTestFrameTime, totalTestCostPerCall
	};
	std::vector<DrawCallRow> summaryRows;
	if (a_timePasses)
		summaryRows.push_back(csPassesRow);
	summaryRows.push_back(presentRow);
	summaryRows.push_back(otherRow);
	summaryRows.push_back(totalRow);
	return { mainRows, summaryRows };
}

/**
  * @brief Creates a table row handler for the draw calls table
  *
  * This function creates a lambda that handles rendering individual table rows,
  * including special handling for summary rows (Total, Other) and normal shader
  * type rows. It ensures proper tooltip display and click handling for each row type.
  *
  * @param columns The column configurations for the table
  * @param overlay Pointer to the performance overlay instance
  * @return Function that handles row rendering and interaction
  */
std::function<void(int, int, const DrawCallRow&)> PerformanceOverlay::CreateTableRowHandler(const std::vector<ColumnConfig>& columns)
{
	return [&columns, this](int rowIdx, int colIdx, const DrawCallRow& row) {
		(void)rowIdx;
		// Special handling for summary rows
		if ((row.label == "Total:" || row.label == "Other:") && colIdx == 0) {
			if (row.label == "Total:") {
				if (Util::Selectable(row.label.c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
					HandleTotalRowToggle();
				}
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
						float _fps = row.frameTime > 0.0f ? 1000.0f / row.frameTime : 0.0f;
						ImGui::Text("FPS: %.2f", _fps);
					}
				}
			} else if (row.label == "Other:") {
				ImGui::TextUnformatted(row.label.c_str());
				if (!row.tooltip.empty() && ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
					}
				}
			}
		} else if (row.label == "Total:" || row.label == "Other:") {
			// No tooltip for summary rows in non-label columns
			columns[colIdx].cellRender(row, colIdx);
		} else {
			// Normal row: ensure tooltips never modify cell content
			columns[colIdx].cellRender(row, colIdx);
		}
	};
}
// ============================================================================
// EVENT HANDLING FUNCTIONS
// ============================================================================

/**
  * @brief Handles shader type toggle functionality
  *
  * This function processes user clicks on shader type rows in the performance table.
  * When a shader is disabled, it captures the current performance data as test data
  * for comparison. This allows users to see the performance impact of disabling
  * specific shader types.
  *
  * @param row The draw call row that was clicked
  * @param wasEnabled Whether the shader was enabled before the click
  */
void PerformanceOverlay::HandleShaderToggle(const DrawCallRow& row, bool wasEnabled)
{
	auto maybeType = magic_enum::enum_cast<RE::BSShader::Type>(row.shaderType);
	if (!maybeType.has_value()) {
		return;
	}

	auto classIndex = magic_enum::enum_integer(*maybeType) - 1;
	if (classIndex < 0 || classIndex >= magic_enum::enum_integer(RE::BSShader::Type::Total) - 1) {
		return;
	}

	bool isDisabling = wasEnabled;
	float prevFrameTime = row.frameTime;
	float prevCostPerCall = row.costPerCall;

	// Capture live data for Total and Other before toggling
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	globals::state->ForEachShaderTypeWithMetrics([&measuredSum]([[maybe_unused]] auto type, [[maybe_unused]] int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, [[maybe_unused]] float percent, [[maybe_unused]] float costPerCall) {
		measuredSum += frameTime;
	});
	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);

	// Toggle the shader
	globals::state->enabledClasses[classIndex] = !wasEnabled;

	if (isDisabling) {
		// Save the last live value before disabling
		this->UpdateShaderTestData(row.shaderType, prevFrameTime, prevCostPerCall);
		// Save Total and Other test data as well
		this->testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
		this->testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
		this->testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&this->testDataLastUpdated);
	}
}

/**
  * @brief Handles the Total row toggle functionality
  *
  * This function processes clicks on the Total row in the performance table.
  * It toggles all shader types on/off simultaneously, allowing users to quickly
  * enable or disable all shaders for performance testing.
  */
void PerformanceOverlay::HandleTotalRowToggle()
{
	bool anyDisabled = false;
	globals::state->ForEachShaderTypeWithIndex([&anyDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (!globals::state->enabledClasses[classIndex]) {
			anyDisabled = true;
		}
	});
	globals::state->ForEachShaderTypeWithIndex([&anyDisabled]([[maybe_unused]] auto type, int classIndex) {
		globals::state->enabledClasses[classIndex] = anyDisabled;
	});

	// Update test data and timestamp for manual toggling (not just A/B test mode)
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTest = abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig();
	if (abTest) {
		this->UpdateAllShaderTestData();
	} else {
		// Manual toggle: update test data and timestamp
		float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
		float measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum]([[maybe_unused]] auto type, [[maybe_unused]] int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, [[maybe_unused]] float percent, [[maybe_unused]] float costPerCall) {
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		this->testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
		this->testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
		this->testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&this->testDataLastUpdated);
	}
}
// ============================================================================
// TEST DATA MANAGEMENT FUNCTIONS
// ============================================================================

// Static test data state

// Implement static member functions
/**
  * @brief Updates test data for a specific shader type during manual shader toggling
  *
  * This function captures performance data for a shader type when it's manually disabled,
  * allowing users to compare performance with/without specific shaders enabled.
  *
  * @param shaderType The shader type index to update test data for
  * @param frameTime The frame time contribution of this shader type (ms)
  * @param costPerCall The cost per draw call for this shader type (ms/call)
  *
  * @note This function also updates the Total and Other summary rows to maintain
  *       consistency with the current performance state
  */
void PerformanceOverlay::UpdateShaderTestData(int shaderType, float frameTime, float costPerCall)
{
	UpdateShaderTestDataEntry(shaderType, frameTime, costPerCall);

	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	for (const auto& [type, data] : testData) {
		if (type >= 0)
			measuredSum += data.frameTime;
	}

	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
	UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);

	testDataSource = TestDataSource::ManualShaderToggle;
	QueryPerformanceCounter(&testDataLastUpdated);
}

/**
  * @brief Updates test data for all shader types during A/B test Variant B execution
  *
  * This function captures comprehensive performance data for all shader types when
  * running in A/B test mode with Variant B (test config) active. It ensures that
  * all shader types, including Total and Other summary rows, have current test data
  * for accurate performance comparison.
  *
  * @note This function only captures data when A/B testing is enabled and using
  *       Variant B (test config). It does nothing in manual shader toggle mode.
  */
void PerformanceOverlay::UpdateAllShaderTestData()
{
	// Check if all shaders are disabled
	bool allDisabled = true;
	globals::state->ForEachShaderTypeWithIndex([&allDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (globals::state->enabledClasses[classIndex]) {
			allDisabled = false;
		}
	});
	if (allDisabled) {
		testData.clear();
		testDataSource = TestDataSource::None;
		return;
	}

	// Only capture test data if we're in A/B test mode AND using Variant B (test config)
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTest = abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig();
	if (!abTest) {
		// If not in A/B test Variant B, don't capture test data
		return;
	}

	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;

	globals::state->ForEachShaderTypeWithMetrics([&measuredSum, smoothedFrameTime, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
		this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
		measuredSum += frameTime;
	});

	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
	UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
	testDataSource = TestDataSource::ABTest_VariantB;
	QueryPerformanceCounter(&testDataLastUpdated);
}

std::string PerformanceOverlay::GetTestDataTooltip() const
{
	switch (testDataSource) {
	case TestDataSource::ABTest_VariantB:
		return std::string("Test data from Test (Variant B).\nLast updated: ") + Util::TimeAgoStringQPC(testDataLastUpdated, state.overlayTimingFrequency) + " ago.";
	case TestDataSource::ManualShaderToggle:
		return std::string("Test data from manual shader toggle.\nLast updated: ") + Util::TimeAgoStringQPC(testDataLastUpdated, state.overlayTimingFrequency) + " ago.";
	default:
		return "No test data available.";
	}
}

// --- TEST DATA CAPTURE LOGIC ---
// Test data is captured in two scenarios:
// 1. A/B Test Mode (Variant B): If abTestingEnabled && usingTestConfig, we continuously capture test data
//    for all shader types, "Other", and "Total" every frame. This allows live comparison between
//    Variant A (user config) and Variant B (test config).
// 2. Manual Shader Toggle: If any shader is disabled, we capture test data for the disabled shaders
//    (and summary rows) at the moment of disabling, and keep it until cleared. This allows users to
//    compare performance with/without specific shaders enabled.
// Test data is only cleared by the "Clear Test Data" button or if all shaders are disabled (rare edge case).
void PerformanceOverlay::CaptureTestData()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTestActive = (abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig());
	bool anyShaderDisabled = false;
	globals::state->ForEachShaderTypeWithIndex([&anyShaderDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (!globals::state->enabledClasses[classIndex]) {
			anyShaderDisabled = true;
		}
	});
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	if (abTestActive) {
		measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum, smoothedFrameTime, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
			this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
		testDataSource = TestDataSource::ABTest_VariantB;
		QueryPerformanceCounter(&testDataLastUpdated);
	} else if (anyShaderDisabled) {
		measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum, smoothedFrameTime, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
			bool enabled = globals::state->enabledClasses[typeIndex - 1];
			if (!enabled) {
				this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
			}
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
		testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&testDataLastUpdated);
	}
}

void PerformanceOverlay::ClearTestData()
{
	testData.clear();
	testDataSource = TestDataSource::None;
}

// Static helper method implementations
void PerformanceOverlay::UpdateShaderTestDataEntry(int shaderType, float frameTime, float costPerCall, float percent)
{
	testData[shaderType] = { frameTime, costPerCall, percent };
}

void PerformanceOverlay::UpdateSummaryTestData(float smoothedFrameTime, float otherFrameTime, float otherPercent, float totalCostPerCall)
{
	testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
	testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
}
// ============================================================================
// PERFORMANCE OVERLAY STATE MANAGEMENT
// ============================================================================

void PerformanceOverlay::UpdateMetrics()
{
	// Called once per present. Everything here is measurement only -- no ImGui -- because a
	// metric that stops updating when the overlay is hidden reports the hidden interval as one
	// enormous frame the moment it comes back, which is what made the 1% low read zero.
	static uint32_t s_lastMetricFrame = UINT32_MAX;
	const uint32_t metricFrame = globals::state ? globals::state->frameCount : 0u;
	if (s_lastMetricFrame == metricFrame)
		return;
	s_lastMetricFrame = metricFrame;

	state.isFrameGenerationActive = globals::features::upscaling.IsFrameGenerationActive();

	// Sync frame history buffer size with user settings
	settings.FrameHistorySize = std::clamp(
		settings.FrameHistorySize,
		settings.kMinFrameHistorySize,
		settings.kMaxFrameHistorySize);
	state.frameTimeHistory.Resize(settings.FrameHistorySize);
	state.postFGFrameTimeHistory.Resize(settings.FrameHistorySize);
	state.updateTimeHistory.Resize(settings.FrameHistorySize);
	state.inputRateHistory.Resize(settings.FrameHistorySize);

	// The present intervals: stamped where each frame was handed to the swap chain (FrameTiming), which in native mode is the
	// submission thread, not this one. This thread's own loop can run unevenly while the presents stay even, and the reverse.
	FrameTiming::RegisterThread(FrameTiming::Thread::Render);
	REX::W32::QueryPerformanceCounter(&state.currentFrameCounter);
	const int64_t elapsedCounter = state.currentFrameCounter - state.lastFrameCounter;
	state.lastFrameCounter = state.currentFrameCounter;
	std::array<float, 64> intervals{};
	std::size_t intervalCount = FrameTiming::TakePresentIntervals(intervals);
	if (intervalCount == 0 && !FrameTiming::Stamping()) {
		// Nothing stamps presents yet: this thread's own interval.
		intervals[0] = Util::CalcFrameTime(elapsedCounter, state.frequency);
		intervalCount = 1;
	}
	if (intervalCount > 0) {
		state.frameTimeMs = intervals[intervalCount - 1];
		state.fps = Util::CalcFPS(state.frameTimeMs);
	}

	// Calculate smooth values for display using the user-defined update interval
	// Initialize overlay timing frequency if needed
	if (state.overlayTimingFrequency.QuadPart == 0) {
		QueryPerformanceFrequency(&state.overlayTimingFrequency);
		QueryPerformanceCounter(&state.lastUpdateTime);
	}

	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	float deltaTime = (now.QuadPart - state.lastUpdateTime.QuadPart) /
	                  static_cast<float>(state.overlayTimingFrequency.QuadPart);
	state.lastUpdateTime = now;

	// Input: the input thread's mouse events a second over this rendered frame's interval. Raw Input reports only while the mouse
	// moves, so a still mouse reads 0.
	Input::Thread::Stats input;
	if (Input::Thread::Running()) {
		input = Input::Thread::GetStats();
		const std::uint64_t mouse = input.reports + input.fallbackReads;
		if (state.inputSeen && deltaTime > 0.0f)
			state.inputRateHistory.Push(static_cast<float>(static_cast<double>(mouse - state.lastMouseEvents) / deltaTime));
		state.lastMouseEvents = mouse;
		state.lastPadPolls = input.padPolls;
		state.inputSeen = true;
		state.inputGraphMax = GraphTop(state.inputRateHistory.GetData(), state.inputGraphMax, Settings::kInputGraphMinRange, Settings::kInputGraphMinRange, 1.0e5f);
	}

	// Every present goes into the history: the graph and the 1% low see each interval once.
	for (std::size_t i = 0; i < intervalCount; ++i) {
		const float interval = intervals[i];
		state.frameTimeHistory.Push(interval);
		state.window.presentMs += interval;
		++state.window.presents;
		state.window.maxPresentMs = (std::max)(state.window.maxPresentMs, interval);
	}
	++state.window.renders;
	state.window.waitMs += FrameTiming::TakeWaitMs();

	state.smoothedMinFrameTime = 0.0f;
	state.smoothedMaxFrameTime = GraphTop(state.frameTimeHistory.GetData(), state.smoothedMaxFrameTime, kDefaultFrameTimeMs, Settings::kGraphMinSpread, Settings::kGraphMaxRangeMs);

	// Game updates: every main-loop pass's interval goes into the update graph's history, as every present's goes into the frame
	// time graph's.
	{
		std::array<float, 64> updates{};
		const std::size_t count = FrameTiming::TakeUpdateIntervals(updates);
		for (std::size_t i = 0; i < count; ++i)
			state.updateTimeHistory.Push(updates[i]);
		state.updateGraphMax = GraphTop(state.updateTimeHistory.GetData(), state.updateGraphMax, kDefaultFrameTimeMs, Settings::kGraphMinSpread, Settings::kUpdateGraphMaxRangeMs);
	}

	if (state.isFrameGenerationActive) {
		// Prefer the frame-generation swapchain's own presented-frame counter: differencing it over
		// time gives the true post-FG rate. The per-present multiplier is a flag that reads 1 on any
		// present with no prepared frame -- with FSR-FG roughly a third of presents are un-prepared,
		// so sampling it instantaneously made Post-FG FPS flicker to the un-doubled value.
		// Pick the source by who owns present, not by whether the counter happens to read zero. The
		// counter belongs to FSR-FG's swapchain and is a running total that is never reset, so after
		// switching to DLSS-G it holds a stale non-zero value: it no longer advances, so the counter
		// branch cannot fire, and it is not zero, so the fallback cannot either.
		auto* streamline = Streamline::GetSingleton();
		const bool fsrOwnsPresent = streamline->IsFSRFGPresentOwner();
		const uint64_t presented = fsrOwnsPresent ? streamline->GetTotalPresentedFrames() : 0u;
		if (fsrOwnsPresent) {
			// The FSR present counter is authoritative only while it advances. It sits at zero until sl.fsr_g's present loop
			// publishes it, and it is not written while the game is paused or a menu is up, because the capture call lives on the
			// gameplay path. When it does not move, fall back to the multiplier estimate the DLSS-G path uses.
			// Per frame, not averaged over a window, so the True graph compares with the Render graph.
			if (deltaTime > 0.0f) {
				const uint64_t deltaPresented =
					(state.lastPresentedFrames != 0 && presented > state.lastPresentedFrames)
						? presented - state.lastPresentedFrames
						: 0u;
				if (deltaPresented > 0u) {
					state.postFGFrameTimeMs = (deltaTime * 1000.0f) / static_cast<float>(deltaPresented);
					state.postFGFps = state.postFGFrameTimeMs > 0.0f ? 1000.0f / state.postFGFrameTimeMs : 0.0f;
					state.presentedStalledSeconds = 0.0f;
				} else if (state.postFGFrameTimeMs <= 0.0f ||
					(state.presentedStalledSeconds += deltaTime) > 0.5f) {
					// Either nothing has been published yet, or the counter has stopped advancing --
					// a swapchain recreate (a vsync toggle, an FG method switch) leaves it frozen, and
					// holding the last derived rate then reports a stale figure indefinitely. Fall back to the reported multiplier instead.
					const float fsrMultiplier = static_cast<float>(
						std::max(streamline->GetFrameGenerationMultiplier(), 2u));
					state.postFGFps = state.fps * fsrMultiplier;
					state.postFGFrameTimeMs = state.frameTimeMs / fsrMultiplier;
				}
			}
		} else {
			// DLSS-G publishes no such counter: fall back to the reported multiplier.
			const uint32_t rawMultiplier = streamline->GetFrameGenerationMultiplier();
			const float multiplier = static_cast<float>(std::max(rawMultiplier, 2u));
			state.postFGFrameTimeMs = state.frameTimeMs / multiplier;
			state.postFGFps = state.fps * multiplier;
			// Drop any partial window left by FSR-FG so a switch back starts clean.
			state.presentedAccum = 0.0f;
			state.presentedElapsed = 0.0f;
		}
		state.lastPresentedFrames = presented;
		if (state.postFGFrameTimeMs > 0.0f)
			state.postFGFrameTimeHistory.Push(state.postFGFrameTimeMs);
	} else {
		state.postFGFrameTimeMs = 0.0f;
		state.postFGFps = 0.0f;
		state.lastPresentedFrames = 0;
		state.presentedAccum = 0.0f;
		state.presentedElapsed = 0.0f;
	}

	// Periodic present-rate trace. The overlay is the only place these numbers exist, so when the
	// question is "why is the frame rate not going above the refresh rate", there was nothing in
	// the log to answer it. Samples what the overlay itself shows, once every few seconds.
	{
		static float s_traceTimer = 0.0f;
		s_traceTimer += deltaTime;
		if (s_traceTimer >= 5.0f) {
			s_traceTimer = 0.0f;
			auto& up = globals::features::upscaling;
			logger::info("[Perf] rendered {:.1f} fps ({:.2f} ms) | post-FG {:.1f} fps ({:.2f} ms) | fg={} method={} mult={}",
				state.fps, state.frameTimeMs, state.postFGFps, state.postFGFrameTimeMs,
				state.isFrameGenerationActive ? "on" : "off",
				up.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG ? "DLSS-G" : "FSR-FG",
				Streamline::GetSingleton()->GetFrameGenerationMultiplier());
		}
	}

	// Pacing trace. The averaged frame rate says nothing about how evenly frames land, which is
	// the thing that actually gets noticed, so report the spread of the same history the graphs
	// draw: median, 99th percentile and worst, for the render and true timelines.
	{
		static float s_pacingTimer = 0.0f;
		s_pacingTimer += deltaTime;
		if (s_pacingTimer >= 5.0f) {
			s_pacingTimer = 0.0f;
			// Same figures the overlay shows, so a log from a play session can be compared against
			// what was on screen. p99 is included because it is the interval the 1% low is derived
			// from, and it says how long the worst frames actually were.
			const auto p99 = [](std::span<const float> a_hist) {
				std::vector<float> v;
				v.reserve(a_hist.size());
				for (float s : a_hist)
					if (s > 0.0f)
						v.push_back(s);
				if (v.empty())
					return 0.0f;
				std::sort(v.begin(), v.end());
				return v[static_cast<size_t>(static_cast<double>(v.size() - 1) * 0.99)];
			};
			auto& up = globals::features::upscaling;
			logger::info("[Pacing] render {:.0f} | {:.0f} (1%L), p99 {:.2f} ms | true {:.0f} | {:.0f} (1%L), p99 {:.2f} ms | fg={} method={}",
				state.avgFps, state.low1PctFps, p99(state.frameTimeHistory.GetData()),
				state.postFGAvgFps, state.postFGLow1PctFps, p99(state.postFGFrameTimeHistory.GetData()),
				state.isFrameGenerationActive ? "on" : "off",
				up.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG ? "DLSS-G" : "FSR-FG");
			// The frame timing rows as shown, from the last update interval.
			const auto& r = state.readout;
			logger::info("[Pacing] shown: present {:.2f} ms (max {:.1f}), {:.1f} presents/s, {:.1f} renders/s | {} thread {:.2f} ms/frame ({:.0f}%), wait {:.2f} ms | submit {:.2f} ms/frame ({:.0f}%) | main {:.2f} ms/pass ({:.0f}%), {:.0f} passes/s, {:.0f} lane steps/s",
				r.presentMs, r.maxPresentMs, r.presentsPerS, r.rendersPerS, r.rendersOnMain ? "main" : "render", r.renderCpuMs, r.renderBusy * 100.0f, r.waitMs,
				r.submitCpuMs, r.submitBusy * 100.0f, r.mainCpuMs, r.mainBusy * 100.0f, r.mainPassesPerS, r.laneStepsPerS);
		}
	}

	// The readouts: means over the update interval, never one sampled frame (one frame of an uneven stream read as a different
	// number every half second).
	state.updateTimer += deltaTime;
	if (state.updateTimer >= settings.UpdateInterval) {
		auto& w = state.window;
		auto& r = state.readout;
		const double seconds = state.updateTimer;
		const double wallMs = seconds * 1000.0;
		const auto passes = FrameTiming::Passes();
		const std::uint64_t snapshot = Snapshot::CurrentId();
		const double renderCpu = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Render);
		const double mainCpu = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Main);
		const double submitCpu = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Submit);
		if (w.started && seconds > 0.0) {
			r.presentMs = w.presents ? static_cast<float>(w.presentMs / w.presents) : 0.0f;
			r.maxPresentMs = w.maxPresentMs;
			r.presentsPerS = static_cast<float>(w.presents / seconds);
			r.rendersPerS = static_cast<float>(w.renders / seconds);
			const double frames = (std::max)(1u, w.renders);
			r.renderCpuMs = static_cast<float>((renderCpu - w.renderCpuMs) / frames);
			r.renderBusy = static_cast<float>((renderCpu - w.renderCpuMs) / wallMs);
			r.waitMs = static_cast<float>(w.waitMs / frames);
			r.submitCpuMs = submitCpu > 0.0 ? static_cast<float>((submitCpu - w.submitCpuMs) / frames) : 0.0f;
			r.submitBusy = submitCpu > 0.0 ? static_cast<float>((submitCpu - w.submitCpuMs) / wallMs) : 0.0f;
			// Main-loop passes from the lane's count; without the lane, one game update per snapshot.
			const double mainPasses = passes.passes > w.passes ? static_cast<double>(passes.passes - w.passes) :
			                                                     static_cast<double>(snapshot - w.snapshot);
			r.mainPassesPerS = static_cast<float>(mainPasses / seconds);
			r.laneStepsPerS = static_cast<float>(static_cast<double>(passes.laneSteps - w.laneSteps) / seconds);
			r.mainCpuMs = mainCpu > 0.0 && mainPasses > 0.0 ? static_cast<float>((mainCpu - w.mainCpuMs) / mainPasses) : 0.0f;
			r.mainBusy = mainCpu > 0.0 ? static_cast<float>((mainCpu - w.mainCpuMs) / wallMs) : 0.0f;
			r.rendersOnMain = FrameTiming::SameThread(FrameTiming::Thread::Main, FrameTiming::Thread::Render);
			r.mousePerS = state.inputSeen ? static_cast<float>(static_cast<double>(state.lastMouseEvents - w.mouseEvents) / seconds) : 0.0f;
			r.padPerS = state.inputSeen && input.padConnected ? static_cast<float>(static_cast<double>(state.lastPadPolls - w.padPolls) / seconds) : 0.0f;
			if (r.presentMs > 0.0f) {
				state.smoothFrameTimeMs = r.presentMs;
				state.smoothFps = 1000.0f / r.presentMs;
			}
		}
		w = {};
		w.started = true;
		w.renderCpuMs = renderCpu;
		w.mainCpuMs = mainCpu;
		w.submitCpuMs = submitCpu;
		w.passes = passes.passes;
		w.laneSteps = passes.laneSteps;
		w.snapshot = snapshot;
		w.mouseEvents = state.lastMouseEvents;
		w.padPolls = state.lastPadPolls;
		state.postFGSmoothFps = state.postFGFps;
		state.postFGSmoothFrameTimeMs = state.postFGFrameTimeMs;

		// Average and 1% low, the way an overlay usually reports them: the 1% low is the mean of the worst one percent of
		// intervals, converted to a frame rate, so a handful of long frames shows up as a number instead of disappearing into
		// the average.
		const auto summarise = [](std::span<const float> a_hist, float& a_avgFps, float& a_lowFps) {
			std::vector<float> v;
			v.reserve(a_hist.size());
			for (float s : a_hist)
				if (s > 0.0f)
					v.push_back(s);
			if (v.empty()) {
				a_avgFps = a_lowFps = 0.0f;
				return;
			}
			const double mean = std::accumulate(v.begin(), v.end(), 0.0) / double(v.size());
			a_avgFps = mean > 0.001 ? static_cast<float>(1000.0 / mean) : 0.0f;
			std::sort(v.begin(), v.end());
			const size_t worst = std::max<size_t>(1u, v.size() / 100u);
			const double worstMean =
				std::accumulate(v.end() - worst, v.end(), 0.0) / double(worst);
			a_lowFps = worstMean > 0.001 ? static_cast<float>(1000.0 / worstMean) : 0.0f;
		};
		summarise(state.frameTimeHistory.GetData(), state.avgFps, state.low1PctFps);
		summarise(state.postFGFrameTimeHistory.GetData(), state.postFGAvgFps, state.postFGLow1PctFps);
		summarise(state.updateTimeHistory.GetData(), state.avgUpdates, state.low1PctUpdates);

		state.updateTimer = 0.0f;
	}
}
#undef I18N_KEY_PREFIX
