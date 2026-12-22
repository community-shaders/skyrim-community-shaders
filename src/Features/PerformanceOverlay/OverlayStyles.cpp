/**
 * @file OverlayStyles.cpp
 * @brief The performance overlay's visual styles: the Classic layout's sections and the other presets.
 *
 * Every style reads the metrics PerformanceOverlay::UpdateMetrics keeps (smoothed FPS and frametime,
 * Avg / 1% low / min / max over the frame history, and the history itself) plus VRAM and draw calls; only the
 * presentation differs. Values sit in fixed-width, right-aligned slots so changing digits don't move the
 * text around them, and the window auto-sizes to its content.
 */

#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Input/InputThread.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/UI.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "feature.perf_overlay."

namespace
{
	/** @brief Colours of one overlay style. Good / warning / bad readouts come from the theme's status palette. */
	struct StylePalette
	{
		ImVec4 label;
		ImVec4 value;
		ImVec4 unit;
		ImVec4 graphLine;
		ImVec4 graphFill;
		ImVec4 background;
	};

	StylePalette GetPalette(PerfOverlayStyle style)
	{
		const ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text);
		const ImVec4 dim = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
		const ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
		const ImVec4 accentFill(accent.x, accent.y, accent.z, 0.18f);
		switch (style) {
		case PerfOverlayStyle::OSD:
			// Amber on black: the classic hardware monitor on-screen display
			return { ImVec4(1.0f, 0.62f, 0.12f, 1.0f), ImVec4(0.96f, 0.96f, 0.96f, 1.0f), ImVec4(0.70f, 0.70f, 0.70f, 1.0f),
				ImVec4(1.0f, 0.62f, 0.12f, 1.0f), ImVec4(1.0f, 0.62f, 0.12f, 0.18f), ImVec4(0.0f, 0.0f, 0.0f, 1.0f) };
		case PerfOverlayStyle::Analysis:
			return { dim, text, dim, ImVec4(0.45f, 0.85f, 0.55f, 1.0f), ImVec4(0.45f, 0.85f, 0.55f, 0.14f), ImVec4(0.03f, 0.03f, 0.05f, 1.0f) };
		default:
			return { dim, text, dim, accent, accentFill, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg) };
		}
	}

	// Analysis row label colours, one hue per metric so rows can be told apart at a glance
	constexpr ImVec4 kFrameColor(1.0f, 0.85f, 0.30f, 1.0f);
	constexpr ImVec4 kFpsColor(0.45f, 0.85f, 0.55f, 1.0f);
	constexpr ImVec4 kLowColor(0.40f, 0.80f, 1.0f, 1.0f);
	constexpr ImVec4 kPostFGColor(0.75f, 0.55f, 1.0f, 1.0f);
	constexpr ImVec4 kVRAMColor(0.95f, 0.45f, 0.85f, 1.0f);
	constexpr ImVec4 kDrawCallColor(0.85f, 0.85f, 0.85f, 1.0f);

	constexpr const char* kUnitFps = "FPS";
	constexpr const char* kUnitMs = "ms";
	constexpr const char* kUnitGB = "GB";
	constexpr const char* kUnitPercent = "%";

	/** @brief Colour of a frame rate against the target: good from 95% of it, warning from 75%, bad below. */
	ImVec4 RateColor(float fps, float targetFps, const ImVec4& neutral, bool colorCode)
	{
		if (!colorCode || fps <= 0.0f || !globals::menu)
			return neutral;
		const auto& status = globals::menu->GetTheme().StatusPalette;
		if (fps >= targetFps * 0.95f)
			return status.SuccessColor;
		if (fps >= targetFps * 0.75f)
			return status.Warning;
		return status.Error;
	}

	/** @brief Frame rate of a frametime, or 0 for none. */
	float ToFps(float ms)
	{
		return ms > 0.0f ? 1000.0f / ms : 0.0f;
	}

	/** @brief "--" while a statistic is still warming up, so the slot isn't blank. */
	std::string FormatOrDash(float value, int decimals)
	{
		if (value <= 0.0f)
			return "--";
		return std::format("{:.{}f}", value, decimals);
	}

	struct VRAMInfo
	{
		float usedGB = 0.0f;
		float budgetGB = 0.0f;
	};

	std::optional<VRAMInfo> QueryVRAM()
	{
		if (!globals::menu)
			return std::nullopt;
		const auto adapter = globals::menu->GetDXGIAdapter3();
		if (!adapter)
			return std::nullopt;
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
			return std::nullopt;
		constexpr float kBytesPerGB = 1024.0f * 1024.0f * 1024.0f;
		return VRAMInfo{ info.CurrentUsage / kBytesPerGB, info.Budget / kBytesPerGB };
	}

	/** @brief One value of a metric row: the number, its unit (may be empty) and the number's colour. */
	struct Cell
	{
		std::string value;
		const char* unit = "";
		ImVec4 color;
	};

	/** @brief Column widths of a block of metric rows, in pixels at the current font size. */
	struct RowLayout
	{
		float labelWidth = 0.0f;  ///< Label column, gap included
		float valueWidth = 0.0f;  ///< Each value is right-aligned to this width
		float unitWidth = 0.0f;   ///< Room after a value for its unit; 0 for unitless columns
		float gap = 0.0f;         ///< Between a value and its unit, and between cells
	};

	float MaxTextWidth(std::initializer_list<const char*> texts)
	{
		float width = 0.0f;
		for (const char* text : texts)
			width = std::max(width, ImGui::CalcTextSize(text).x);
		return width;
	}

	/**
	 * @brief Draws a label and its cells on one line. Values are right-aligned in their slot so digits
	 * changing width never shift the units or the cells after them.
	 */
	void DrawRow(const RowLayout& layout, const char* label, const ImVec4& labelColor, std::span<const Cell> cells, const ImVec4& unitColor)
	{
		const float x0 = ImGui::GetCursorPosX();
		ImGui::TextColored(labelColor, "%s", label);
		float x = x0 + layout.labelWidth;
		for (const Cell& cell : cells) {
			if (!cell.value.empty()) {
				const float width = ImGui::CalcTextSize(cell.value.c_str()).x;
				ImGui::SameLine(x + layout.valueWidth - width, 0.0f);
				ImGui::TextColored(cell.color, "%s", cell.value.c_str());
				if (cell.unit && *cell.unit) {
					ImGui::SameLine(x + layout.valueWidth + layout.gap * 0.5f, 0.0f);
					ImGui::TextColored(unitColor, "%s", cell.unit);
				}
			}
			x += layout.valueWidth + (layout.unitWidth > 0.0f ? layout.gap * 0.5f + layout.unitWidth : 0.0f) + layout.gap;
		}
	}

	/** @brief Total width DrawRow takes for a number of cells. */
	float RowWidth(const RowLayout& layout, int cellCount)
	{
		const float cell = layout.valueWidth + (layout.unitWidth > 0.0f ? layout.gap * 0.5f + layout.unitWidth : 0.0f);
		return layout.labelWidth + cell * static_cast<float>(cellCount) + layout.gap * static_cast<float>(std::max(0, cellCount - 1));
	}

	struct GraphOptions
	{
		ImVec4 line;
		ImVec4 fill;
		ImVec4 stutter;
		ImVec4 target;
		ImVec4 frame;            ///< Border and backdrop; alpha 0 draws none
		float targetMs = 0.0f;   ///< Horizontal reference line; 0 or out of range hides it
		float stutterMs = 0.0f;  ///< Columns above this are drawn in the stutter colour; 0 disables
		float lineThickness = 1.0f;
		bool filled = true;      ///< Shades the area under the line
		bool fpsGuides = false;  ///< Labelled reference lines at kGuideFps that fall inside the range
	};

	/** @brief Frame rates the graph's reference lines mark when GraphOptions::fpsGuides is set. */
	constexpr float kGuideFps[] = { 30.0f, 60.0f, 120.0f };

	/** @brief Draws the reference lines for kGuideFps below yMaxMs, each labelled at its right end. */
	void DrawFpsGuides(ImDrawList* drawList, ImVec2 p0, ImVec2 p1, float yMaxMs)
	{
		ImFont* font = ImGui::GetFont();
		const float labelSize = ImGui::GetFontSize() * 0.75f;
		const float inset = ImGui::GetFontSize() * 0.25f;
		const ImU32 lineColor = ImGui::GetColorU32(ImGuiCol_Separator, 0.6f);
		const ImU32 labelColor = ImGui::GetColorU32(ImGuiCol_TextDisabled);
		for (const float fps : kGuideFps) {
			const float ms = 1000.0f / fps;
			if (ms >= yMaxMs)
				continue;
			const float y = std::floor(p1.y - (ms / yMaxMs) * (p1.y - p0.y)) + 0.5f;
			// Skip a line whose label would not fit above it
			if (y - labelSize < p0.y)
				continue;
			drawList->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), lineColor);
			const std::string label = std::format("{:.0f} {}", fps, kUnitFps);
			const ImVec2 labelExtent = font->CalcTextSizeA(labelSize, FLT_MAX, 0.0f, label.c_str());
			drawList->AddText(font, labelSize, ImVec2(p1.x - labelExtent.x - inset, y - labelExtent.y), labelColor, label.c_str());
		}
	}

	/**
	 * @brief Draws frame history from 0 to yMaxMs, oldest on the left. Each pixel column shows the slowest
	 * frame it covers, so single-frame spikes stay visible however long the history is.
	 */
	void DrawFrameTimeGraph(const CircularBuffer<float>& history, ImVec2 size, float yMaxMs, const GraphOptions& options)
	{
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		ImGui::Dummy(size);
		if (size.x < 2.0f || size.y < 2.0f || !(yMaxMs > 0.0f))
			return;

		auto* drawList = ImGui::GetWindowDrawList();
		const ImVec2 p1(p0.x + size.x, p0.y + size.y);
		if (options.frame.w > 0.0f) {
			drawList->AddRectFilled(p0, p1, ImGui::GetColorU32(ImVec4(options.frame.x, options.frame.y, options.frame.z, options.frame.w * 0.15f)));
			drawList->AddRect(p0, p1, ImGui::GetColorU32(options.frame));
		}

		const auto toY = [&](float ms) { return p1.y - std::clamp(ms / yMaxMs, 0.0f, 1.0f) * size.y; };
		if (options.fpsGuides)
			DrawFpsGuides(drawList, p0, p1, yMaxMs);
		if (options.targetMs > 0.0f && options.targetMs < yMaxMs) {
			const float y = std::floor(toY(options.targetMs)) + 0.5f;
			drawList->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), ImGui::GetColorU32(options.target));
		}

		const auto data = history.GetData();
		const size_t count = data.size();
		if (count == 0)
			return;
		const size_t head = history.GetHeadIdx();  // Next write slot, so the oldest sample
		const int columns = std::max(1, static_cast<int>(size.x));

		const ImU32 lineColor = ImGui::GetColorU32(options.line);
		const ImU32 fillColor = ImGui::GetColorU32(options.fill);
		const ImU32 stutterColor = ImGui::GetColorU32(options.stutter);

		std::vector<ImVec2> points;
		points.reserve(static_cast<size_t>(columns));
		const auto flush = [&] {
			if (points.size() >= 2)
				drawList->AddPolyline(points.data(), static_cast<int>(points.size()), lineColor, ImDrawFlags_None, options.lineThickness);
			points.clear();
		};

		for (int column = 0; column < columns; ++column) {
			const size_t begin = static_cast<size_t>(column) * count / static_cast<size_t>(columns);
			const size_t end = std::max(begin + 1, static_cast<size_t>(column + 1) * count / static_cast<size_t>(columns));
			float slowest = 0.0f;
			for (size_t i = begin; i < end && i < count; ++i)
				slowest = std::max(slowest, data[(head + i) % count]);
			if (!(slowest > 0.0f)) {
				// History not filled yet
				flush();
				continue;
			}
			const float x = p0.x + static_cast<float>(column) + 0.5f;
			const float y = toY(slowest);
			const bool stutter = options.stutterMs > 0.0f && slowest > options.stutterMs;
			if (stutter)
				drawList->AddLine(ImVec2(x, p1.y), ImVec2(x, y), stutterColor);
			else if (options.filled)
				drawList->AddLine(ImVec2(x, p1.y), ImVec2(x, y), fillColor);
			points.emplace_back(x, y);
		}
		flush();
	}

	/** @brief Thin horizontal usage bar, filled to fraction. */
	void DrawUsageBar(ImVec2 size, float fraction, const ImVec4& color)
	{
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		ImGui::Dummy(size);
		auto* drawList = ImGui::GetWindowDrawList();
		const ImVec2 p1(p0.x + size.x, p0.y + size.y);
		const float rounding = size.y * 0.5f;
		drawList->AddRectFilled(p0, p1, ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.2f)), rounding);
		const float filled = size.x * std::clamp(fraction, 0.0f, 1.0f);
		if (filled > 0.0f)
			drawList->AddRectFilled(p0, ImVec2(p0.x + filled, p1.y), ImGui::GetColorU32(color), rounding);
	}

	/** @brief Colour of a VRAM bar: the base colour, then warning from 85% of the budget and error from 95%. */
	ImVec4 VRAMColor(float fraction, const ImVec4& base)
	{
		const auto& status = globals::menu->GetTheme().StatusPalette;
		return fraction >= 0.95f ? status.Error : fraction >= 0.85f ? status.Warning :
		                                                              base;
	}

	/**
	 * @brief Classic section heading: a dim label, a hairline to the right edge of the content width, and an
	 * optional dim readout right-aligned at the end of the line.
	 * @param gapAbove Leaves a little room above, for every heading but the first.
	 */
	void SectionHeading(const char* label, float width, const std::string& readout, bool gapAbove)
	{
		const float fontSize = ImGui::GetFontSize();
		if (gapAbove)
			ImGui::Dummy(ImVec2(0.0f, fontSize * 0.3f));
		const float x0 = ImGui::GetCursorPosX();
		const ImVec2 start = ImGui::GetCursorScreenPos();
		ImGui::TextDisabled("%s", label);
		float lineEnd = start.x + width;
		if (!readout.empty()) {
			const float readoutWidth = ImGui::CalcTextSize(readout.c_str()).x;
			ImGui::SameLine(x0 + width - readoutWidth, 0.0f);
			ImGui::TextDisabled("%s", readout.c_str());
			lineEnd -= readoutWidth;
		}
		const float gap = fontSize * 0.5f;
		const float lineStart = start.x + ImGui::CalcTextSize(label).x + gap;
		lineEnd -= readout.empty() ? 0.0f : gap;
		if (lineEnd > lineStart) {
			const float y = std::floor(start.y + ImGui::GetTextLineHeight() * 0.5f) + 0.5f;
			ImGui::GetWindowDrawList()->AddLine(ImVec2(lineStart, y), ImVec2(lineEnd, y), ImGui::GetColorU32(ImGuiCol_Separator));
		}
	}

	/** @brief A frame history to graph, with the smoothed frametime and range that go with it. */
	struct GraphSource
	{
		const CircularBuffer<float>* history = nullptr;
		float smoothMs = 0.0f;
		float yMaxMs = 0.0f;
		bool postFG = false;
	};

	/**
	 * @brief The graphs the toggles ask for: pre-FG, then post-FG while frame generation runs.
	 * The post-FG range scales with the measured post-FG frame time.
	 * @param firstOnly Only the first graph, for the single-line styles.
	 */
	std::vector<GraphSource> GetGraphSources(const PerformanceOverlay& overlay, bool firstOnly)
	{
		using Settings = PerformanceOverlay::Settings;
		const auto& settings = overlay.settings;
		const auto& state = overlay.state;
		std::vector<GraphSource> sources;
		if (!settings.ShowFPS)
			return sources;
		const float preYMax = std::max(state.smoothedMaxFrameTime, state.smoothFrameTimeMs * Settings::kStutterRatio);
		if (settings.ShowPreFGFrameTimeGraph)
			sources.push_back({ &state.frameTimeHistory, state.smoothFrameTimeMs, preYMax, false });
		if (state.isFrameGenerationActive && settings.ShowPostFGFrameTimeGraph && !(firstOnly && !sources.empty()))
			sources.push_back({ &state.postFGFrameTimeHistory, state.postFGSmoothFrameTimeMs, std::max(state.postFGWindowMaxFrameTimeMs, state.postFGSmoothFrameTimeMs * Settings::kStutterRatio), true });
		return sources;
	}
}

PerfOverlayStyle PerformanceOverlay::GetStyle() const
{
	return static_cast<PerfOverlayStyle>(std::clamp(settings.Style, 0, static_cast<int>(PerfOverlayStyle::Count) - 1));
}

void PerformanceOverlay::DrawStyledOverlay()
{
	auto* menu = globals::menu;
	const PerfOverlayStyle style = GetStyle();
	const StylePalette palette = GetPalette(style);
	const float scale = Util::GetUIScale();

	// Built every frame like the Classic layout, as A/B testing aggregates from them
	// Only Analysis shows passes; timing them costs GPU time.
	auto [mainRows, summaryRows] = BuildDrawCallRows(style == PerfOverlayStyle::Analysis && settings.ShowPassBreakdown);
	std::vector<DrawCallRow> allRows = mainRows;
	allRows.insert(allRows.end(), summaryRows.begin(), summaryRows.end());

	ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
	if (!menu->IsOpen())
		flags |= ImGuiWindowFlags_NoInputs;

	float rounding = 6.0f;
	ImVec2 padding(10.0f, 6.0f);
	switch (style) {
	case PerfOverlayStyle::OSD:
		rounding = 0.0f;
		padding = ImVec2(8.0f, 6.0f);
		break;
	case PerfOverlayStyle::CompactBar:
		padding = ImVec2(10.0f, 4.0f);
		break;
	case PerfOverlayStyle::Analysis:
		rounding = 3.0f;
		padding = ImVec2(10.0f, 8.0f);
		break;
	case PerfOverlayStyle::Minimal:
		padding = ImVec2(12.0f, 8.0f);
		break;
	default:
		break;
	}

	const ImVec4 background(palette.background.x, palette.background.y, palette.background.z, settings.BackgroundOpacity);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, background);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, settings.ShowBorder ? std::max(1.0f, scale) : 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding.x * scale, padding.y * scale));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));

	// Same placement as the Classic window: only a drag saves a position
	// A fresh default placement (first show, or Reset Position) moves the window even while it stays visible.
	bool placeNow = false;
	if (settings.PositionSet) {
		defaultPlacement.reset();
	} else if (!defaultPlacement) {
		const float defaultPad = std::floor(Settings::kDefaultWindowPadding * scale);
		defaultPlacement = ImVec2(defaultPad, defaultPad);
		placeNow = true;
	}
	const ImVec2 placedPos = settings.PositionSet ? settings.Position : *defaultPlacement;
	ImGui::SetNextWindowPos(placedPos, placeNow ? ImGuiCond_Always : ImGuiCond_Appearing);

	Util::BeginWithRoundedClose(std::format("{}{}", T(TKEY("overlay_title"), "Performance Overlay"), kStyledWindowId).c_str(), nullptr, flags);

	const ImVec2 currentPos = ImGui::GetWindowPos();
	if (currentPos.x != placedPos.x || currentPos.y != placedPos.y) {
		settings.Position = currentPos;
		settings.PositionSet = true;
	}

	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * scale, 2.0f * scale));
	ImGui::SetWindowFontScale(settings.TextSize);

	switch (style) {
	case PerfOverlayStyle::OSD:
		DrawOSDStyle();
		break;
	case PerfOverlayStyle::CompactBar:
		DrawCompactBarStyle();
		break;
	case PerfOverlayStyle::Analysis:
		DrawAnalysisStyle();
		break;
	case PerfOverlayStyle::Minimal:
		DrawMinimalStyle();
		break;
	default:
		break;
	}

	ImGui::SetWindowFontScale(1.0f);
	ImGui::PopStyleVar();  // ItemSpacing

	DrawABTestSection(allRows);

	ImGui::End();
	ImGui::PopStyleVar(4);  // WindowMinSize, WindowPadding, WindowRounding, WindowBorderSize
	ImGui::PopStyleColor();
}

void PerformanceOverlay::DrawClassicStyle(const std::vector<DrawCallRow>& mainRows, const std::vector<DrawCallRow>& summaryRows)
{
	const float scale = Util::GetUIScale();
	const bool fg = state.isFrameGenerationActive;
	const ImVec4 textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
	const ImVec4 dimColor = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
	const float fontSize = ImGui::GetFontSize();

	// Fixed content width that every section fills, so changing numbers never resize the window
	float baseWidth = Settings::kClassicBaseWidth;
	const bool showPasses = settings.ShowPassBreakdown && settings.ShowCSPasses;
	if (settings.ShowDrawCalls || showPasses)
		baseWidth = Settings::kDrawCallsTableWidth;
	if (settings.ShowDrawCalls && !testData.empty())
		baseWidth = Settings::kDrawCallsTestTableWidth;
	const float width = baseWidth * scale * settings.TextSize;
	const float x0 = ImGui::GetCursorPosX();
	ImGui::Dummy(ImVec2(width, 0.0f));

	bool firstSection = true;
	const auto heading = [&](const char* label, const std::string& readout) {
		SectionHeading(label, width, readout, !firstSection);
		firstSection = false;
	};

	if (settings.ShowFPS) {
		firstSection = false;

		// Large frame rate, right-aligned in a fixed slot so its unit doesn't move as digits change
		ImGui::SetWindowFontScale(settings.TextSize * 1.9f);
		const std::string fpsText = std::format("{:.1f}", state.smoothFps);
		const float slot = ImGui::CalcTextSize("000.0").x;  // i18n-ignore: width template
		ImGui::SetCursorPosX(x0 + std::max(0.0f, slot - ImGui::CalcTextSize(fpsText.c_str()).x));
		ImGui::TextColored(textColor, "%s", fpsText.c_str());
		const float baseline = ImGui::GetItemRectMax().y - ImGui::GetFontSize() * 0.12f;
		ImGui::SetWindowFontScale(settings.TextSize);

		// Unit after the number and the frametime at the right edge, both on the number's baseline
		const float smallTop = baseline - ImGui::GetTextLineHeight();
		ImGui::SameLine(0.0f, fontSize * 0.35f);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, smallTop));
		ImGui::TextColored(dimColor, "%s", fg ? T(TKEY("render_fps"), "Render FPS") : kUnitFps);
		const std::string msText = std::format("{:.2f} {}", state.smoothFrameTimeMs, kUnitMs);
		ImGui::SameLine(x0 + width - ImGui::CalcTextSize(msText.c_str()).x, 0.0f);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, smallTop));
		ImGui::TextColored(textColor, "%s", msText.c_str());

		// Avg and 1% low over the rolling window, then the generated frame rate
		const auto stat = [&](const char* label, const std::string& value, bool first) {
			if (!first)
				ImGui::SameLine(0.0f, fontSize);
			ImGui::TextColored(dimColor, "%s", label);
			ImGui::SameLine(0.0f, fontSize * 0.3f);
			ImGui::TextColored(textColor, "%s", value.c_str());
		};
		ImGui::BeginGroup();
		stat(T(TKEY("classic_avg"), "Avg"), FormatOrDash(state.avgFps, 1), true);
		stat(T(TKEY("classic_one_percent_low"), "1% Low"), FormatOrDash(state.low1PctFps, 1), false);
		ImGui::EndGroup();
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", T(TKEY("avg_low_tooltip"), "Average FPS and 1% low (the mean of the slowest one percent of frames, as a frame rate) over the frames the graph shows."));
		if (fg) {
			stat(T(TKEY("true_fps"), "True FPS"), std::format("{:.1f}", state.postFGSmoothFps), true);
			ImGui::SameLine(0.0f, fontSize * 0.3f);
			ImGui::TextColored(dimColor, "%s", std::format("({:.2f} {})", state.postFGSmoothFrameTimeMs, kUnitMs).c_str());
			stat(T(TKEY("classic_avg"), "Avg"), FormatOrDash(state.postFGAvgFps, 1), false);
			stat(T(TKEY("classic_one_percent_low"), "1% Low"), FormatOrDash(state.postFGLow1PctFps, 1), false);
		}

		DrawFrameTiming(width);

		for (const GraphSource& source : GetGraphSources(*this, false)) {
			ImGui::Dummy(ImVec2(0.0f, fontSize * 0.2f));
			const char* graphLabel = !fg           ? T(TKEY("classic_frametime"), "Frametime") :
			                         source.postFG ? T(TKEY("classic_frametime_true"), "True frametime") :
			                                         T(TKEY("classic_frametime_render"), "Render frametime");
			ImGui::TextColored(dimColor, "%s", graphLabel);
			// Slowest frame of the history, which is what a spike on the graph reads as
			const float worstMs = source.postFG ? state.postFGWindowMaxFrameTimeMs : state.windowMaxFrameTimeMs;
			if (worstMs > 0.0f) {
				const std::string worst = I18n::GetSingleton()->Format(TKEY("classic_graph_worst"), { { "ms", std::format("{:.1f}", worstMs) } }, "worst {ms} ms");
				ImGui::SameLine(x0 + width - ImGui::CalcTextSize(worst.c_str()).x, 0.0f);
				ImGui::TextColored(dimColor, "%s", worst.c_str());
			}

			const ImVec4 line = source.postFG ? ImVec4(0.35f, 0.65f, 1.0f, 1.0f) : globals::menu->GetTheme().StatusPalette.SuccessColor;
			GraphOptions options;
			options.line = line;
			options.fill = ImVec4(line.x, line.y, line.z, 0.15f);
			options.frame = ImGui::GetStyleColorVec4(ImGuiCol_Border);
			options.lineThickness = std::max(1.0f, 1.25f * scale);
			options.fpsGuides = true;
			ImGui::SetCursorPosX(x0);
			DrawFrameTimeGraph(*source.history, ImVec2(width, fontSize * 3.2f), source.yMaxMs, options);
		}

		if (settings.ShowUpdateGraph)
			DrawUpdateGraph(width);
		if (settings.ShowInputGraph && Input::Thread::Running())
			DrawInputGraph(width);
	}

	if (settings.ShowDrawCalls) {
		heading(T(TKEY("classic_draw_calls"), "Draw Calls"), "");
		ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(Settings::kClassicCellPadding.x * scale, Settings::kClassicCellPadding.y * scale));
		DrawDrawCallsTable(mainRows, summaryRows);
		ImGui::PopStyleVar();  // CellPadding
	}

	if (showPasses) {
		globals::profiler->KeepActive();
		const float passesMs = globals::profiler->GetTotalTimeMs();
		heading(T(TKEY("classic_render_passes"), "Render Passes"), passesMs > 0.0f ? std::format("{:.2f} {}", passesMs, kUnitMs) : std::string());
		ProfilingRenderer::RenderOverlayGraph();
	}

	if (settings.ShowVRAM && globals::menu->GetDXGIAdapter3()) {
		if (auto vram = QueryVRAM()) {
			const float fraction = vram->usedGB / vram->budgetGB;
			heading(T(TKEY("classic_vram"), "VRAM"), std::format("{:.2f} / {:.2f} {}  ({:.0f}%)", vram->usedGB, vram->budgetGB, kUnitGB, fraction * 100.0f));
			ImGui::SetCursorPosX(x0);
			DrawUsageBar(ImVec2(width, std::max(3.0f, fontSize * 0.3f)), fraction, VRAMColor(fraction, ImGui::GetStyleColorVec4(ImGuiCol_CheckMark)));
		} else {
			heading(T(TKEY("classic_vram"), "VRAM"), "");
			ImGui::TextDisabled("%s", T(TKEY("vram_not_available"), "VRAM Usage: Not available"));
		}
	}
}

void PerformanceOverlay::DrawOSDStyle()
{
	const StylePalette palette = GetPalette(PerfOverlayStyle::OSD);
	const auto& status = globals::menu->GetTheme().StatusPalette;
	const bool fg = state.isFrameGenerationActive;
	const float shownFps = fg ? state.postFGSmoothFps : state.smoothFps;

	const char* labelFps = fg ? T(TKEY("osd_fps_fg"), "FPS (FG)") : T(TKEY("osd_fps"), "FPS");
	const char* labelRaw = T(TKEY("osd_raw"), "Raw");
	const char* labelAvg = T(TKEY("osd_avg"), "Avg");
	const char* labelLow = T(TKEY("osd_one_percent_low"), "1% Low");
	const char* labelVRAM = T(TKEY("osd_vram"), "VRAM");
	const char* labelDrawCalls = T(TKEY("osd_draw_calls"), "Draws");
	const char* labelFrametime = T(TKEY("osd_frametime"), "Frametime");

	RowLayout layout;
	layout.gap = ImGui::GetFontSize() * 0.6f;
	layout.labelWidth = MaxTextWidth({ labelFps, labelRaw, labelAvg, labelLow, labelVRAM, labelDrawCalls }) + layout.gap * 2.0f;
	layout.valueWidth = ImGui::CalcTextSize("0000.0").x;  // i18n-ignore: width template
	layout.unitWidth = MaxTextWidth({ kUnitFps, kUnitMs, kUnitGB, kUnitPercent });

	if (settings.ShowFPS) {
		const ImVec4 rateColor = RateColor(shownFps, settings.TargetFPS, palette.value, settings.ColorCodeValues);
		const Cell fpsCells[] = {
			{ std::format("{:.0f}", shownFps), kUnitFps, rateColor },
			{ std::format("{:.1f}", fg ? state.postFGSmoothFrameTimeMs : state.smoothFrameTimeMs), kUnitMs, palette.value },
		};
		DrawRow(layout, labelFps, palette.label, fpsCells, palette.unit);
		if (fg) {
			const Cell rawCells[] = {
				{ std::format("{:.0f}", state.smoothFps), kUnitFps, palette.value },
				{ std::format("{:.1f}", state.smoothFrameTimeMs), kUnitMs, palette.value },
			};
			DrawRow(layout, labelRaw, palette.label, rawCells, palette.unit);
		}
		const float shownLow = fg ? state.postFGLow1PctFps : state.low1PctFps;
		const Cell avgCells[] = { { FormatOrDash(fg ? state.postFGAvgFps : state.avgFps, 0), kUnitFps, palette.value } };
		DrawRow(layout, labelAvg, palette.label, avgCells, palette.unit);
		const Cell lowCells[] = { { FormatOrDash(shownLow, 0), kUnitFps,
			RateColor(shownLow, settings.TargetFPS, palette.value, settings.ColorCodeValues) } };
		DrawRow(layout, labelLow, palette.label, lowCells, palette.unit);
	}

	if (settings.ShowVRAM) {
		if (auto vram = QueryVRAM()) {
			const float percent = 100.0f * vram->usedGB / vram->budgetGB;
			const ImVec4 percentColor = !settings.ColorCodeValues ? palette.value : percent >= 95.0f ? status.Error :
			                                                                    percent >= 85.0f     ? status.Warning :
			                                                                                           palette.value;
			const Cell vramCells[] = {
				{ std::format("{:.2f}", vram->usedGB), kUnitGB, palette.value },
				{ std::format("{:.0f}", percent), kUnitPercent, percentColor },
			};
			DrawRow(layout, labelVRAM, palette.label, vramCells, palette.unit);
		}
	}

	if (settings.ShowDrawCalls) {
		const Cell drawCells[] = { { std::format("{:.0f}", globals::state->GetTotalSmoothedDrawCalls()), "", palette.value } };
		DrawRow(layout, labelDrawCalls, palette.label, drawCells, palette.unit);
	}

	for (const GraphSource& source : GetGraphSources(*this, false)) {
		ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.2f));
		ImGui::TextColored(palette.label, "%s", !fg ? labelFrametime : source.postFG ? T(TKEY("osd_frametime_post_fg"), "Frametime (Post-FG)") :
																					   T(TKEY("osd_frametime_pre_fg"), "Frametime (Pre-FG)"));
		const std::string current = std::format("{:.1f} {}", source.smoothMs, kUnitMs);
		const float valueWidth = ImGui::CalcTextSize(current.c_str()).x;
		const float graphWidth = std::max(RowWidth(layout, 2) - valueWidth - layout.gap, ImGui::GetFontSize() * 8.0f);
		const float graphHeight = ImGui::GetFontSize() * 2.2f;

		GraphOptions options;
		options.line = palette.graphLine;
		options.fill = palette.graphFill;
		options.stutter = status.Error;
		options.target = ImVec4(palette.unit.x, palette.unit.y, palette.unit.z, 0.35f);
		options.frame = ImVec4(0, 0, 0, 0);
		options.targetMs = 1000.0f / settings.TargetFPS;
		options.stutterMs = settings.HighlightStutters ? source.smoothMs * Settings::kStutterRatio : 0.0f;
		options.lineThickness = std::max(1.0f, 1.25f * Util::GetUIScale());
		DrawFrameTimeGraph(*source.history, ImVec2(graphWidth, graphHeight), source.yMaxMs, options);

		// Current value beside the graph, level with its bottom
		ImGui::SameLine(0.0f, layout.gap);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + graphHeight - ImGui::GetTextLineHeight());
		ImGui::TextColored(palette.value, "%s", current.c_str());
	}
}

void PerformanceOverlay::DrawCompactBarStyle()
{
	const StylePalette palette = GetPalette(PerfOverlayStyle::CompactBar);
	const bool fg = state.isFrameGenerationActive;
	const float shownLow = fg ? state.postFGLow1PctFps : state.low1PctFps;
	const float spacing = ImGui::GetFontSize() * 0.3f;
	const float groupGap = ImGui::GetFontSize() * 0.9f;
	const float digitWidth = ImGui::CalcTextSize("0").x;  // i18n-ignore: width template

	// Each element starts with SameLine; pendingGap is the space owed after the previous one
	float pendingGap = 0.0f;
	const auto place = [&](float extra) {
		ImGui::SameLine(0.0f, pendingGap + extra);
		pendingGap = spacing;
	};
	// Thin divider between groups
	const auto divider = [&] {
		ImGui::SameLine(0.0f, groupGap * 0.5f);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetTextLineHeight();
		ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + h * 0.2f), ImVec2(p.x, p.y + h * 0.8f), ImGui::GetColorU32(ImGuiCol_Separator));
		ImGui::Dummy(ImVec2(1.0f, h));
		pendingGap = groupGap * 0.5f;
	};
	const auto label = [&](const char* text) {
		place(0.0f);
		ImGui::TextColored(palette.label, "%s", text);
	};
	// A value right-aligned in a slot of a fixed number of digits, so the bar doesn't change width
	const auto value = [&](const std::string& text, const ImVec4& color, int digits) {
		const float slot = digitWidth * static_cast<float>(digits);
		place(std::max(0.0f, slot - ImGui::CalcTextSize(text.c_str()).x));
		ImGui::TextColored(color, "%s", text.c_str());
	};
	const auto unit = [&](const char* text) {
		ImGui::SameLine(0.0f, spacing * 0.6f);
		ImGui::TextColored(palette.unit, "%s", text);
		pendingGap = spacing;
	};

	// Anchors the line so every element can start with SameLine
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight()));
	bool firstGroup = true;
	const auto beginGroup = [&] {
		if (!firstGroup)
			divider();
		firstGroup = false;
	};

	if (settings.ShowFPS) {
		const float shownFps = fg ? state.postFGSmoothFps : state.smoothFps;
		beginGroup();
		value(std::format("{:.0f}", shownFps), RateColor(shownFps, settings.TargetFPS, palette.value, settings.ColorCodeValues), 4);
		unit(fg ? T(TKEY("compact_fps_fg"), "FPS (FG)") : kUnitFps);

		beginGroup();
		value(std::format("{:.1f}", fg ? state.postFGSmoothFrameTimeMs : state.smoothFrameTimeMs), palette.value, 5);
		unit(kUnitMs);

		beginGroup();
		label(T(TKEY("compact_one_percent_low"), "1%"));
		value(FormatOrDash(shownLow, 0), RateColor(shownLow, settings.TargetFPS, palette.value, settings.ColorCodeValues), 4);
	}

	if (settings.ShowVRAM) {
		if (auto vram = QueryVRAM()) {
			beginGroup();
			label(T(TKEY("compact_vram"), "VRAM"));
			value(std::format("{:.1f}/{:.1f}", vram->usedGB, vram->budgetGB), palette.value, 9);
			unit(kUnitGB);
		}
	}

	if (settings.ShowDrawCalls) {
		beginGroup();
		label(T(TKEY("compact_draw_calls"), "Draws"));
		value(std::format("{:.0f}", globals::state->GetTotalSmoothedDrawCalls()), palette.value, 5);
	}

	for (const GraphSource& source : GetGraphSources(*this, true)) {
		beginGroup();
		place(0.0f);
		const float height = ImGui::GetTextLineHeight();
		GraphOptions options;
		options.line = palette.graphLine;
		options.fill = palette.graphFill;
		options.stutter = globals::menu->GetTheme().StatusPalette.Error;
		options.target = ImVec4(palette.unit.x, palette.unit.y, palette.unit.z, 0.35f);
		options.frame = ImVec4(0, 0, 0, 0);
		options.targetMs = 1000.0f / settings.TargetFPS;
		options.stutterMs = settings.HighlightStutters ? source.smoothMs * Settings::kStutterRatio : 0.0f;
		options.lineThickness = std::max(1.0f, Util::GetUIScale());
		DrawFrameTimeGraph(*source.history, ImVec2(ImGui::GetFontSize() * 6.0f, height), source.yMaxMs, options);
	}
}

void PerformanceOverlay::DrawAnalysisStyle()
{
	const StylePalette palette = GetPalette(PerfOverlayStyle::Analysis);
	const auto& status = globals::menu->GetTheme().StatusPalette;
	const bool fg = state.isFrameGenerationActive;
	const bool haveWindow = state.avgFps > 0.0f;

	const char* labelFrame = T(TKEY("analysis_frame"), "Frame ms");
	const char* labelFps = T(TKEY("analysis_fps"), "FPS");
	const char* labelLow = T(TKEY("analysis_one_percent_low"), "1% Low");
	const char* labelPostFG = T(TKEY("analysis_post_fg"), "Post-FG");
	const char* labelDrawCalls = T(TKEY("analysis_draw_calls"), "Draw Calls");
	const char* labelVRAM = T(TKEY("analysis_vram"), "VRAM");

	RowLayout layout;
	layout.gap = ImGui::GetFontSize() * 0.8f;
	layout.labelWidth = MaxTextWidth({ labelFrame, labelFps, labelLow, labelPostFG, labelDrawCalls, labelVRAM }) + layout.gap;
	layout.valueWidth = ImGui::CalcTextSize("00000.0").x;  // i18n-ignore: width template

	const auto stat = [&](float v, int decimals, const ImVec4& color) { return Cell{ haveWindow ? FormatOrDash(v, decimals) : "--", "", color }; };

	if (settings.ShowFPS) {
		// Column headings, right-aligned over their values
		const Cell header[] = {
			{ T(TKEY("analysis_now"), "Now"), "", palette.label },
			{ T(TKEY("analysis_avg"), "Avg"), "", palette.label },
			{ T(TKEY("analysis_min"), "Min"), "", palette.label },
			{ T(TKEY("analysis_max"), "Max"), "", palette.label },
		};
		DrawRow(layout, "", palette.label, header, palette.unit);

		const float avgMs = ToFps(state.avgFps);  // 1000 / x both ways: the frametime of the average frame rate
		const Cell frameCells[] = {
			{ std::format("{:.2f}", state.smoothFrameTimeMs), "", palette.value },
			stat(avgMs, 2, palette.value),
			stat(state.windowMinFrameTimeMs, 2, palette.value),
			stat(state.windowMaxFrameTimeMs, 2, settings.ColorCodeValues && state.windowMaxFrameTimeMs > state.smoothFrameTimeMs * Settings::kStutterRatio ? status.Error : palette.value),
		};
		DrawRow(layout, labelFrame, kFrameColor, frameCells, palette.unit);

		const auto rate = [&](float fps) { return RateColor(fps, settings.TargetFPS, palette.value, settings.ColorCodeValues); };
		const float minFps = ToFps(state.windowMaxFrameTimeMs);
		const float maxFps = ToFps(state.windowMinFrameTimeMs);
		const Cell fpsCells[] = {
			{ std::format("{:.1f}", state.smoothFps), "", rate(state.smoothFps) },
			stat(state.avgFps, 1, rate(state.avgFps)),
			stat(minFps, 1, rate(minFps)),
			stat(maxFps, 1, rate(maxFps)),
		};
		DrawRow(layout, labelFps, kFpsColor, fpsCells, palette.unit);

		const Cell lowCells[] = { stat(state.low1PctFps, 1, rate(state.low1PctFps)) };
		DrawRow(layout, labelLow, kLowColor, lowCells, palette.unit);

		if (fg) {
			const Cell fgCells[] = {
				{ std::format("{:.1f}", state.postFGSmoothFps), "", rate(state.postFGSmoothFps) },
				stat(state.postFGAvgFps, 1, palette.value),
				stat(ToFps(state.postFGWindowMaxFrameTimeMs), 1, palette.value),
				stat(ToFps(state.postFGWindowMinFrameTimeMs), 1, palette.value),
			};
			DrawRow(layout, labelPostFG, kPostFGColor, fgCells, palette.unit);
		}
	}

	if (settings.ShowDrawCalls) {
		const Cell drawCells[] = { { std::format("{:.0f}", globals::state->GetTotalSmoothedDrawCalls()), "", palette.value } };
		DrawRow(layout, labelDrawCalls, kDrawCallColor, drawCells, palette.unit);
	}

	const float contentWidth = RowWidth(layout, 4);

	if (settings.ShowVRAM) {
		if (auto vram = QueryVRAM()) {
			const float fraction = vram->usedGB / vram->budgetGB;
			const std::string text = std::format("{:.2f} / {:.2f} {}  ({:.0f}%)", vram->usedGB, vram->budgetGB, kUnitGB, fraction * 100.0f);
			ImGui::TextColored(kVRAMColor, "%s", labelVRAM);
			ImGui::SameLine(ImGui::GetCursorPosX() + contentWidth - ImGui::CalcTextSize(text.c_str()).x, 0.0f);
			ImGui::TextColored(palette.value, "%s", text.c_str());
			const ImVec4 barColor = !settings.ColorCodeValues ? kVRAMColor : fraction >= 0.95f ? status.Error :
			                                                             fraction >= 0.85f     ? status.Warning :
			                                                                                     kVRAMColor;
			DrawUsageBar(ImVec2(contentWidth, std::max(2.0f, ImGui::GetFontSize() * 0.2f)), fraction, barColor);
		}
	}

	for (const GraphSource& source : GetGraphSources(*this, false)) {
		ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.25f));
		if (fg)
			ImGui::TextColored(source.postFG ? kPostFGColor : kFrameColor, "%s", source.postFG ? T(TKEY("analysis_graph_post_fg"), "Post-FG frametime") : T(TKEY("analysis_graph_pre_fg"), "Pre-FG frametime"));
		const float targetMs = 1000.0f / settings.TargetFPS;
		GraphOptions options;
		options.line = palette.graphLine;
		options.fill = palette.graphFill;
		options.stutter = status.Error;
		options.target = ImVec4(status.Warning.x, status.Warning.y, status.Warning.z, 0.6f);
		options.frame = ImVec4(palette.unit.x, palette.unit.y, palette.unit.z, 0.5f);
		options.targetMs = targetMs;
		options.stutterMs = settings.HighlightStutters ? source.smoothMs * Settings::kStutterRatio : 0.0f;
		options.lineThickness = std::max(1.0f, 1.25f * Util::GetUIScale());
		// Room for the target line as well as the spikes
		const float yMax = std::max(source.yMaxMs, targetMs * 1.15f);
		DrawFrameTimeGraph(*source.history, ImVec2(contentWidth, ImGui::GetFontSize() * 3.5f), yMax, options);

		const std::string legend = I18n::GetSingleton()->Format(TKEY("analysis_graph_legend"),
			{ { "max", std::format("{:.1f}", yMax) }, { "target", std::format("{:.0f}", settings.TargetFPS) }, { "target_ms", std::format("{:.1f}", targetMs) } },
			"0-{max} ms  |  target {target} FPS ({target_ms} ms)");
		ImGui::TextColored(palette.unit, "%s", legend.c_str());
	}

	if (settings.ShowPassBreakdown && settings.ShowCSPasses) {
		ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.25f));
		ProfilingRenderer::RenderOverlayGraph();
	}
}

void PerformanceOverlay::DrawMinimalStyle()
{
	const StylePalette palette = GetPalette(PerfOverlayStyle::Minimal);
	const bool fg = state.isFrameGenerationActive;
	const float shownLow = fg ? state.postFGLow1PctFps : state.low1PctFps;
	const float shownFps = fg ? state.postFGSmoothFps : state.smoothFps;

	float blockWidth = 0.0f;
	if (settings.ShowFPS) {
		// The big number, right-aligned in a three-digit slot so it doesn't jump between 99 and 100
		ImGui::SetWindowFontScale(settings.TextSize * 2.4f);
		const std::string fpsText = std::format("{:.0f}", shownFps);
		const float slot = ImGui::CalcTextSize("000").x;  // i18n-ignore: width template
		const float width = ImGui::CalcTextSize(fpsText.c_str()).x;
		const float x0 = ImGui::GetCursorPosX();
		ImGui::SetCursorPosX(x0 + std::max(0.0f, slot - width));
		ImGui::TextColored(RateColor(shownFps, settings.TargetFPS, palette.value, settings.ColorCodeValues), "%s", fpsText.c_str());
		const float bigBottom = ImGui::GetItemRectMax().y;
		ImGui::SetWindowFontScale(settings.TextSize);

		// Unit beside the number, on its baseline
		ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.3f);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, bigBottom - ImGui::GetTextLineHeight() - ImGui::GetFontSize() * 0.25f));
		ImGui::TextColored(palette.unit, "%s", fg ? T(TKEY("minimal_fps_fg"), "FPS (FG)") : kUnitFps);
		blockWidth = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x - x0;

		const std::string detail = I18n::GetSingleton()->Format(TKEY("minimal_detail"),
			{ { "ms", std::format("{:.1f}", fg ? state.postFGSmoothFrameTimeMs : state.smoothFrameTimeMs) }, { "low", FormatOrDash(shownLow, 0) } },
			"{ms} ms  |  1% {low}");
		ImGui::TextColored(palette.unit, "%s", detail.c_str());
		blockWidth = std::max(blockWidth, ImGui::GetItemRectSize().x);
	}

	if (settings.ShowVRAM) {
		if (auto vram = QueryVRAM()) {
			const std::string text = std::format("{} {:.1f}/{:.1f} {}", T(TKEY("minimal_vram"), "VRAM"), vram->usedGB, vram->budgetGB, kUnitGB);
			ImGui::TextColored(palette.unit, "%s", text.c_str());
			blockWidth = std::max(blockWidth, ImGui::GetItemRectSize().x);
		}
	}

	if (settings.ShowDrawCalls) {
		const std::string text = std::format("{} {:.0f}", T(TKEY("minimal_draw_calls"), "Draws"), globals::state->GetTotalSmoothedDrawCalls());
		ImGui::TextColored(palette.unit, "%s", text.c_str());
		blockWidth = std::max(blockWidth, ImGui::GetItemRectSize().x);
	}

	for (const GraphSource& source : GetGraphSources(*this, true)) {
		GraphOptions options;
		options.line = palette.graphLine;
		options.fill = palette.graphFill;
		options.stutter = globals::menu->GetTheme().StatusPalette.Error;
		options.target = ImVec4(palette.unit.x, palette.unit.y, palette.unit.z, 0.35f);
		options.frame = ImVec4(0, 0, 0, 0);
		options.targetMs = 1000.0f / settings.TargetFPS;
		options.stutterMs = settings.HighlightStutters ? source.smoothMs * Settings::kStutterRatio : 0.0f;
		options.lineThickness = std::max(1.0f, Util::GetUIScale());
		DrawFrameTimeGraph(*source.history, ImVec2(std::max(blockWidth, ImGui::GetFontSize() * 6.0f), ImGui::GetFontSize() * 1.2f), source.yMaxMs, options);
	}
}

#undef I18N_KEY_PREFIX
