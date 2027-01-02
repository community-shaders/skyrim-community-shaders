/**
 * @file PerformanceOverlay.cpp
 * @brief Real-time performance monitoring system for Skyrim Community Shaders
 *
 * This module provides comprehensive performance monitoring capabilities including:
 * - Real-time FPS and frame time tracking with configurable update intervals
 * - Scene draw calls by view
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
#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Feature.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Input/InputThread.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.perf_overlay."

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <imgui.h>
#include <utility>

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
	Style,
	TargetFPS,
	ColorCodeValues,
	HighlightStutters,
	HiddenProfilerGroups)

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
		Util::SectionCard card("##OverlayStyle", ICON_TI_CHART_BAR, T(TKEY("style"), "Style"));
		const std::array<const char*, static_cast<size_t>(PerfOverlayStyle::Count)> styleLabels = {
			T(TKEY("style_classic"), "Classic"),
			T(TKEY("style_osd"), "OSD"),
			T(TKEY("style_compact_bar"), "Compact Bar"),
			T(TKEY("style_analysis"), "Analysis"),
			T(TKEY("style_minimal"), "Minimal"),
		};
		const std::array<const char*, static_cast<size_t>(PerfOverlayStyle::Count)> styleHints = {
			T(TKEY("style_classic_hint"), "The original layout, with the draw call table and render pass graph."),
			T(TKEY("style_osd_hint"), "An on-screen display in the style of hardware monitors: coloured labels, aligned values and a spike-style frametime graph."),
			T(TKEY("style_compact_bar_hint"), "One slim line of key numbers with a small sparkline. Takes the least room."),
			T(TKEY("style_analysis_hint"), "Now / Avg / Min / Max for each metric over the last 5 seconds, with a framed graph and a target frametime line."),
			T(TKEY("style_minimal_hint"), "A single large FPS number with frametime and 1% low beneath it."),
		};
		int style = static_cast<int>(GetStyle());
		if (Util::SegmentedControl("##OverlayStyleSelect", styleLabels.data(), static_cast<int>(styleLabels.size()), style))
			this->settings.Style = style;
		Util::SettingHint(styleHints[static_cast<size_t>(style)], false);

		if (GetStyle() != PerfOverlayStyle::Classic) {
			Util::SettingColumns columns("##OverlayStyleColumns", 3, 9.0f);
			Util::FitNextItemWithLabel(T(TKEY("target_fps"), "Target FPS"));
			ImGui::SliderFloat(T(TKEY("target_fps"), "Target FPS"), &this->settings.TargetFPS, Settings::kMinTargetFPS, Settings::kMaxTargetFPS, "%.0f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("target_fps_tooltip"), "The frame rate you aim for. Readouts turn amber below 95% of it and red below 75%, and the graph draws a line at its frametime."));
			columns.Next();
			ImGui::Checkbox(T(TKEY("color_code_values"), "Colour-Code Values"), &this->settings.ColorCodeValues);
			columns.Next();
			ImGui::Checkbox(T(TKEY("highlight_stutters"), "Highlight Stutters"), &this->settings.HighlightStutters);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("highlight_stutters_tooltip"), "Draws graph spikes red when a frame takes more than twice the smoothed frametime."));
		}
	}

	{
		Util::SectionCard card("##OverlayDisplay", ICON_TI_EYE, T(TKEY("display_options"), "Display Options"));
		Util::SettingColumns columns("##OverlayDisplayColumns", 3, 9.0f);
		ImGui::Checkbox(T(TKEY("show_fps"), "Show FPS Counter"), &this->settings.ShowFPS);
		ImGui::Checkbox(T(TKEY("show_draw_calls"), "Show Draw Calls"), &this->settings.ShowDrawCalls);
		columns.Next();
		ImGui::Checkbox(T(TKEY("show_vram"), "Show VRAM Usage"), &this->settings.ShowVRAM);
		ImGui::Checkbox(T(TKEY("show_pass_breakdown"), "Show Pass Breakdown"), &this->settings.ShowPassBreakdown);
		Util::HoverTip(T(TKEY("show_pass_breakdown_tooltip"), "Times every render pass on the GPU and shows each one's cost in the overlay."));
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
			Util::HoverTip(T(TKEY("show_update_graph_tooltip"), "The time between game updates (passes of the game's main loop), with the update rate. Uneven updates show as spikes even when the frame rate is steady."));
			if (Input::Thread::Running()) {
				ImGui::Checkbox(T(TKEY("show_input_graph"), "Show Input Rate Graph"), &this->settings.ShowInputGraph);
				Util::HoverTip(T(TKEY("show_input_graph_tooltip"), "Mouse events a second as the input thread reads them, at each rendered frame. The mouse reports only while it moves; a steady line at the mouse's polling rate is what late look draws from."));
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
				ImGui::TextUnformatted(T(TKEY("update_interval_tooltip"), "How long the FPS readout averages over, and how often it refreshes. Higher values steady it, lower values follow changes faster. Avg and 1% low refresh at this rate too."));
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
	this->settings.Style = std::clamp(this->settings.Style, 0, static_cast<int>(PerfOverlayStyle::Count) - 1);
	this->settings.TargetFPS = std::isfinite(this->settings.TargetFPS) ? std::clamp(this->settings.TargetFPS, Settings::kMinTargetFPS, Settings::kMaxTargetFPS) : Settings{}.TargetFPS;
	this->settings.UpdateInterval = std::isfinite(this->settings.UpdateInterval) ? std::clamp(this->settings.UpdateInterval, 0.001f, Settings::kMaxUpdateInterval) : Settings{}.UpdateInterval;
	// Hand-edited configs: drop empty and repeated groups
	auto& hidden = this->settings.HiddenProfilerGroups;
	std::erase_if(hidden, [](const std::string& group) { return group.empty(); });
	std::ranges::sort(hidden);
	hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
}

void PerformanceOverlay::RestoreDefaultSettings()
{
	this->settings = PerformanceOverlay::Settings{};
}

void PerformanceOverlay::UpdateMetrics()
{
	metrics.Update(settings.FrameHistorySize, settings.UpdateInterval, IsOverlayVisible());
}

#undef I18N_KEY_PREFIX
