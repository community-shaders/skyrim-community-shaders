#include "Menu/StatusBarRenderer.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include "CSEditor/Browser/BrowserWidgets.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/HomePageRenderer.h"
#include "Menu/IssuesPageRenderer.h"
#include "Menu/MenuHeaderRenderer.h"
#include "Menu/MenuIcons.h"
#include "Menu/SettingsSections.h"
#include "Menu/SettingsTabRenderer.h"
#include "Menu/ThemeManager.h"
#include "SaveManager.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

namespace
{
	using Constants = ThemeManager::Constants;

	/** @brief Edge of the Settings / Profiling icon buttons. */
	float NavButtonSize()
	{
		return ImGui::GetFontSize() * Constants::STATUS_BAR_NAV_BUTTON_FONT_RATIO;
	}

	/** @brief Height of the bar's row: the tallest item in it, so every item can be centred on the same line. */
	float RowHeight()
	{
		return std::max(ImGui::GetFrameHeight(), NavButtonSize());
	}

	/** @brief Where the row's items are laid out: its top-left and height, plus the x the next item starts at. */
	struct Row
	{
		float x;
		float top;
		float height;

		/** @brief Puts the cursor where an item of the given height starts, centred on the row. */
		void Place(float itemHeight) const { ImGui::SetCursorScreenPos(ImVec2(x, top + (height - itemHeight) * 0.5f)); }
		/** @brief Puts the cursor where a line of text starts so its ink is centred on the row. */
		void PlaceText() const { ImGui::SetCursorScreenPos(ImVec2(x, Util::CenterTextTopY(top, height))); }
		/** @brief Continues after the item just submitted. */
		void Advance(float gap) { x = ImGui::GetItemRectMax().x + gap; }
	};

	/** @brief A clickable status part: a glyph and a label in one colour, both centred on the row. */
	bool Segment(Row& row, const char* id, Icons::GlyphRef icon, const char* label, const ImVec4& color, const char* tooltip)
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		const ImVec2 iconSize = Icons::CalcGlyphSize(icon);
		const float labelWidth = ImGui::CalcTextSize(label).x;
		const float gap = Util::LabeledButtonGap(icon, label);
		const float height = ImGui::GetFrameHeight();
		row.Place(height);
		ImGui::PushID(id);
		const bool clicked = ImGui::InvisibleButton("##segment", ImVec2(iconSize.x + gap + labelWidth + style.FramePadding.x * 2.0f, height));
		const ImVec2 min = ImGui::GetItemRectMin();
		auto* drawList = ImGui::GetWindowDrawList();
		Util::DrawAnimatedButtonHighlight(ImRect(min, ImGui::GetItemRectMax()), ImGui::GetItemID(), ImGui::IsItemHovered(), ImGui::IsItemActive(), false, drawList);
		const ImU32 col = ImGui::GetColorU32(color);
		float x = min.x + style.FramePadding.x;
		Icons::DrawCenteredGlyph(drawList, ImVec2(x, min.y), ImVec2(iconSize.x, height), icon, col);
		drawList->AddText(ImVec2(x + iconSize.x + gap, Util::CenterTextTopY(min.y, height)), col, label);
		ImGui::PopID();
		if (tooltip)
			Util::AddTooltip(tooltip);
		row.Advance(0.0f);
		return clicked;
	}

	/** @brief An unsaved-changes part: a dot and a label in the unsaved colour, then a link. @return True when the link is clicked. */
	bool UnsavedSegment(Row& row, const char* id, const char* label, const char* link, const char* tooltip)
	{
		const ImVec4 unsavedColor = Util::Colors::GetUnsaved();
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		row.Place(ImGui::GetTextLineHeight());
		Util::DrawInlineIndicatorDot(ImGui::GetColorU32(unsavedColor), true);
		row.Advance(spacing);
		row.PlaceText();
		ImGui::TextColored(unsavedColor, "%s", label);
		row.Advance(spacing);
		row.PlaceText();
		const bool clicked = BrowserUI::Link(id, link);
		if (tooltip)
			Util::AddTooltip(tooltip);
		row.Advance(0.0f);
		return clicked;
	}

	/**
	 * @brief Icon button of the bar's left group: eased hover / press / selected fill, glyph larger than the bar's text glyphs.
	 * @param caption Small text under the glyph, or null.
	 */
	bool NavButton(Row& row, const char* id, Icons::GlyphRef glyph, const char* tooltip, bool selected, const char* caption = nullptr)
	{
		const float size = NavButtonSize();
		row.Place(size);
		// The help button's helper, with a thin pad so the glyph and key caption fill the button
		const float pad = size * 0.06f;
		const bool clicked = MenuHeaderRenderer::GlyphIconButton(id, glyph, size - pad * 2.0f, tooltip, selected, caption, pad);
		row.Advance(0.0f);
		return clicked;
	}

	/** @brief A thin vertical line of partial height, in the theme's separator colour, centred on the row. */
	void Divider(Row& row)
	{
		const float gap = ImGui::GetStyle().ItemSpacing.x;
		const float height = ImGui::GetFontSize() * Constants::STATUS_BAR_DIVIDER_FONT_RATIO;
		const float x = std::floor(row.x + gap) + 0.5f;
		const float y = row.top + (row.height - height) * 0.5f;
		ImGui::GetWindowDrawList()->AddLine(ImVec2(x, y), ImVec2(x, y + height), ImGui::GetColorU32(ImGuiCol_Separator), 1.0f);
		row.x = x + 0.5f + gap;
	}

	/** @brief Settings and Profiling with dividers between them, and after them when `trailingDivider`. */
	void NavGroup(Row& row, bool trailingDivider = true)
	{
		// Divider adds the gap on both sides, so each divider sits midway between its neighbours
		const auto page = [&](std::string_view id, const char* widgetId, const char* glyph, const char* tooltip, const char* caption = nullptr) {
			if (NavButton(row, widgetId, Icons::TI(glyph), tooltip, FeatureListRenderer::IsPageOpen(id), caption))
				FeatureListRenderer::RequestPage(id);
		};
		page(MenuPageIds::kSettings, "##StatusSettings", MenuIcons::kSettings, T("menu.features.settings", "Settings"));
		Divider(row);
		// The overlay toggle key under the icon: the Performance Overlay is managed on this page. None when unbound.
		const auto& overlayToggleKey = globals::menu->GetSettings().OverlayToggleKey;
		const std::string overlayKey = overlayToggleKey.empty() ? std::string() : Util::Input::KeyIdToString(overlayToggleKey);
		page(MenuPageIds::kProfiling, "##StatusProfiling", MenuIcons::kProfiling,
			T("menu.status.profiling_tooltip", "Performance Metrics & Overlay"), overlayKey.c_str());
		if (trailingDivider)
			Divider(row);
	}
}

namespace StatusBarRenderer
{
	float GetHeight()
	{
		// The gap before the separator (left by the content above it), the separator, the gap above the row, then the row;
		// the window's bottom padding is the gap below it, and the gap above matches it
		const float gap = ImGui::GetStyle().ItemSpacing.y;
		return gap + Constants::SEPARATOR_THICKNESS + ImGui::GetStyle().WindowPadding.y + RowHeight();
	}

	float GetPageButtonsHeight()
	{
		const float gap = ImGui::GetStyle().ItemSpacing.y;
		return gap * 2.0f + Constants::SEPARATOR_THICKNESS + RowHeight();
	}

	void RenderPageButtons()
	{
		const float gap = ImGui::GetStyle().ItemSpacing.y;
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImGui::SeparatorEx(ImGuiSeparatorFlags_Horizontal, Constants::SEPARATOR_THICKNESS);
		ImGui::PushID("##PageButtons");
		Row row{ origin.x, origin.y + Constants::SEPARATOR_THICKNESS + gap, RowHeight() };
		NavGroup(row, false);
		ImGui::PopID();
	}

	void Render(const std::vector<MenuShortcuts::Shortcut>& shortcuts)
	{
		const float gap = ImGui::GetStyle().WindowPadding.y;
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImGui::SeparatorEx(ImGuiSeparatorFlags_Horizontal, Constants::SEPARATOR_THICKNESS);

		ImGui::PushID("##StatusBar");
		Row row{ origin.x, origin.y + Constants::SEPARATOR_THICKNESS + gap, RowHeight() };
		const float left = row.x;
		const float right = left + ImGui::GetContentRegionAvail().x;

		NavGroup(row);

		auto* i18n = I18n::GetSingleton();
		const float segmentGap = ImGui::GetStyle().ItemSpacing.x * Constants::STATUS_BAR_SEGMENT_GAP_SCALE;
		bool first = true;
		const auto nextSegment = [&]() {
			if (!first)
				row.x += segmentGap;
			first = false;
		};

		// Feature and compatibility issues come first, in the error colour; clicking opens Needs Attention on Home
		if (const auto issues = IssuesPageRenderer::GetIndicatorCount()) {
			nextSegment();
			const auto label = i18n->Format("menu.status.issues",
				{ { "count", std::to_string(issues) } }, "Issues: {count}");
			if (Segment(row, "##StatusIssues", Icons::TI(MenuIcons::kIssues), label.c_str(), Util::Colors::GetError(),
					T("menu.status.issues_tooltip", "Show the issues on Home")))
				HomePageRenderer::FocusNeedsAttention();
		}

		// Unsaved changes, with a Save link
		if (globals::state->HasUnsavedChanges()) {
			nextSegment();
			const auto tooltip = i18n->Format("menu.header.save_tooltip",
				{ { "shortcut", MenuShortcuts::GetHint(shortcuts, MenuShortcuts::Ids::kSave) } }, "Save settings ({shortcut})");
			if (UnsavedSegment(row, "##StatusSave", T("menu.status.unsaved", "Unsaved changes"), T("menu.status.save", "Save"), tooltip.c_str()))
				SaveManager::SaveAll();
		}

		if (SettingsTabRenderer::IsThemeDirty()) {
			nextSegment();
			if (UnsavedSegment(row, "##StatusTheme", T("menu.settings.theme_unsaved", "Unsaved theme changes"), T("menu.status.go_to_theme", "Go to Theme"), nullptr)) {
				globals::menu->GetSettings().LastSettingsSection = std::string(SettingsSectionIds::kTheme);
				globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kSettings));
			}
		}

		auto* shaderCache = globals::shaderCache;

		// Shader compile progress while it runs
		if (shaderCache->IsCompiling()) {
			nextSegment();
			const ImVec4 infoColor = Util::Colors::GetInfo();
			const float spacing = ImGui::GetStyle().ItemSpacing.x;
			row.Place(ImGui::GetTextLineHeight());
			ImGui::PushStyleColor(ImGuiCol_Text, infoColor);
			Icons::Text(Icons::TI(ICON_TI_LOADER_2));
			ImGui::PopStyleColor();
			row.Advance(spacing);
			row.PlaceText();
			ImGui::TextColored(infoColor, "%s",
				i18n->Format("menu.status.compiling",
						{ { "done", std::to_string(shaderCache->GetCompletedTasks()) }, { "total", std::to_string(shaderCache->GetTotalTasks()) } },
						"Compiling shaders {done}/{total}")
					.c_str());
			row.Advance(0.0f);
		}

		// Failed shaders; clicking shows or hides the in-game error message
		if (const auto failed = shaderCache->GetFailedTasks()) {
			nextSegment();
			const auto label = i18n->Format("menu.status.failed_shaders", { { "count", std::to_string(failed) } }, "Failed shaders: {count}");
			if (Segment(row, "##StatusFailed", Icons::TI(ICON_TI_CIRCLE_X), label.c_str(), Util::Colors::GetError(),
					T("menu.toggle_error_message_tooltip",
						"Hide or show the shader failure message. "
						"Your installation is broken and will likely see errors in game. "
						"Please double check you have updated all features and that your load order is correct. "
						"See CommunityShaders.log for details and check the Nexus Mods page or Discord server.")))
				shaderCache->ToggleErrorMessages();
		}

		// Nothing needs attention: say so, so the left side is never empty
		if (first) {
			nextSegment();
			row.Place(ImGui::GetTextLineHeight());
			Icons::Text(Icons::TI(MenuIcons::kSave));
			row.Advance(ImGui::GetStyle().ItemSpacing.x);
			row.PlaceText();
			ImGui::TextDisabled("%s", T("menu.status.all_saved", "All changes saved"));
			row.Advance(0.0f);
		}

		// GPU, runtime and swap chain on the right, in whatever room the left side leaves
		std::string info;
		const auto addPart = [&info](const std::string& part) {
			if (part.empty())
				return;
			if (!info.empty())
				info += "  ·  ";
			info += part;
		};
		addPart(globals::state->adapterDescription);
		addPart(std::format("{} {}", magic_enum::enum_name(REL::Module::GetRuntime()),
			Util::GetFormattedVersion(REL::Module::get().version())));
		addPart(MenuHeaderRenderer::GetSwapChainText());

		// The right edge mirrors the left: the window padding only
		const float helpWidth = HomePageRenderer::GetHelpButtonWidth();
		const float helpRight = right;
		const float available = helpRight - helpWidth - ImGui::GetStyle().ItemSpacing.x - (row.x + segmentGap);
		const float width = std::min(ImGui::CalcTextSize(info.c_str()).x, available);
		if (width >= ImGui::GetFontSize()) {
			row.x = helpRight - helpWidth - ImGui::GetStyle().ItemSpacing.x - width;
			row.PlaceText();
			BrowserUI::EllipsizedText(info.c_str(), width, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		}

		// Help sits at the right end
		row.x = helpRight - helpWidth;
		row.Place(ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y * 2.0f);
		HomePageRenderer::RenderHelpButton();

		ImGui::PopID();
	}
}
