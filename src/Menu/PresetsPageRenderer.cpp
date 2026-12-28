#include "PresetsPageRenderer.h"
#include "PCH.h"

#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/EditorWindow.h"
#include "Feature.h"
#include "Features/CSEditor.h"
#include "Features/Effects11/Editor/Effects11Editor.h"
#include "Fonts.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/IconLoader.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/MenuIcons.h"
#include "Menu/ThemeManager.h"
#include "Presets/PresetCompatibility.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "Util.h"
#include "Utils/Format.h"
#include "Utils/UI.h"

#include <algorithm>
#include <format>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <ranges>
#include <string>
#include <vector>

std::optional<UnifiedPresetCatalog::PresetType> PresetsPageRenderer::typeFilter;
std::string PresetsPageRenderer::searchBuffer;
std::string PresetsPageRenderer::selectedPackId;
bool PresetsPageRenderer::discovered = false;
std::string PresetsPageRenderer::lightboxPackId;
int PresetsPageRenderer::lightboxImageIndex = -1;
bool PresetsPageRenderer::lightboxSuppressClose = false;

namespace
{
	const char* BackendLabelE11(bool compact)
	{
		return compact ? "E11" : "Effects 11";
	}

	const char* BackendLabelCS(bool compact)
	{
		return compact ? "CS" : "CS Presets";
	}

	const char* BackendLabelBaseline(bool)
	{
		return T("menu.presets.filter_baseline", "Baseline");
	}

	float BadgeGap()
	{
		return ImGui::GetStyle().ItemInnerSpacing.x;
	}

	/** @brief Add a badge gap to width unless this is the first badge. */
	void AppendBadgeGap(float& width, bool& needGap)
	{
		if (needGap)
			width += BadgeGap();
		needGap = true;
	}

	/** @brief A backend label with its resting fill color, the fill's alpha at rest, and the text color drawn over it. */
	struct BackendBadge
	{
		const char* label;
		ImVec4 color;
		float restingAlpha;
		ImVec4 textColor;
	};

	/** @brief Calls visit with a BackendBadge for each backend present, in display order. */
	template <typename Visitor>
	void ForEachBackendBadge(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact, Visitor&& visit)
	{
		using C = ThemeManager::Constants;
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		if (hasE11)
			visit(BackendBadge{ BackendLabelE11(compact), palette.InfoColor, C::PRESET_BADGE_INFO_ALPHA, C::PRESET_BADGE_INFO_TEXT });
		if (hasCSPresets)
			visit(BackendBadge{ BackendLabelCS(compact), palette.Warning, C::PRESET_BADGE_ALPHA, C::PRESET_BADGE_WARNING_TEXT });
		if (hasBaseline)
			visit(BackendBadge{ BackendLabelBaseline(compact), palette.SuccessColor, C::PRESET_BADGE_ALPHA, C::PRESET_BADGE_SUCCESS_TEXT });
	}

	bool CanApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		return pack.valid && (pack.hasEffects11 || pack.hasCSPresets || pack.hasBaseline || pack.hasFormEdits);
	}

	void ApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		if (UnifiedPresetCatalog::GetSingleton().ApplyPack(pack.id))
			logger::info("[Presets] Applied pack '{}'", pack.id);
	}

	/// Conflicting settings listed under a warning before the rest are only counted.
	constexpr size_t kMaxListedConflicts = 5;

	/** @brief Lists the settings two packs set differently, so an author can find them. */
	void DrawConflictingSettings(const std::string& packId, const std::string& otherId)
	{
		const auto& settings = UnifiedPresetCatalog::GetSingleton().GetConflictingSettings(packId, otherId);
		ImGui::Indent();
		for (const auto& setting : settings | std::views::take(kMaxListedConflicts))
			Util::Text::WrappedSecondary("%s", setting.c_str());
		if (settings.size() > kMaxListedConflicts)
			Util::Text::WrappedSecondary("%s", I18n::GetSingleton()->Format("menu.presets.conflict_more",
																	   { { "count", std::to_string(settings.size() - kMaxListedConflicts) } }, "and {count} more")
												   .c_str());
		ImGui::Unindent();
	}

	/** @brief Lists the enabled packs this one shares scene settings or forms with, by which of the two wins. */
	void DrawConflicts(const UnifiedPresetCatalog& catalog, const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto conflicts = catalog.GetConflictingPacks(pack.id);
		for (const bool wins : { true, false }) {
			bool headingDrawn = false;
			for (const auto& id : conflicts) {
				const auto* other = catalog.FindPack(id);
				if (!other || catalog.WinsOver(pack.id, id) != wins)
					continue;
				if (!std::exchange(headingDrawn, true))
					Util::Text::WrappedWarning("%s", !wins                               ? T("menu.presets.conflict_overridden", "Overridden by:") :
													 catalog.IsScenePackEnabled(pack.id) ? T("menu.presets.conflict_overrides", "Overrides:") :
																						   T("menu.presets.conflict_would_override", "When applied, overrides:"));
				ImGui::BulletText("%s", other->name.c_str());
				DrawConflictingSettings(pack.id, id);
			}
		}
	}

	Util::ConfirmationPopup applyConfirmation;
	/// Pack awaiting applyConfirmation; looked up again on confirm since a rescan may replace it.
	std::string pendingApplyPackId;

	/** @brief Applies the pack, first asking for confirmation when its compatibility check found problems. */
	void RequestApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		if (!pack.compat.HasIssues()) {
			ApplyPack(pack);
			return;
		}
		std::string message;
		for (const auto* line : { &pack.compat.versionMessage, &pack.compat.featuresMessage }) {
			if (!line->empty())
				message += *line + "\n";
		}
		message += T("menu.presets.compat_apply_anyway", "Apply it anyway?");

		pendingApplyPackId = pack.id;
		applyConfirmation.title = T("menu.presets.compat_apply_title", "Compatibility warning");
		applyConfirmation.message = std::move(message);
		applyConfirmation.confirmLabel = T("menu.presets.apply", "Apply Preset");
		applyConfirmation.cancelLabel = T("ui.cancel", "Cancel");
		applyConfirmation.Request();
	}

	constexpr float kDuplicateModalWidthEm = 24.0f;
	constexpr const char* kDuplicatePopupId = "###DuplicatePack";
	Util::DeferredModal duplicateModal;
	std::string duplicateSourceId;
	std::string duplicateName;
	/// set on success, picked up by Render to select the copy
	std::string duplicatedPackId;
	bool duplicateFailed = false;

	void RequestDuplicatePack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		duplicateSourceId = pack.id;
		duplicateName = I18n::GetSingleton()->Format("menu.presets.duplicate_default_name", { { "name", pack.name } }, "{name} Copy");
		duplicateFailed = false;
		duplicateModal.Request();
	}

	void DrawDuplicateContents()
	{
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		if (ImGui::IsWindowAppearing())
			ImGui::SetKeyboardFocusHere();
		ImGui::SetNextItemWidth(-FLT_MIN);
		const bool entered = ImGui::InputText("##DuplicateName", &duplicateName, ImGuiInputTextFlags_EnterReturnsTrue);
		if ((ImGui::IsItemActive() || ImGui::IsItemDeactivated()) && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			globals::menu->ConsumeEscape();

		const auto newId = Util::FileHelpers::SanitizeFileName(duplicateName);
		const bool hidden = Util::PathHelpers::IsHiddenLibraryEntry(std::string_view(newId));
		const bool taken = !newId.empty() && !Util::PathHelpers::GetUnifiedPackPaths(newId).empty();
		if (taken)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_taken", "A preset with this name already exists."));
		else if (hidden)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_hidden", "Names starting with '_' or '.' are hidden from the Presets browser."));
		else if (duplicateFailed)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_failed", "The preset could not be copied. See the log."));

		const bool canDuplicate = !newId.empty() && !hidden && !taken;
		ImGui::BeginDisabled(!canDuplicate);
		const bool clicked = Util::Button(T("menu.presets.duplicate_confirm", "Duplicate"));
		ImGui::EndDisabled();
		if (canDuplicate && (clicked || entered)) {
			const auto newPackId = UnifiedPresetCatalog::GetSingleton().DuplicatePack(duplicateSourceId, duplicateName);
			duplicateFailed = newPackId.empty();
			if (!duplicateFailed) {
				duplicatedPackId = newPackId;
				ImGui::CloseCurrentPopup();
			}
		}
		ImGui::SameLine();
		if (Util::Button(T("ui.cancel", "Cancel")))
			ImGui::CloseCurrentPopup();
	}

	/** @brief How an image of another aspect ratio fills its box without stretching. */
	enum class ImageFit
	{
		Contain,  ///< Whole image shown, centred; the leftover box area is left empty
		Cover     ///< Box filled; the overflowing image edges are cropped
	};

	/** @brief Width over height of a 2D texture view, or 1 when it cannot be read. */
	float TextureAspect(ID3D11ShaderResourceView* view)
	{
		winrt::com_ptr<ID3D11Resource> resource;
		view->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		if (!texture)
			return 1.0f;
		D3D11_TEXTURE2D_DESC desc;
		texture->GetDesc(&desc);
		return desc.Height ? static_cast<float>(desc.Width) / static_cast<float>(desc.Height) : 1.0f;
	}

	/** @brief Draws an image in a rounded box at its own aspect ratio, never stretched. */
	void DrawRoundedImage(ImDrawList* dl, ImTextureID texture, const ImVec2& p0, const ImVec2& p1, float rounding, ImageFit fit = ImageFit::Contain, ImU32 tint = ImGui::GetColorU32(IM_COL32_WHITE))
	{
		const float imageAspect = TextureAspect(reinterpret_cast<ID3D11ShaderResourceView*>(texture));
		const float boxW = p1.x - p0.x;
		const float boxH = p1.y - p0.y;
		const float boxAspect = boxW / boxH;
		const bool imageWiderThanBox = imageAspect > boxAspect;
		ImVec2 min = p0, max = p1, uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
		if (fit == ImageFit::Contain) {
			if (imageWiderThanBox) {
				const float inset = (boxH - boxW / imageAspect) * 0.5f;
				min.y += inset;
				max.y -= inset;
			} else {
				const float inset = (boxW - boxH * imageAspect) * 0.5f;
				min.x += inset;
				max.x -= inset;
			}
		} else if (imageWiderThanBox) {
			const float crop = (1.0f - boxAspect / imageAspect) * 0.5f;
			uv0.x = crop;
			uv1.x = 1.0f - crop;
		} else {
			const float crop = (1.0f - imageAspect / boxAspect) * 0.5f;
			uv0.y = crop;
			uv1.y = 1.0f - crop;
		}
		dl->AddImageRounded(texture, min, max, uv0, uv1, tint, rounding);
	}

	/// The UI chip lists the menu themes instead of the packs; the theme picked in that list.
	bool g_showThemes = false;
	std::string g_selectedTheme;

	/** @brief The tint of a theme's CS logo: its optional top-level LogoColor ([r, g, b], 0-1), else its accent (header colour). */
	ImVec4 ThemeAccent(const ThemeManager::ThemeInfo& info)
	{
		const auto logoColor = info.themeData.find("LogoColor");
		const bool hasLogoColor = logoColor != info.themeData.end() && logoColor->is_array() && logoColor->size() >= 3 &&
		                          std::all_of(logoColor->begin(), logoColor->begin() + 3, [](const json& c) { return c.is_number(); });
		if (hasLogoColor) {
			const auto channel = [&](size_t i) { return std::clamp((*logoColor)[i].get<float>(), 0.0f, 1.0f); };
			return ImVec4(channel(0), channel(1), channel(2), 1.0f);
		}
		std::array<ImVec4, ImGuiCol_COUNT> palette{};
		Menu::PaletteFromJson(info.themeData.contains("Theme") ? info.themeData["Theme"] : info.themeData, palette);
		ImVec4 accent = palette[ImGuiCol_Header];
		accent.w = 1.0f;
		return accent;
	}

	/** @brief The monochrome CS logo in the theme's accent, in a square: the theme's icon, marking it as one CS ships. */
	void DrawThemeLogo(const ThemeManager::ThemeInfo& info, float size)
	{
		ImGui::Dummy(ImVec2(size, size));
		const auto& logo = Util::IconLoader::GetIcons().logoMonochrome;
		// The logo is stored large; the mip nearest the drawn size keeps small list icons from aliasing
		if (logo.texture)
			DrawRoundedImage(ImGui::GetWindowDrawList(), reinterpret_cast<ImTextureID>(Util::IconLoader::ViewForSize(logo.texture, ImVec2(size, size))),
				ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), 0.0f, ImageFit::Contain, ImGui::GetColorU32(ThemeAccent(info)));
	}

	/** @brief Circular translucent arrow button centered on center; returns true when clicked. */
	bool DrawCarouselArrow(const char* id, Icons::GlyphRef icon, const ImVec2& center, float diameter)
	{
		ImGui::SetCursorScreenPos(ImVec2(center.x - diameter * 0.5f, center.y - diameter * 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, diameter * 0.5f);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_Button, ThemeManager::Constants::PRESET_VIEWER_ARROW_COLOR);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemeManager::Constants::PRESET_VIEWER_ARROW_HOVER_COLOR);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ThemeManager::Constants::PRESET_VIEWER_ARROW_ACTIVE_COLOR);

		// Rounded to a circle by the pushed FrameRounding
		const bool clicked = Util::Button(id, ImVec2(diameter, diameter));
		Icons::DrawCenteredGlyph(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectSize(), icon, ImGui::GetColorU32(ImGuiCol_Text));

		ImGui::PopStyleColor(3);
		ImGui::PopStyleVar(4);
		return clicked;
	}

	/** @brief Baseline layer note, the features the pack sets, and its disable-at-boot list. */
	void DrawBaselineDetails(const UnifiedPresetCatalog::PackInfo& pack)
	{
		ImGui::Spacing();
		ImGui::TextDisabled("%s", T("menu.presets.baseline_layer_note",
									  "Baseline settings are feature defaults applied beneath the Scene Manager, independent of the active pack. "
									  "They win over saved settings until you change a value yourself."));
		if (!pack.baselineFeatures.empty()) {
			ImGui::SeparatorText(T("menu.presets.baseline_features", "Baseline feature settings"));
			for (const auto& featureName : pack.baselineFeatures) {
				auto* feature = Feature::FindFeatureByShortName(featureName);
				if (feature)
					ImGui::BulletText("%s", feature->GetDisplayName().c_str());
				else
					ImGui::BulletText("%s %s", featureName.c_str(), T("menu.presets.baseline_feature_unavailable", "(not available)"));
			}
		}
		if (!pack.disableAtBoot.empty()) {
			ImGui::Spacing();
			ImGui::SeparatorText(T("menu.presets.baseline_boot", "Disable at boot"));
			ImGui::TextDisabled("%s", T("menu.presets.baseline_boot_note",
										  "Applied when this Baseline pack is enabled. A game restart is still required for load/unload."));
			std::vector<std::pair<std::string, bool>> bootEntries(pack.disableAtBoot.begin(), pack.disableAtBoot.end());
			std::ranges::sort(bootEntries, {}, &std::pair<std::string, bool>::first);
			for (const auto& [featureName, disabled] : bootEntries) {
				std::string label = featureName;
				for (auto* feature : Feature::GetFeatureList()) {
					if (feature && feature->GetShortName() == featureName) {
						label = feature->GetDisplayName();
						break;
					}
				}
				ImGui::BulletText("%s: %s", label.c_str(),
					disabled ? T("menu.features.disabled", "Disabled") : T("menu.features.enabled", "Enabled"));
			}
		}
	}

	/// Floor for a list row's name width, in font sizes, so badges cannot squeeze it to nothing.
	constexpr float kMinRowNameFontSizes = 5.0f;
	/// Narrowest the detail title column may get, in font sizes, before the badges move beneath it.
	constexpr float kMinTitleColumnFontSizes = 14.0f;

	/** @brief Width of a default ImGui::Button with this label. */
	float MeasureButtonWidth(const char* label)
	{
		return ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
	}

	/** @brief The page's primary Apply button, in the info colour as a pill. */
	bool ApplyButton(const char* label, bool enabled)
	{
		const ImVec4& info = globals::menu->GetTheme().StatusPalette.InfoColor;
		const float lift = ThemeManager::Constants::PRESET_BUTTON_HOVER_LIFT;
		const ImVec4 infoHovered(std::min(1.0f, info.x + lift), std::min(1.0f, info.y + lift), std::min(1.0f, info.z + lift), 1.0f);
		ImGui::BeginDisabled(!enabled);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ThemeManager::Constants::PILL_ROUNDING);
		ImGui::PushStyleColor(ImGuiCol_Button, info);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, infoHovered);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, info);
		ImGui::PushStyleColor(ImGuiCol_Text, ThemeManager::Constants::PRESET_APPLY_TEXT_COLOR);
		const bool clicked = Util::ButtonWithFlash(label);
		ImGui::PopStyleColor(4);
		ImGui::PopStyleVar();
		ImGui::EndDisabled();
		return clicked;
	}

	/** @brief Borderless folder icon after the Apply button, wrapping to a new row when the pane is narrow. */
	bool FolderButton(const char* id, const char* tooltip)
	{
		BrowserUI::SameLineIfFits(Util::IconButtonSize());
		return Util::IconButton(id, Icons::TI(MenuIcons::kFolder), tooltip);
	}

	/** @brief Apply, open-folder, duplicate, remove-baseline and disable buttons, then a line saying how the pack is active. */
	void DrawPackActions(UnifiedPresetCatalog& catalog, const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto& theme = globals::menu->GetTheme();
		const bool packActive = catalog.IsScenePackEnabled(pack.id);
		const bool baselineEnabled = catalog.IsBaselineEnabled(pack.id);

		// Each button after the first wraps to a new row when the pane is too narrow to hold it.
		if (ApplyButton(T("menu.presets.apply", "Apply Preset"), CanApplyPack(pack)))
			RequestApplyPack(pack);
		if (FolderButton("##OpenPack", T("menu.presets.open_pack", "Open Preset Folder")))
			catalog.OpenPackFolder(pack.id);
		if (pack.source == UnifiedPresetCatalog::SourceKind::UnifiedPack && pack.valid) {
			BrowserUI::SameLineIfFits(Util::IconButtonSize());
			if (Util::IconButton("##DuplicatePack", Icons::TI(ICON_TI_COPY), T("menu.presets.duplicate", "Duplicate Preset")))
				RequestDuplicatePack(pack);
		}

		if (baselineEnabled) {
			const char* removeLabel = T("menu.presets.remove_baseline", "Remove Baseline");
			BrowserUI::SameLineIfFits(MeasureButtonWidth(removeLabel));
			if (Util::Button(removeLabel))
				catalog.RemoveBaseline(pack.id);
			Util::AddTooltip(T("menu.presets.remove_baseline_tooltip",
				"Stops applying this pack's baseline settings. Its features go back to what defaults and your other Baseline packs set; your own edits are kept."));
		}

		if (packActive) {
			const char* disableLabel = T("menu.presets.disable", "Disable Preset");
			BrowserUI::SameLineIfFits(MeasureButtonWidth(disableLabel));
			if (Util::Button(disableLabel))
				catalog.DisablePack(pack.id);
			Util::AddTooltip(T("menu.presets.disable_stacked_tooltip",
				"Turns this preset off. Its scene settings and form edits are removed, leaving your own and those of the other enabled presets, its Baseline settings are removed, and an Effects 11 preset switches to Vanilla."));
		}

		if (packActive || baselineEnabled) {
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.SuccessColor);
			ImGui::TextWrapped("%s", packActive ? T("menu.presets.active_pack", "This pack is currently active.") :
												  T("menu.presets.baseline_enabled", "This pack's baseline settings are enabled."));
			ImGui::PopStyleColor();
		}
	}
}

float PresetsPageRenderer::MeasureBackendBadgesWidth(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	float width = 0.0f;
	bool needGap = false;
	ForEachBackendBadge(hasE11, hasCSPresets, hasBaseline, compact, [&](const BackendBadge& badge) {
		AppendBadgeGap(width, needGap);
		width += ImGui::CalcTextSize(badge.label).x + style.FramePadding.x * 2.0f;
	});
	return width;
}

void PresetsPageRenderer::DrawBackendBadges(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact)
{
	const float gap = BadgeGap();

	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ThemeManager::Constants::PILL_ROUNDING);
	ImGui::BeginGroup();
	bool needGap = false;
	ForEachBackendBadge(hasE11, hasCSPresets, hasBaseline, compact, [&](const BackendBadge& badge) {
		if (needGap)
			ImGui::SameLine(0.0f, gap);
		needGap = true;
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(badge.color.x, badge.color.y, badge.color.z, badge.restingAlpha));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, badge.color);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, badge.color);
		ImGui::PushStyleColor(ImGuiCol_Text, badge.textColor);
		ImGui::SmallButton(badge.label);
		ImGui::PopStyleColor(4);
	});
	ImGui::EndGroup();
	ImGui::PopStyleVar();
}

void PresetsPageRenderer::RenderToolbar()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const float scale = Util::GetUIScale();

	Util::SearchField("##PresetSearch", searchBuffer,
		T("menu.presets.search", "Search presets..."), ThemeManager::Constants::PRESET_SEARCH_WIDTH * scale, true);

	ImGui::SameLine();
	using PresetType = UnifiedPresetCatalog::PresetType;
	const auto typeChip = [](const char* label, std::optional<PresetType> type) {
		ImGui::PushID(type ? static_cast<int>(*type) : -1);
		if (BrowserUI::FilterChip("##type", { label }, !g_showThemes && typeFilter == type)) {
			typeFilter = type;
			g_showThemes = false;
		}
		ImGui::PopID();
	};
	typeChip(T("menu.presets.filter_all", "All"), std::nullopt);
	ImGui::SameLine();
	typeChip(T("menu.presets.filter_e11", "E11"), PresetType::E11);
	ImGui::SameLine();
	typeChip(T("menu.presets.filter_cs", "CS"), PresetType::CS);
	ImGui::SameLine();
	typeChip(T("menu.presets.filter_baseline", "Baseline"), PresetType::Baseline);
	ImGui::SameLine();
	// The menu's UI themes: listed only while this chip is on, so they stay out of the way of the presets
	if (BrowserUI::FilterChip("##ui", { T("menu.presets.filter_ui", "UI") }, g_showThemes))
		g_showThemes = !g_showThemes;
	Util::AddTooltip(T("menu.presets.filter_ui_tooltip", "Menu themes: colours, fonts and the look of this window."));

	// A small divider keeps these maintenance actions from reading as more filter chips.
	Util::ToolbarDivider();

	if (Util::IconButton("##PresetsRefresh", Icons::TI(ICON_TI_REFRESH), T("menu.presets.refresh_tooltip", "Rescan unified packs and Effects 11 library presets."))) {
		catalog.Discover();
		discovered = true;
	}
	ImGui::SameLine();
	if (Util::IconButton("##PresetsOpenFolder", Icons::TI(ICON_TI_FOLDER_OPEN), T("menu.presets.open_folder_tooltip", "Open the unified Presets library folder in Explorer.")))
		catalog.OpenPresetsFolder();

	DrawOpenCSEditorButton("##PresetsOpenCSEditor");
}

void PresetsPageRenderer::DrawOpenCSEditorButton(const char* id)
{
	const char* title = T("menu.presets.open_cs_editor", "CS Editor");
	const Icons::GlyphRef brush = Icons::TI(MenuIcons::kCSEditor);
	BrowserUI::RightAlign(Util::MeasureLabeledButton(brush, title));
	if (Util::LabeledButton(id, brush, title))
		CSEditor::OpenEditorWindow();
	Util::AddTooltip(T("menu.presets.open_cs_editor_tooltip", "Open the CS Editor for weather, lighting, and scene editing."));
}

void PresetsPageRenderer::RenderLoadOrder()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& ids = catalog.GetLoadOrder();
	if (ids.size() < 2)
		return;

	{
		MenuFonts::FontRoleGuard heading(Menu::FontRole::Subheading);
		ImGui::TextUnformatted(T("menu.presets.load_order", "Load Order"));
	}
	Util::AddTooltip(T("menu.presets.load_order_tooltip",
		"Enabled presets, highest priority first. A preset wins any setting or form edit it shares with the presets below it. A location or weather setting still wins over a broader one, whichever preset it is from, and your own edits win over all of them."));
	ImGui::Separator();

	// Highest priority first, like a datapack list. Moves apply after the loop so the list is not edited mid-draw.
	std::string moveId;
	bool moveRaise = false;
	for (size_t row = 0; row < ids.size(); ++row) {
		const auto& id = ids[ids.size() - 1 - row];
		ImGui::PushID(id.c_str());

		{
			const Util::DisableGuard disable(row == 0);
			if (Util::IconButton("##up", Icons::TI(ICON_TI_CHEVRON_UP), T("menu.presets.move_up", "Raise priority"))) {
				moveId = id;
				moveRaise = true;
			}
		}
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		{
			const Util::DisableGuard disable(row + 1 == ids.size());
			if (Util::IconButton("##down", Icons::TI(ICON_TI_CHEVRON_DOWN), T("menu.presets.move_down", "Lower priority"))) {
				moveId = id;
				moveRaise = false;
			}
		}

		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		const auto* pack = catalog.FindPack(id);
		const std::string label = std::format("{}. {}", row + 1, pack && !pack->name.empty() ? pack->name : id);
		if (Util::Selectable(label.c_str(), selectedPackId == id)) {
			selectedPackId = id;
			ResetLightbox();
		}

		ImGui::PopID();
	}
	if (!moveId.empty())
		catalog.MovePack(moveId, moveRaise);

	ImGui::Spacing();
	ImGui::Separator();
}

void PresetsPageRenderer::RenderList(float width)
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& theme = globals::menu->GetTheme();
	const float scale = Util::GetUIScale();

	const auto indices = catalog.Query(typeFilter, searchBuffer);

	ImGui::BeginChild("##PresetList", ImVec2(width, 0), true);
	RenderLoadOrder();
	{
		MenuFonts::FontRoleGuard heading(Menu::FontRole::Subheading);
		ImGui::TextUnformatted(T("menu.presets.installed", "Installed"));
	}
	ImGui::Separator();

	if (indices.empty()) {
		ImGui::TextDisabled("%s", T("menu.presets.empty", "No presets found. Drop packs into the Presets folder, install Effects 11 presets, or export from Scene Manager."));
	}

	const float rowPad = ThemeManager::Constants::PRESET_ROW_PADDING * scale;
	const float logoSize = ThemeManager::Constants::PRESET_ROW_LOGO_SIZE * scale;
	const float rowGap = ImGui::GetStyle().ItemSpacing.y;
	const float rowInset = ThemeManager::Constants::PRESET_ROW_INSET * scale;
	const float statusGap = ThemeManager::Constants::PRESET_ROW_STATUS_GAP * scale;

	for (size_t idx : indices) {
		const auto& packId = catalog.GetPacks()[idx].id;
		auto* packPtr = catalog.FindPack(packId);
		if (!packPtr)
			continue;
		auto& pack = *packPtr;
		const bool selected = selectedPackId == pack.id;
		const bool isActive = catalog.IsScenePackEnabled(pack.id) || catalog.IsBaselineEnabled(pack.id);
		const auto& compat = pack.compat;
		const int warnLines = (compat.versionGap != PresetCompatibility::VersionGap::None ? 1 : 0) +
		                      (!compat.featuresMessage.empty() ? 1 : 0) +
		                      (!compat.pluginsMessage.empty() ? 1 : 0);
		const float textLines = 2.0f + static_cast<float>(warnLines);
		const float textBlockH = ImGui::GetTextLineHeightWithSpacing() * textLines;
		const float rowHeight = std::max(logoSize, textBlockH) + rowPad * 2.0f;

		ImGui::PushID(pack.id.c_str());

		const ImVec2 rowOrigin = ImGui::GetCursorScreenPos();
		const float textWidth = ImGui::GetContentRegionAvail().x - logoSize - rowInset * 3.0f;
		const bool clicked = Util::Selectable("##row", selected, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, rowHeight));
		if (clicked) {
			selectedPackId = pack.id;
			ResetLightbox();
			if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && CanApplyPack(pack))
				RequestApplyPack(pack);
		}

		// Draw contents inside the selectable bounds, then park the cursor past the row so the
		// next selectable cannot overlap this highlight.
		catalog.EnsureArtwork(pack);
		{
			// Centred in the row: a tall text block (warnings) would otherwise leave the logo hugging the top.
			ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + rowInset, rowOrigin.y + (rowHeight - logoSize) * 0.5f));
			ImGui::Dummy(ImVec2(logoSize, logoSize));
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const ImVec2 p0 = ImGui::GetItemRectMin();
			const ImVec2 p1 = ImGui::GetItemRectMax();
			const float rounding = ImGui::GetStyle().FrameRounding;
			dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ThemeManager::Constants::PRESET_LOGO_PLACEHOLDER_COLOR), rounding);
			if (pack.logoSRV)
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(pack.logoSRV.get()), p0, p1, rounding);
		}

		ImGui::SameLine(0.0f, rowInset);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, rowOrigin.y + rowPad));
		ImGui::BeginGroup();
		{
			MenuFonts::FontRoleGuard body(Menu::FontRole::Body);
			const char* activeLabel = T("menu.presets.active", "Active");
			const char* invalidLabel = T("menu.presets.invalid", "Invalid");

			// The name gives way to the badges and status, ellipsised so they stay on screen.
			float trailingWidth = rowInset + MeasureBackendBadgesWidth(pack.IsE11(), pack.IsCS(), pack.IsBaseline(), true);
			if (isActive)
				trailingWidth += statusGap + ImGui::CalcTextSize(activeLabel).x;
			if (!pack.valid)
				trailingWidth += statusGap + ImGui::CalcTextSize(invalidLabel).x;
			BrowserUI::EllipsizedText(pack.name.c_str(), std::max(textWidth - trailingWidth, ImGui::GetFontSize() * kMinRowNameFontSizes),
				ImGui::GetStyleColorVec4(ImGuiCol_Text));

			ImGui::SameLine(0.0f, rowInset);
			DrawBackendBadges(pack.IsE11(), pack.IsCS(), pack.IsBaseline(), true);
			if (isActive) {
				ImGui::SameLine(0.0f, statusGap);
				ImGui::TextColored(theme.StatusPalette.SuccessColor, "%s", activeLabel);
			}
			if (!pack.valid) {
				ImGui::SameLine(0.0f, statusGap);
				ImGui::TextColored(theme.StatusPalette.Error, "%s", invalidLabel);
			}
		}
		{
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			std::string meta;
			if (!pack.author.empty() && !pack.version.empty())
				meta = std::format("{} · v{}", pack.author, pack.version);
			else if (!pack.author.empty())
				meta = pack.author;
			else if (!pack.version.empty())
				meta = std::format("v{}", pack.version);
			else if (pack.source == UnifiedPresetCatalog::SourceKind::Effects11Orphan)
				meta = T("menu.presets.source_e11", "Effects 11 library");
			else if (pack.IsE11())
				meta = T("menu.presets.source_enb", "ENB / Effects 11");
			else if (pack.IsCS())
				meta = T("menu.presets.source_cs", "CS Presets");
			else if (pack.IsBaseline())
				meta = T("menu.presets.source_baseline", "Baseline feature settings");
			if (!meta.empty())
				BrowserUI::EllipsizedText(meta.c_str(), textWidth, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			PresetCompatibility::DrawWarnings(compat, true);
		}
		ImGui::EndGroup();

		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x, rowOrigin.y + rowHeight + rowGap));
		ImGui::Dummy(ImVec2(0, 0));

		ImGui::PopID();
	}

	ImGui::EndChild();
}

void PresetsPageRenderer::RenderDetail()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& theme = globals::menu->GetTheme();
	const ImGuiStyle& style = ImGui::GetStyle();

	ImGui::BeginChild("##PresetDetail", ImVec2(0, 0), true);

	auto* pack = catalog.FindPack(selectedPackId);
	if (!pack) {
		ImGui::TextDisabled("%s", T("menu.presets.select_prompt", "Select a preset from the list to view details."));
		ImGui::EndChild();
		return;
	}

	catalog.EnsureArtwork(*pack);

	if (lightboxPackId != pack->id) {
		ResetLightbox();
		lightboxPackId = pack->id;
	}
	if (lightboxImageIndex >= static_cast<int>(pack->screenshotSRVs.size())) {
		lightboxImageIndex = -1;
		lightboxSuppressClose = false;
	}

	const float badgesWidth = MeasureBackendBadgesWidth(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
	const float posterH = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_POSTER_HEIGHT_FRAMES;
	// The poster box takes the cover's aspect (within limits) so the image fills it; no cover keeps the portrait default.
	float posterAspect = ThemeManager::Constants::PRESET_POSTER_ASPECT;
	if (pack->coverSRV)
		posterAspect = std::clamp(TextureAspect(pack->coverSRV.get()),
			ThemeManager::Constants::PRESET_POSTER_MIN_ASPECT, ThemeManager::Constants::PRESET_POSTER_MAX_ASPECT);
	const float posterW = posterH * posterAspect;

	// A narrow pane would leave the title no room beside the badges, so they drop beneath it instead.
	const bool badgesBesideTitle = ImGui::GetContentRegionAvail().x - posterW - badgesWidth - style.ItemSpacing.x * 2.0f >=
	                               ImGui::GetFontSize() * kMinTitleColumnFontSizes;

	// Poster | title+author | badges in one table so pills share a baseline and spacing is style-driven.
	if (ImGui::BeginTable("##PresetDetailHeader", badgesBesideTitle ? 3 : 2,
			ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX)) {
		ImGui::TableSetupColumn("poster", ImGuiTableColumnFlags_WidthFixed, posterW);  // i18n-ignore: layout column, header row is not drawn
		ImGui::TableSetupColumn("title", ImGuiTableColumnFlags_WidthStretch);          // i18n-ignore: layout column, header row is not drawn
		if (badgesBesideTitle)
			ImGui::TableSetupColumn("badges", ImGuiTableColumnFlags_WidthFixed, badgesWidth);  // i18n-ignore: layout column, header row is not drawn

		ImGui::TableNextRow(ImGuiTableRowFlags_None, posterH);
		ImGui::TableSetColumnIndex(0);
		{
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			ImGui::Dummy(ImVec2(posterW, posterH));
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const ImVec2 p1(origin.x + posterW, origin.y + posterH);
			const float rounding = style.FrameRounding;
			// Deliberately the pack's own cover art only - never a screenshot, so this stays a
			// stable "poster" instead of jumping to whatever the filmstrip/hero viewer is showing.
			dl->AddRectFilled(origin, p1,
				ImGui::GetColorU32(ThemeManager::Constants::PRESET_POSTER_PLACEHOLDER_COLOR), rounding);
			if (ID3D11ShaderResourceView* poster = pack->coverSRV.get())
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(poster), origin, p1, rounding);
		}

		// Top-aligned rather than centred in the poster's full height: the actions below now live
		// here too, so this column fills most of the row instead of floating in its middle.
		const float titleTopPad = ThemeManager::Constants::PRESET_TITLE_TOP_PAD * Util::GetUIScale();

		ImGui::TableSetColumnIndex(1);
		{
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + titleTopPad);
			ImGui::BeginGroup();
			{
				const auto stage = PresetCompatibility::ReleaseStageFromVersion(pack->version);

				MenuFonts::FontRoleGuard title(Menu::FontRole::Heading);
				ImGui::SetWindowFontScale(ThemeManager::Constants::PRESET_TITLE_FONT_SCALE);
				ImGui::TextWrapped("%s", pack->name.c_str());
				if (stage != Feature::ReleaseStage::Release) {
					BrowserUI::SameLineIfFits(FeatureListRenderer::MeasureStageBadge(stage));
					FeatureListRenderer::DrawStageBadge(stage, ImGui::GetTextLineHeight());
				}
				ImGui::SetWindowFontScale(1.0f);
			}
			{
				MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
				std::string metaLine;
				if (!pack->author.empty())
					metaLine += pack->author;
				if (!pack->version.empty()) {
					if (!metaLine.empty())
						metaLine += "  ·  ";
					metaLine += "v" + pack->version;
				}
				if (!metaLine.empty())
					Util::Text::Secondary("%s", metaLine.c_str());
				if (!pack->nexusUrl.empty()) {
					ImGui::SameLine(0.0f, style.ItemSpacing.x);
					if (Util::LabeledButton("##NexusLink", Icons::TI(ICON_TI_EXTERNAL_LINK)))
						Util::FileHelpers::OpenWithShell(pack->nexusUrl);
					Util::AddTooltip(T("menu.presets.nexus_link_tooltip", "Open this preset's Nexus Mods page."));
				}
				PresetCompatibility::DrawWarnings(pack->compat, false);
				if (!catalog.IsConflictScanDone()) {
					if (pack->valid)
						Util::Text::WrappedSecondary("%s", T("menu.presets.conflict_checking", "Checking for conflicts..."));
				} else {
					DrawConflicts(catalog, *pack);
				}
			}

			if (!badgesBesideTitle && badgesWidth > 0.0f) {
				ImGui::Spacing();
				DrawBackendBadges(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
			}

			ImGui::Spacing();

			DrawPackActions(catalog, *pack);

			ImGui::EndGroup();
		}

		if (badgesBesideTitle && badgesWidth > 0.0f) {
			ImGui::TableSetColumnIndex(2);
			// Aligned to the title line rather than centred in the whole poster height, now that
			// the title column reads top-down (title, author, actions) instead of floating in the middle.
			const float titleLineH = ImGui::GetTextLineHeight() * ThemeManager::Constants::PRESET_TITLE_FONT_SCALE;
			const float badgeH = ImGui::GetFrameHeight();
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + titleTopPad + std::max(0.0f, (titleLineH - badgeH) * 0.5f));
			DrawBackendBadges(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
		}

		ImGui::EndTable();
	}

	ImGui::Spacing();

	if (!pack->description.empty()) {
		MenuFonts::FontRoleGuard body(Menu::FontRole::Body);
		ImGui::TextWrapped("%s", pack->description.c_str());
	} else {
		ImGui::TextDisabled("%s", T("menu.presets.no_description", "No description provided."));
	}

	if (pack->hasCSPresets) {
		ImGui::Spacing();
		ImGui::TextDisabled("%s", pack->IsPipelineNeutral() ?
									  T("menu.presets.cs_stack_order_note",
										  "Applying adds this pack's CS Presets to the scene layer alongside the active preset, at the top of the load order.") :
									  T("menu.presets.cs_layer_note",
										  "Applying makes this pack's CS Presets the active scene layer, replacing the previous pack's."));
	}

	if (pack->hasBaseline)
		DrawBaselineDetails(*pack);

	if (!pack->valid && !pack->invalidReason.empty()) {
		ImGui::Spacing();
		ImGui::TextColored(theme.StatusPalette.Error, "%s", pack->invalidReason.c_str());
	}

	if (!pack->screenshotSRVs.empty()) {
		ImGui::Spacing();
		ImGui::SeparatorText(T("menu.presets.screenshots", "Screenshots"));
		const float thumb = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_THUMB_HEIGHT_FRAMES;
		const float thumbH = thumb / ThemeManager::Constants::SCREENSHOT_ASPECT;
		for (size_t i = 0; i < pack->screenshotSRVs.size(); ++i) {
			if (i > 0)
				ImGui::SameLine(0.0f, style.ItemSpacing.x);
			ImGui::PushID(static_cast<int>(i));
			const bool isOpen = static_cast<int>(i) == lightboxImageIndex;
			const bool clicked = ImGui::InvisibleButton("##shot", ImVec2(thumb, thumbH));
			const ImVec2 p0 = ImGui::GetItemRectMin();
			const ImVec2 p1 = ImGui::GetItemRectMax();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			if (pack->screenshotSRVs[i])
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(pack->screenshotSRVs[i].get()), p0, p1, style.FrameRounding, ImageFit::Cover);
			if (isOpen || ImGui::IsItemHovered()) {
				const ImU32 border = ImGui::GetColorU32(isOpen ?
															theme.StatusPalette.InfoColor :
															ImGui::GetStyleColorVec4(ImGuiCol_Border));
				dl->AddRect(p0, p1, border, style.FrameRounding, 0, style.FrameBorderSize + (isOpen ? 1.0f : 0.0f));
			}
			if (clicked) {
				lightboxImageIndex = static_cast<int>(i);
				lightboxSuppressClose = true;
			}
			ImGui::PopID();
		}
	}

	ImGui::EndChild();
}

void PresetsPageRenderer::Open()
{
	// Both editors hide the main menu while open, so the page would be selected but never seen.
	if (auto* editorWindow = EditorWindow::GetSingleton(); editorWindow && editorWindow->open)
		editorWindow->open = false;
	Effects11Editor::GetSingleton().Close(false);

	auto* menu = globals::menu;
	if (!menu)
		return;
	menu->Open();
	menu->SelectFeatureMenu(std::string(MenuPageIds::kPresets));
}

float PresetsPageRenderer::MeasureOpenButton()
{
	return Util::MeasureLabeledButton(Icons::TI(MenuIcons::kPresets), T("menu.presets.open_presets", "Presets"));
}

void PresetsPageRenderer::DrawOpenButton(const char* id, const char* tooltip)
{
	if (Util::LabeledButton(id, Icons::TI(MenuIcons::kPresets), T("menu.presets.open_presets", "Presets")))
		Open();
	Util::AddTooltip(tooltip);
}

void PresetsPageRenderer::ResetLightbox()
{
	lightboxPackId.clear();
	lightboxImageIndex = -1;
	lightboxSuppressClose = false;
}

bool PresetsPageRenderer::CloseLightboxIfOpen()
{
	if (lightboxImageIndex < 0)
		return false;
	lightboxImageIndex = -1;
	lightboxSuppressClose = false;
	return true;
}

void PresetsPageRenderer::RenderScreenshotLightbox()
{
	if (lightboxImageIndex < 0)
		return;

	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	auto* pack = catalog.FindPack(selectedPackId);
	if (!pack || lightboxImageIndex >= static_cast<int>(pack->screenshotSRVs.size()) ||
		!pack->screenshotSRVs[static_cast<size_t>(lightboxImageIndex)]) {
		lightboxImageIndex = -1;
		return;
	}

	catalog.EnsureArtwork(*pack);

	const ImGuiViewport* viewport = ImGui::GetMainViewport();
	const ImGuiStyle& style = ImGui::GetStyle();
	const int shotCount = static_cast<int>(pack->screenshotSRVs.size());

	// Full-viewport dim layer. Semi-transparent WindowBg lets BackgroundBlur show through.
	ImGui::SetNextWindowPos(viewport->Pos);
	ImGui::SetNextWindowSize(viewport->Size);
	ImGui::SetNextWindowFocus();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ThemeManager::Constants::PRESET_VIEWER_BG_COLOR);

	constexpr ImGuiWindowFlags kFlags =
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoCollapse;

	if (!ImGui::Begin("##PresetScreenshotLightbox", nullptr, kFlags)) {
		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(3);
		return;
	}

	const float maxW = viewport->Size.x * ThemeManager::Constants::PRESET_VIEWER_MAX_SIZE_RATIO;
	const float maxH = viewport->Size.y * ThemeManager::Constants::PRESET_VIEWER_MAX_SIZE_RATIO;
	float imgW = maxW;
	float imgH = imgW / ThemeManager::Constants::SCREENSHOT_ASPECT;
	if (imgH > maxH) {
		imgH = maxH;
		imgW = imgH * ThemeManager::Constants::SCREENSHOT_ASPECT;
	}

	const ImVec2 imgOrigin(
		viewport->Pos.x + (viewport->Size.x - imgW) * 0.5f,
		viewport->Pos.y + (viewport->Size.y - imgH) * 0.5f);
	const ImVec2 imgEnd(imgOrigin.x + imgW, imgOrigin.y + imgH);

	// Backdrop → image → arrows. AllowOverlap so later items win hover/click over earlier ones;
	// without it, arrow hits land on the image (or image hits on the backdrop) and dismiss.
	ImGui::SetNextItemAllowOverlap();
	ImGui::SetCursorScreenPos(viewport->Pos);
	const bool backdropClicked = ImGui::InvisibleButton("##LightboxBackdrop", viewport->Size);

	ImGui::SetNextItemAllowOverlap();
	ImGui::SetCursorScreenPos(imgOrigin);
	const bool imageClicked = ImGui::InvisibleButton("##LightboxImage", ImVec2(imgW, imgH));
	ImDrawList* dl = ImGui::GetWindowDrawList();
	DrawRoundedImage(dl,
		reinterpret_cast<ImTextureID>(pack->screenshotSRVs[static_cast<size_t>(lightboxImageIndex)].get()),
		imgOrigin, imgEnd, style.FrameRounding);

	bool navigated = false;
	if (shotCount > 1) {
		const float arrowBtn = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_VIEWER_ARROW_SCALE;
		const float midY = imgOrigin.y + imgH * 0.5f;
		const float inset = style.ItemSpacing.x * 2.0f;
		if (DrawCarouselArrow("##LightboxPrev", Icons::TI(ICON_TI_CHEVRON_LEFT),
				ImVec2(imgOrigin.x + inset + arrowBtn * 0.5f, midY), arrowBtn)) {
			lightboxImageIndex = (lightboxImageIndex - 1 + shotCount) % shotCount;
			navigated = true;
		}
		if (DrawCarouselArrow("##LightboxNext", Icons::TI(ICON_TI_CHEVRON_RIGHT),
				ImVec2(imgEnd.x - inset - arrowBtn * 0.5f, midY), arrowBtn)) {
			lightboxImageIndex = (lightboxImageIndex + 1) % shotCount;
			navigated = true;
		}
	}

	// Escape is primarily consumed in Menu::ProcessInputEventQueue via CloseLightboxIfOpen.
	// Suppress click-to-close until the mouse releases so the opening thumb click cannot dismiss it.
	if (lightboxSuppressClose && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
		lightboxSuppressClose = false;

	if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		lightboxImageIndex = -1;
	else if (!lightboxSuppressClose && !navigated && (imageClicked || backdropClicked))
		lightboxImageIndex = -1;

	ImGui::End();
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
}

void PresetsPageRenderer::EnsureDiscovered()
{
	// The menu can open while the game is still loading; that scan could not look up plugins or forms.
	static bool scannedWithLoadOrder = false;
	const bool loadOrderKnown = PresetCompatibility::IsLoadOrderKnown();
	if (discovered && (scannedWithLoadOrder || !loadOrderKnown))
		return;
	scannedWithLoadOrder = loadOrderKnown;
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	catalog.Discover();
	discovered = true;
	if (selectedPackId.empty() && !catalog.GetActivePackId().empty())
		selectedPackId = catalog.GetActivePackId();
	else if (selectedPackId.empty() && !catalog.GetPacks().empty())
		selectedPackId = catalog.GetPacks().front().id;
}

void PresetsPageRenderer::RenderThemeList(float width)
{
	auto* themeManager = ThemeManager::GetSingleton();
	const auto& selectedPreset = globals::menu->GetSettings().SelectedThemePreset;
	const float scale = Util::GetUIScale();
	const float rowPad = ThemeManager::Constants::PRESET_ROW_PADDING * scale;
	const float rowInset = ThemeManager::Constants::PRESET_ROW_INSET * scale;
	const float logoSize = ThemeManager::Constants::PRESET_ROW_LOGO_SIZE * scale;
	const std::string query = Util::FoldForSearch(searchBuffer);

	ImGui::BeginChild("##ThemeList", ImVec2(width, 0), true);
	{
		MenuFonts::FontRoleGuard heading(Menu::FontRole::Subheading);
		ImGui::TextUnformatted(T("menu.presets.themes", "UI Themes"));
	}
	ImGui::Separator();

	if (g_selectedTheme.empty())
		g_selectedTheme = selectedPreset;
	for (const auto& info : themeManager->GetThemes()) {
		if (!info.isValid || (!query.empty() && Util::FoldForSearch(info.displayName).find(query) == std::string::npos))
			continue;
		ImGui::PushID(info.name.c_str());
		const ImVec2 rowOrigin = ImGui::GetCursorScreenPos();
		const float rowHeight = logoSize + rowPad * 2.0f;
		if (Util::Selectable("##row", g_selectedTheme == info.name, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, rowHeight))) {
			g_selectedTheme = info.name;
			if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				globals::menu->LoadThemePreset(info.name);
		}
		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + rowInset, rowOrigin.y + rowPad));
		DrawThemeLogo(info, logoSize);
		ImGui::SameLine(0.0f, rowInset);
		ImGui::BeginGroup();
		ImGui::TextUnformatted(info.displayName.c_str());
		if (info.name == selectedPreset) {
			ImGui::SameLine(0.0f, ThemeManager::Constants::PRESET_ROW_STATUS_GAP * scale);
			ImGui::TextColored(globals::menu->GetTheme().StatusPalette.SuccessColor, "%s", T("menu.presets.active", "Active"));
		}
		{
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			ImGui::TextDisabled("%s", info.author.c_str());
		}
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x, rowOrigin.y + rowHeight + ImGui::GetStyle().ItemSpacing.y));
		ImGui::Dummy(ImVec2(0, 0));
		ImGui::PopID();
	}
	ImGui::EndChild();
}

void PresetsPageRenderer::RenderThemeDetail()
{
	auto* themeManager = ThemeManager::GetSingleton();
	ImGui::BeginChild("##ThemeDetail", ImVec2(0, 0), true);
	const auto* info = themeManager->GetThemeInfo(g_selectedTheme);
	if (!info) {
		ImGui::TextDisabled("%s", T("menu.presets.select_theme_prompt", "Select a theme from the list to view details."));
		ImGui::EndChild();
		return;
	}

	const float posterSize = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_POSTER_HEIGHT_FRAMES;
	DrawThemeLogo(*info, posterSize);
	ImGui::SameLine();
	ImGui::BeginGroup();
	{
		MenuFonts::FontRoleGuard title(Menu::FontRole::Heading);
		ImGui::TextUnformatted(info->displayName.c_str());
	}
	{
		MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
		const std::string meta = info->version.empty() ? info->author : std::format("{} \xC2\xB7 v{}", info->author, info->version);
		ImGui::TextDisabled("%s", meta.c_str());
	}
	ImGui::EndGroup();

	ImGui::Spacing();
	if (!info->description.empty())
		ImGui::TextWrapped("%s", info->description.c_str());
	ImGui::Spacing();

	const bool active = globals::menu->GetSettings().SelectedThemePreset == info->name;
	if (ApplyButton(T("menu.presets.apply_theme", "Apply Theme"), !active))
		globals::menu->LoadThemePreset(info->name);
	if (FolderButton("##OpenThemes", T("menu.presets.open_theme_folder", "Open Theme Folder"))) {
		// The game's Data path only exists inside a mod manager's virtual file system, which Explorer cannot see;
		// open the folder on disk that holds the plugin instead
		std::filesystem::path themesPath = Util::PathHelpers::GetThemesRealPath();
		std::error_code ec;
		if (Util::PathHelpers::GetRootRealPath().empty() || !std::filesystem::is_directory(themesPath, ec))
			themesPath = themeManager->GetThemesDirectory();
		ShellExecuteW(nullptr, L"open", themesPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}
	if (active) {
		MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.SuccessColor, "%s", T("menu.presets.active_theme", "This is the current menu theme."));
	}
	ImGui::EndChild();
}

void PresetsPageRenderer::Render()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	EnsureDiscovered();
	if (!duplicatedPackId.empty()) {
		catalog.Discover();
		searchBuffer.clear();
		typeFilter.reset();
		g_showThemes = false;
		selectedPackId = std::exchange(duplicatedPackId, {});
	}

	ImGui::BeginChild("PresetsPage", ImVec2(0, 0), false);

	RenderToolbar();
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	const float scale = Util::GetUIScale();
	const float listWidth = std::clamp(ImGui::GetContentRegionAvail().x * ThemeManager::Constants::PRESET_LIST_WIDTH_RATIO, ThemeManager::Constants::PRESET_LIST_MIN_WIDTH * scale, ThemeManager::Constants::PRESET_LIST_MAX_WIDTH * scale);
	if (g_showThemes) {
		RenderThemeList(listWidth);
		ImGui::SameLine();
		RenderThemeDetail();
	} else {
		RenderList(listWidth);
		ImGui::SameLine();
		RenderDetail();
	}

	ImGui::EndChild();

	RenderScreenshotLightbox();

	if (applyConfirmation.Draw()) {
		if (const auto* pack = catalog.FindPack(pendingApplyPackId))
			ApplyPack(*pack);
	}

	DrawDuplicateModal();
}

void PresetsPageRenderer::RequestDuplicate(const UnifiedPresetCatalog::PackInfo& pack)
{
	RequestDuplicatePack(pack);
}

void PresetsPageRenderer::DrawDuplicateModal()
{
	if (duplicateModal.IsActive()) {
		const auto title = std::format("{}{}", T("menu.presets.duplicate", "Duplicate Preset"), kDuplicatePopupId);
		duplicateModal.Draw(title.c_str(), ImGui::GetFontSize() * kDuplicateModalWidthEm, DrawDuplicateContents);
	}
}
