#include "PostProcessing.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "CSEditor/EditorWindow.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Diagnostics/Capture/Helpers.h"
#include "Features/CSEditor.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "imgui_stdlib.h"

#include "Menu.h"
#include "Menu/Fonts.h"
#include "Menu/MenuIcons.h"
#include "Menu/PresetsPageRenderer.h"
#include "PostProcessingMode.h"
#include "State.h"
#include "Util.h"

#include "PostProcessing/ColorGradingSave.h"
#include "PostProcessing/PostProcessingPasses.h"

#include "Features/HDRDisplay.h"
#include "Features/LinearLighting.h"
#include "Utils/ColorSpace.h"
#include "Utils/GameThread.h"
#include "Utils/SharedShaderStore.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>

namespace
{
	constexpr std::array kPointerButtons{ ImGuiMouseButton_Left, ImGuiMouseButton_Right, ImGuiMouseButton_Middle };
	constexpr std::array kActivateKeys{ ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space, ImGuiKey_GamepadFaceDown };

	/** @brief Continues the current line and moves the cursor so an item of @p width ends at the content's right edge. */
	void RightAlignOnLine(float width)
	{
		ImGui::SameLine();
		const float target = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width;
		if (target > ImGui::GetCursorPosX())
			ImGui::SetCursorPosX(target);
	}

	/** @brief Whether this frame's input could activate a control, so idle frames skip the settings diff. */
	bool InputMayEditSettings()
	{
		return ImGui::IsAnyItemActive() ||
		       std::ranges::any_of(kPointerButtons, [](auto button) { return ImGui::IsMouseClicked(button) || ImGui::IsMouseReleased(button); }) ||
		       std::ranges::any_of(kActivateKeys, [](auto key) { return ImGui::IsKeyPressed(key); });
	}

	std::optional<bool> savedVanillaLensFlare;  // game thread
	bool lensFlareReplaced = false;             // the choice last handed to the game thread

	// Which pipeline page the settings UI shows: 0 the effect list, 1 one effect's settings, 2 Cinematic Camera.
	int pipelinePageNum = 0;
	int pipelineFeatIdx = 0;
}

PostProcessFeature* PostProcessing::GetOpenEffectWithDebug() const
{
	if (pipelinePageNum != 1 || pipelineFeatIdx < 0 || pipelineFeatIdx >= static_cast<int>(pipeline.size()))
		return nullptr;
	auto* feat = pipeline[pipelineFeatIdx].get();
	return feat && feat->IsActive() && feat->HasDebugSection() ? feat : nullptr;
}

void PostProcessing::DrawSettings()
{
	json before;
	// Unbound widgets (buttons, popup combos) bypass the interceptor, so a diff is their only edit signal.
	const bool watchEdits = !SceneWidgetInterceptor::IsArmed() && InputMayEditSettings();
	if (watchEdits)
		SaveSettings(before);

	// A scene replica of this page edits a scene layer, and inside the CS Editor (its Base Settings window draws this
	// page too) the editor is already open, so its shortcuts are left out there.
	std::array<PostProcessingMode::SelectorAction, 2> pageActions;
	if (const auto* editor = EditorWindow::GetSingleton(); !SceneWidgetInterceptor::IsArmed() && (!editor || !editor->open)) {
		auto& presets = pageActions[0];
		presets.label = T("menu.presets.open_presets", "Presets");
		presets.tooltip = T("feature.post_processing.open_presets_tooltip", "Load and switch Post Processing presets on the Presets page.");
		presets.icon = MenuIcons::kPresets;
		presets.onClick = [] { PresetsPageRenderer::Open(); };

		auto& openEditor = pageActions[1];
		openEditor.label = T("menu.presets.open_cs_editor", "CS Editor");
		openEditor.tooltip = T("menu.presets.open_cs_editor_tooltip", "Open the CS Editor for weather, lighting, and scene editing.");
		openEditor.icon = MenuIcons::kCSEditor;
		openEditor.onClick = [] { CSEditor::OpenEditorWindow(); };
	}
	PostProcessingMode::DrawSelector(pageActions);

	ImGui::Spacing();

	// The pipeline only runs in its own mode, so its controls would do nothing in the others.
	const auto mode = PostProcessingMode::Get();
	const Util::LockedSection modeLock(mode != PostProcessingMode::Mode::PostProcessing,
		mode == PostProcessingMode::Mode::Effects11 ?
			T("common.settings_managed_by_enb", "This setting is managed by Effects 11.") :
			T("feature.post_processing.off_in_vanilla", "Vanilla mode is active. Select Post Processing above to use these settings."));

	const char* settingsTooltip = T("feature.post_processing.edit_settings_for_this_feature", "Edit settings for this feature.");

	// Draws a read-only checkbox for a forced-on sub-feature and returns true. Otherwise callers bind
	// `feat->enabled` themselves: the scene catalog generator only recognises that form as a scene toggle.
	auto isForcedOn = [this](PostProcessFeature& feature) {
		return feature.IsAutoEnabled() ||
		       (&feature == GetPipelineFeature<HistogramAutoExposure>(FeaturePipelineIndex::AutoExposure) && GetActivePhysicalCameraState());
	};
	auto drawForcedEnabled = [&isForcedOn](const char* label, PostProcessFeature& feature) {
		if (!isForcedOn(feature))
			return false;
		bool active = feature.IsActive();
		ImGui::BeginDisabled();
		ImGui::Checkbox(label, &active);
		ImGui::EndDisabled();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.exposure_required", "Exposure processing is required by Cinematic Camera. Disable Cinematic Camera to restore the saved enable state."));
		return true;
	};

	// Sub-page header: the way back, then the page title and its description.
	auto drawSubPageHeader = [&](const char* title, const char* description) {
		if (Util::LabeledButton("##BackToPipeline", Icons::TI(ICON_TI_ARROW_LEFT),
				T("feature.post_processing.back_to_pipeline", "Back to Pipeline")))
			pipelinePageNum = 0;
		ImGui::Spacing();
		{
			MenuFonts::FontRoleGuard heading(Menu::FontRole::Heading);
			ImGui::TextUnformatted(title);
		}
		if (description && description[0])
			Util::SettingHint(description, false);
		ImGui::Separator();
		ImGui::Spacing();
	};

	if (pipelinePageNum == 0) {
		Util::SeparatorTextWithFont(T("feature.post_processing.section_camera", "Camera"), Menu::FontRole::Subheading);
		{
			auto& cam = cinematicCamera;
			Util::Checkbox(T("feature.post_processing.cinematic_camera.name", "Cinematic Camera"), cinematicCamera.settings.Enabled);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T("feature.post_processing.cinematic_camera.description",
									  "Controls lens, focus, exposure and FOV. Exposure processing runs automatically while the camera is active; other effects must be enabled separately."));
			RightAlignOnLine(Util::IconButtonSize());
			if (Util::IconButton("##CinematicCameraSettings", Icons::TI(MenuIcons::kSettings), settingsTooltip))
				pipelinePageNum = 2;

			if (const auto* state = GetActivePhysicalCameraState()) {
				const auto isoText = state->Exposure == CinematicCamera::ExposureMode::AutoISO ?
				                         std::format("{} {:.0f}-{:.0f}", T("feature.post_processing.cinematic_camera.exposure_auto_iso", "Auto ISO"), state->MinISO, state->MaxISO) :
				                         std::format("ISO {:.0f}", state->ISO);
				char summary[256];
				std::snprintf(summary, sizeof(summary),
					T("feature.post_processing.cinematic_camera.summary_exposure", "%s - %.1f mm - f/%.1f - %.0f deg - %s - FOV %.1f deg - %s"),
					cam.GetFilmbackPresetName(),
					state->FocalLengthMM,
					state->FNumber,
					cam.settings.Exposure.Get().ShutterAngleDeg,
					isoText.c_str(),
					state->HorizontalFOVDeg,
					cam.GetFovStateText(GetCameraFovState()));
				Util::SettingHint(summary);
			} else if (cam.settings.Enabled) {
				const auto summary = std::format("{} - {}", cam.GetFilmbackPresetName(), cam.GetFovStateText(GetCameraFovState()));
				Util::SettingHint(summary.c_str());
			}
		}

		Util::SeparatorTextWithFont(T("feature.post_processing.section_effects", "Effects"), Menu::FontRole::Subheading);
		Util::SettingHint(T("feature.post_processing.pipeline_order_hint", "Effects run top to bottom. Click an effect's name to edit its settings."), false);
		ImGui::Spacing();

		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		for (int i = 0; i < pipeline.size(); ++i) {
			auto& feat = pipeline[i];
			if (!feat || !feat->IsVisible())
				continue;
			auto displayName = feat->GetDisplayName();
			auto description = feat->GetDesc();
			ImGui::PushID(feat->GetType().c_str());

			const bool automatic = isForcedOn(*feat);
			const bool experimental = feat->IsExperimental();
			if (!drawForcedEnabled("##Enabled", *feat))
				Util::Checkbox("##Enabled", feat->enabled);

			// The name opens the settings too, so the whole row reads as one entry
			ImGui::SameLine();
			const char* autoLabel = T("feature.post_processing.auto_badge", "Auto");
			const char* experimentalLabel = T("feature.post_processing.experimental_badge", "Experimental");
			const float nameWidth = std::max(ImGui::GetContentRegionAvail().x - Util::IconButtonSize() - spacing, ImGui::GetFontSize());
			{
				const bool dim = !feat->IsActive();
				if (dim)
					ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetSecondary());
				if (Util::Selectable(displayName.c_str(), false, ImGuiSelectableFlags_None, ImVec2(nameWidth, 0.0f))) {
					pipelineFeatIdx = i;
					pipelinePageNum = 1;
				}
				if (dim)
					ImGui::PopStyleColor();
			}
			if (!description.empty())
				Util::AddTooltip(description.c_str());
			if (automatic || experimental) {
				const ImVec2 rowMin = ImGui::GetItemRectMin();
				const ImVec2 rowMax = ImGui::GetItemRectMax();
				float rightX = rowMax.x;
				auto drawRowBadge = [&](const char* label, const ImVec4& tint) {
					const float width = Util::MeasureBadgeWidth(label);
					Util::BadgeOptions badge;
					badge.at = ImVec2(rightX - width, rowMin.y);
					badge.rowHeight = rowMax.y - rowMin.y;
					Util::Badge(label, tint, badge);
					rightX -= width + spacing;
				};
				if (automatic)
					drawRowBadge(autoLabel, Util::Colors::GetAccent());
				if (experimental)
					drawRowBadge(experimentalLabel, Util::Colors::GetWarning());
			}

			ImGui::SameLine();
			if (Util::IconButton("##Settings", Icons::TI(MenuIcons::kSettings), settingsTooltip)) {
				pipelineFeatIdx = i;
				pipelinePageNum = 1;
			}
			ImGui::PopID();
		}
	} else if (pipelinePageNum == 1) {
		if (pipelineFeatIdx >= 0 && pipelineFeatIdx < pipeline.size() && pipeline[pipelineFeatIdx]) {
			auto& feat = pipeline[pipelineFeatIdx];
			auto displayName = feat->GetDisplayName();
			auto description = feat->GetDesc();
			ImGui::PushID(feat->GetType().c_str());

			// Recompiling is a troubleshooting action, so it sits quietly at the header's right
			const float headerTop = ImGui::GetCursorPosY();
			drawSubPageHeader(displayName.c_str(), description.c_str());
			const float headerBottom = ImGui::GetCursorPosY();
			ImGui::SetCursorPos(ImVec2(ImGui::GetContentRegionMax().x - Util::IconButtonSize(), headerTop));
			if (Util::IconButton("##RecompileShaders", Icons::TI(ICON_TI_REFRESH),
					T("feature.post_processing.recompile_shaders", "Recompile the Post Processing shaders."))) {
				Util::BeginShaderStoreGeneration();
				feat->OnShadersRecompiled();
				PostProcessingPasses::Get().ClearShaderCache();
			}
			ImGui::SetCursorPosY(headerBottom);

			if (!drawForcedEnabled(T("feature.post_processing.enabled", "Enabled"), *feat))
				Util::Checkbox(T("feature.post_processing.enabled", "Enabled"), feat->enabled);
			ImGui::Spacing();
			if (feat->IsActive()) {
				feat->DrawSettings();
			} else {
				Util::SettingHint(T("feature.post_processing.enable_the_feature_to_see_its_settings", "Enable the feature to see its settings."), false);
			}

			ImGui::PopID();
		} else {
			ImGui::TextDisabled("%s", T("feature.post_processing.invalid_feature_selected_returning_to_list", "Invalid feature selected. Returning to list."));
			pipelinePageNum = 0;
		}
	} else if (pipelinePageNum == 2) {
		drawSubPageHeader(T("feature.post_processing.cinematic_camera.name", "Cinematic Camera"),
			T("feature.post_processing.cinematic_camera.description",
				"Controls lens, focus, exposure and FOV. Exposure processing runs automatically while the camera is active; other effects must be enabled separately."));

		Util::Checkbox(T("feature.post_processing.cinematic_camera.name", "Cinematic Camera"), cinematicCamera.settings.Enabled);
		ImGui::Spacing();
		if (!cinematicCamera.settings.Enabled)
			Util::SettingHint(T("feature.post_processing.enable_the_feature_to_see_its_settings", "Enable the feature to see its settings."), false);

		cinematicCamera.DrawSettings(GetPipelineFeature<PhysicalLens>(FeaturePipelineIndex::PhysicalLens));
		if (cinematicCamera.settings.Enabled) {
			if (auto* exposure = GetPipelineFeature<HistogramAutoExposure>(FeaturePipelineIndex::AutoExposure)) {
				ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.exposure_meter", "Exposure Meter"));
				exposure->DrawCameraExposureReadout();
			}

			// Linked-effect status: which adapters are currently consuming overrides.
			ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.linked_effects", "Linked Effects"));
			if (ImGui::BeginTable("##LinkedEffects", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX)) {
				auto drawLinked = [&](FeaturePipelineIndex idx, const char* fallbackName) {
					auto& pipe = pipeline[static_cast<size_t>(idx)];
					if (!pipe)
						return;
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(pipe->GetDisplayName().empty() ? fallbackName : pipe->GetDisplayName().c_str());
					ImGui::TableNextColumn();
					if (pipe->IsActive())
						ImGui::TextColored(Util::Colors::GetSuccess(), "%s", T("feature.post_processing.cinematic_camera.linked_active", "Active"));
					else
						ImGui::TextDisabled("%s", T("feature.post_processing.cinematic_camera.linked_disabled", "Disabled - no override"));
				};
				drawLinked(FeaturePipelineIndex::DoF, "Depth of Field");
				drawLinked(FeaturePipelineIndex::LensFlare, "Lens Flare");
				drawLinked(FeaturePipelineIndex::PhysicalLens, "Physical Lens");
				drawLinked(FeaturePipelineIndex::PhysicalGlare, "Physical Glare");
				drawLinked(FeaturePipelineIndex::Vignette, "Vignette");
				drawLinked(FeaturePipelineIndex::MotionBlur, "Motion Blur");
				drawLinked(FeaturePipelineIndex::AutoExposure, "Histogram Auto Exposure");
				drawLinked(FeaturePipelineIndex::Camera, "Camera");
				ImGui::EndTable();
			}
		}
	}

	if (watchEdits) {
		json after;
		SaveSettings(after);
		if (before != after)
			SceneSettingsManager::GetSingleton()->CaptureExternalFeatureChanges(this, true);
	}
}

void PostProcessing::LoadSettings(json& o_json)
{
	if (!pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)])
		pendingSettings = o_json;
	else
		ProcessSettings(o_json);
}

void PostProcessing::LoadChangedSettings(json& a_document, std::span<const std::string_view> a_changed)
{
	if (!pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)]) {
		pendingSettings = a_document;
		return;
	}
	const auto changed = [&](std::string_view a_section) {
		return std::ranges::any_of(a_changed, [&](std::string_view a_path) { return a_path.substr(0, a_path.find('/')) == a_section; });
	};
	for (auto& feat : pipeline)
		if (feat && changed(feat->GetType()))
			LoadEffectSettings(*feat, a_document);
	if (changed("cinematic_camera"))
		LoadCameraSettings(a_document);
}

void PostProcessing::ProcessSettings(json& o_json)
{
	logger::debug("Loading post processing settings...");

	// The post chain's key picks up a setting that needs other textures or passes.
	for (auto& feat : pipeline)
		if (feat)
			LoadEffectSettings(*feat, o_json);
	LoadCameraSettings(o_json);
	// A preset may bring new LUT files under the same paths. A scene blend, which loads only what moved, brings none.
	++GetPipelineFeature<ColorGrading>(FeaturePipelineIndex::ColorGrading)->lutCheck;
}

void PostProcessing::LoadEffectSettings(PostProcessFeature& a_effect, const json& a_settings)
{
	const auto section = a_settings.find(a_effect.GetType());
	if (section == a_settings.end())
		return;
	try {
		if (!a_effect.IsAutoEnabled())
			a_effect.enabled = section->value("enabled", true);
		// A copy: an effect may add missing keys to what it reads.
		json effectSettings = section->value("settings", json::object());
		a_effect.LoadSettings(effectSettings);
	} catch (const json::exception& e) {
		logger::warn("Failed to load Post Processing settings for {}: {}", a_effect.GetType(), e.what());
		a_effect.RestoreDefaultSettings();
	}
}

void PostProcessing::LoadCameraSettings(const json& a_settings)
{
	const auto section = a_settings.find("cinematic_camera");
	if (section == a_settings.end()) {
		cinematicCamera.RestoreDefaultSettings();
		return;
	}
	try {
		json cameraSettings = *section;
		cinematicCamera.LoadSettings(cameraSettings);
	} catch (const json::exception& e) {
		logger::warn("Failed to load Post Processing cinematic camera settings: {}", e.what());
		cinematicCamera.RestoreDefaultSettings();
	}
}

void PostProcessing::CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const
{
	for (const auto& pipe : pipeline) {
		if (!pipe)
			continue;
		if (auto section = a_settings.find(pipe->GetType()); section != a_settings.end() && section->contains("settings"))
			pipe->CollectPresetFiles((*section)["settings"], a_files);
	}
}

void PostProcessing::SaveSettings(json& o_json)
{
	if (!pendingSettings.empty()) {
		o_json = pendingSettings;
		o_json.erase("ppsettings");
		return;
	}

	// The code defaults are captured before SetupResources, and Baseline files validate against their shape,
	// so a default pipeline stands in until then.
	const bool built = pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)] != nullptr;
	if (!built)
		BuildPipeline();
	const SKSE::stl::scope_exit dropDefaults([&]() noexcept {
		if (!built)
			pipeline = {};
	});

	for (auto& pipe : pipeline) {
		if (pipe) {
			json featureSetting{};
			pipe->SaveSettings(featureSetting);
			o_json[pipe->GetType()] = {
				{ "enabled", pipe->enabled.Get() },
				{ "settings", featureSetting }
			};
		}
	}

	json camJson{};
	cinematicCamera.SaveSettings(camJson);
	o_json["cinematic_camera"] = camJson;
	o_json.erase("ppsettings");
}

void PostProcessing::ApplyContextualDefaults(json& a_defaults) const
{
	for (const auto& pipe : pipeline) {
		if (!pipe)
			continue;
		if (auto section = a_defaults.find(pipe->GetType()); section != a_defaults.end() && section->contains("settings"))
			pipe->ApplyContextualDefaults((*section)["settings"]);
	}
}

void PostProcessing::BuildPipeline()
{
	// Spelled out: the scene settings catalog generator discovers the sub-features from these assignments.
	pipeline[static_cast<size_t>(FeaturePipelineIndex::LocalExposure)] = std::make_unique<LocalExposure>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)] = std::make_unique<HistogramAutoExposure>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::ColorGrading)] = std::make_unique<ColorGrading>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::MotionBlur)] = std::make_unique<MotionBlur>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::DoF)] = std::make_unique<DoF>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::PhysicalGlare)] = std::make_unique<PhysicalGlare>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::CODBloom)] = std::make_unique<CODBloom>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::LensFlare)] = std::make_unique<LensFlare>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::PhysicalLens)] = std::make_unique<PhysicalLens>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::Composite)] = std::make_unique<Composite>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::Vignette)] = std::make_unique<Vignette>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::Camera)] = std::make_unique<Camera>();
	pipeline[static_cast<size_t>(FeaturePipelineIndex::Border)] = std::make_unique<Border>();
	// In FeaturePipelineIndex order. A new instance takes the same variable.
	static constexpr std::array<std::string_view, static_cast<size_t>(FeaturePipelineIndex::COUNT)> kSlotNames = {
		"DoF", "Vignette", "LocalExposure", "AutoExposure", "MotionBlur", "PhysicalGlare", "CODBloom", "LensFlare", "PhysicalLens", "Composite",
		"ColorGrading", "Camera", "Border"
	};
	for (size_t index = 0; index < pipeline.size(); ++index)
		pipeline[index]->enabled.Bind(CS::SettingRegistry::Declare(std::format("PostProcessing.{}.enabled", kSlotNames[index])));
	ApplyDefaultEnabledStates();
}

void PostProcessing::UpdatePipeline()
{
	for (auto& pipe : pipeline) {
		if (pipe && pipe->IsAutoEnabled())
			pipe->UpdateAutoEnabled();
	}
}

std::vector<PostProcessing::FeaturePipelineIndex> PostProcessing::ChainOrder() const
{
	std::vector<FeaturePipelineIndex> order;
	if (bypass)
		return order;
	const bool inMainLoadingMenu = globals::state->IsMainOrLoadingMenuOpen();
	for (const bool afterGrading : { false, true }) {
		for (size_t index = 0; index < pipeline.size(); ++index) {
			const auto& pipe = pipeline[index];
			if (pipe && pipe->IsActive() && pipe->DrawAfterColorGrading() == afterGrading && !(inMainLoadingMenu && pipe->DisableInMainLoadingMenu()))
				order.push_back(static_cast<FeaturePipelineIndex>(index));
		}
	}
	return order;
}

void PostProcessing::ApplyDefaultEnabledStates()
{
	using enum FeaturePipelineIndex;
	constexpr std::array kOffByDefault = { MotionBlur, PhysicalGlare, PhysicalLens, Camera, Border };
	for (size_t index = 0; index < pipeline.size(); ++index) {
		if (auto& pipe = pipeline[index]; pipe && !pipe->IsAutoEnabled())
			pipe->enabled = std::ranges::find(kOffByDefault, static_cast<FeaturePipelineIndex>(index)) == kOffByDefault.end();
	}
}

void PostProcessing::RestoreDefaultSettings()
{
	pendingSettings = {};
	cinematicCamera.RestoreDefaultSettings();

	// Before SetupResources there is no pipeline yet; it is built from these same defaults.
	if (!pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)])
		return;

	ApplyDefaultEnabledStates();
	for (auto& pipe : pipeline) {
		if (pipe)
			pipe->RestoreDefaultSettings();
	}
}

void PostProcessing::ClearShaderCache()
{
	PostProcessingPasses::Get().ClearShaderCache();
}

void PostProcessing::SetupResources()
{
	// The engine can recreate its render targets, so carry settings over to the rebuilt pipeline
	if (pipeline[static_cast<size_t>(FeaturePipelineIndex::AutoExposure)])
		SaveSettings(pendingSettings);

	BuildPipeline();

	for (auto& pipe : pipeline) {
		if (pipe)
			pipe->owner = this;
	}

	bokehResources.Setup();

	cinematicCamera.focusResolver.RequestTDM();

	ProcessSettings(pendingSettings);
	pendingSettings = {};

	PostProcessingPasses::Get().Setup();
}

PostProcessing::CopyCB PostProcessing::OutputConversion(bool a_colorGraded, bool a_exposureResolved) const
{
	auto& ll = globals::features::linearLighting;
	const bool sceneOutput = globals::state->GetTonemapOwner() != State::TonemapOwner::kPostProcessing;
	const auto sceneGamut = ll.IsACEScgActive() ? Gamut::ACEScg : Gamut::Rec709;
	const auto displayGamut = globals::features::hdrDisplay.loaded && globals::features::hdrDisplay.IsHDREnabledForFrame() ? Gamut::Rec2020 : Gamut::Rec709;
	return {
		.inputGamut = a_colorGraded ? displayGamut : sceneGamut,
		.outputGamut = sceneOutput ? sceneGamut : displayGamut,
		.gamma = sceneOutput && !ll.IsLinearLightingActive() ? Util::ColorSpace::GAME_GAMMA_INV : 1.f,
		.scale = a_exposureResolved ? 1.f : 1.f / globals::state->preExposure
	};
}

bool PostProcessing::WantsTonemapOwnership(bool a_mainOrLoadingOpen) const
{
	if (globals::features::linearLighting.IsLinearLightingActive())
		return !a_mainOrLoadingOpen;
	// The chain runs only at the world's post stage, and the main menu's and loading screen's models tonemap after it. ISHDR passes the
	// scene through untonemapped while Post Processing owns the tonemap, so there the vanilla tonemap keeps it.
	if (a_mainOrLoadingOpen && PostProcessingPasses::Get().IsActive())
		return false;
	return !bypass;
}

bool PostProcessing::IsPipelineRunning() const
{
	return !bypass && globals::state->GetTonemapOwner() == State::TonemapOwner::kPostProcessing;
}

bool PostProcessing::WantsAutoHDR() const
{
	if (globals::state->GetTonemapOwner() != State::TonemapOwner::kPostProcessing)
		return false;

	auto* colorGrading = static_cast<const ColorGrading*>(pipeline[static_cast<size_t>(FeaturePipelineIndex::ColorGrading)].get());
	return colorGrading && colorGrading->IsActive() && colorGrading->WantsAutoHDR();
}

bool PostProcessing::Replaces(FeaturePipelineIndex a_index, bool a_active) const
{
	const auto& feature = pipeline[static_cast<size_t>(a_index)];
	return a_active && loaded && !bypass && feature && feature->IsActive() &&
	       (!globals::state->IsMainOrLoadingMenuOpen() || (!globals::features::linearLighting.IsLinearLightingActive() && !feature->DisableInMainLoadingMenu()));
}

bool PostProcessing::SkipsVanillaBloom() const
{
	const bool active = globals::state->PeekTonemapOwner() == State::TonemapOwner::kPostProcessing;
	return Replaces(FeaturePipelineIndex::PhysicalGlare, active) || Replaces(FeaturePipelineIndex::CODBloom, active);
}

bool PostProcessing::SkipsVanillaDoF() const
{
	return Replaces(FeaturePipelineIndex::DoF, globals::state->PeekTonemapOwner() == State::TonemapOwner::kPostProcessing);
}

void PostProcessing::UpdateVanillaEffects(bool active)
{
	// A settings change writes the vanilla lens flare's INI value: game state, written on the game thread when the choice changes.
	const bool replaceLensFlare = Replaces(FeaturePipelineIndex::LensFlare, active);
	if (std::exchange(lensFlareReplaced, replaceLensFlare) != replaceLensFlare)
		GameThread::Queue("Post Processing: bLensFlare", [replaceLensFlare] {
			static auto* lensFlare = CS_ENGINE_READ(Ini, RE::GetINISetting("bLensFlare:ImageSpace"));
			if (!lensFlare)
				return;
			if (replaceLensFlare) {
				if (!savedVanillaLensFlare) {
					savedVanillaLensFlare = lensFlare->data.b;
					lensFlare->data.b = false;
				}
			} else if (savedVanillaLensFlare) {
				lensFlare->data.b = *savedVanillaLensFlare;
				savedVanillaLensFlare.reset();
			}
		});
}

void PostProcessing::Prepass()
{
	if (!pendingSettings.empty()) {
		logger::info("Processing pending post processing settings...");
		ProcessSettings(pendingSettings);
		pendingSettings = {};
		UpdateVanillaEffects(globals::state->GetTonemapOwner() == State::TonemapOwner::kPostProcessing);
	}
}

void PostProcessing::Reset()
{
	ColorGradingSave::Service();
}

void PostProcessing::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::postProcessing;
	if (!self.loaded)
		return;
	Block block{};

	if (const auto* imageSpace = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton())) {
		const auto& runtime = imageSpace->GetRuntimeData();
		block.imageSpace = runtime.data;
		if (runtime.overrideBaseData)
			block.imageSpace.baseData = *runtime.overrideBaseData;
		else if (runtime.currentBaseData)
			block.imageSpace.baseData = *runtime.currentBaseData;
	}

	{
		const auto* graphicsState = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState);
		const float aspect = graphicsState && graphicsState->screenHeight > 0 ?
		                         (float)graphicsState->screenWidth / (float)graphicsState->screenHeight :
		                         16.0f / 9.0f;
		const auto& menus = a_builder.Built().menus;
		// The captured menus, not the render frame's owner: the render side resolves that from its own frame's menus.
		const bool runnable = !self.bypass && !menus.main && !menus.loading && globals::state->TonemapOwnerFor(false) == State::TonemapOwner::kPostProcessing;
		self.cinematicCamera.Update(runnable, aspect);
		if (const auto* state = self.cinematicCamera.GetState()) {
			block.cameraValid = true;
			block.camera = *state;
		}
		block.cameraFov = self.cinematicCamera.fovState;
	}

	// Read by name, since the DoF instance is the render thread's.
	static const CS::AdoptedSetting<bool> consoleSelection{ "PostProcessing.DoF.consoleSelection" };
	static const CS::AdoptedSetting<bool> targetFocus{ "PostProcessing.DoF.targetFocus" };
	const bool console = consoleSelection.Get();
	auto& resolver = self.cinematicCamera.focusResolver;
	block.consoleRefSet = console;
	if (block.cameraValid && block.camera.Mode == CinematicCamera::FocusMode::Target)
		block.cameraTarget = resolver.ResolveTarget(console, block.consoleRef);
	else if (targetFocus.Get()) {
		if (auto* target = resolver.FindTarget(console, block.consoleRef))
			block.dofTarget = resolver.GetReferenceFocusPosition(target);
	}
	if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
		auto* ui = CS_ENGINE_READ(UI, globals::game::ui);
		if (ui && ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME))
			block.player = resolver.GetReferenceFocusPosition(player);
	}
	a_builder.Set(block);
}

std::string PostProcessing::DescribeState() const
{
	static constexpr std::array kOwners{ "vanilla", "Post Processing", "Effects11" };
	const auto owner = static_cast<std::size_t>(globals::state->PeekTonemapOwner());
	json j;
	j["bypass"] = bypass.load();
	j["tonemapOwner"] = owner < kOwners.size() ? kOwners[owner] : "unknown";
	j["mainOrLoadingMenu"] = globals::state->IsMainOrLoadingMenuOpen();
	j["linearLighting"] = globals::features::linearLighting.IsLinearLightingActive();
	j["onGraph"] = PostProcessingPasses::Get().IsActive();
	j["chainRan"] = PostProcessingPasses::Get().IsActive() && PostProcessingPasses::Get().Ran();
	auto& effects = j["effects"] = json::array();
	for (const auto& effect : pipeline)
		if (effect)
			effects.push_back({ { "name", effect->GetType() }, { "enabled", effect->enabled.Get() }, { "active", effect->IsActive() } });
	auto& chain = j["chain"] = json::array();
	for (const auto index : ChainOrder())
		chain.push_back(pipeline[static_cast<std::size_t>(index)]->GetType());
	if (const auto* block = Snapshot::CurrentBlock<Block>()) {
		const auto target = [](const std::optional<RE::NiPoint3>& a_point) {
			const auto seen = CinematicCamera::FocusResolver::See(a_point).value_or(CinematicCamera::FocusResolver::Seen{});
			return json{ { "found", a_point.has_value() }, { "projected", seen.projected }, { "distance", seen.distance } };
		};
		j["cinematicCamera"] = block->cameraValid;
		j["focus"] = { { "dof", target(block->dofTarget) }, { "player", target(block->player) }, { "raceMenu", block->player.has_value() } };
	}
	return j.dump(1);
}

void PostProcessing::PostPostLoad()
{
	Diagnostics::Capture::RegisterSnapshot("post-processing.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::postProcessing.DescribeState(); });
	Snapshot::RegisterCapture(&PostProcessing::Capture);
}
