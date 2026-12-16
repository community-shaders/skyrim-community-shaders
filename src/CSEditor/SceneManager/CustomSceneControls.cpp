#include "CustomSceneControls.h"

#include <format>
#include <imgui.h>

#include "../../I18n/I18n.h"
#include "Features/PostProcessing/LUT.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "SceneSettingsContextRules.h"
#include "SceneSettingsManager.h"
#include "SceneWidgetInterceptor.h"
#include "Utils/UI.h"

namespace
{
	const SceneSettingsManager::SettingIdentity kLutPathSetting{ "PostProcessing", { "LUT", "settings" }, "LutPath" };
	const SceneSettingsManager::SettingIdentity kLutBlendSetting{ "PostProcessing", { "LUT", "settings" }, "LutBlend" };

	bool IsAllowed(const SceneSettingsContextRules::SceneContextRules& rules, const SceneSettingsManager::SettingIdentity& setting)
	{
		return SceneSettingsManager::IsSettingAllowedForType(rules.sceneType, setting.featureShortName,
			setting.settingPath, setting.settingKey, rules.requireNumeric);
	}

	/** @brief The LUT path a scene entry holds: a plain path, or the heaviest state of a blended entry. */
	std::string EntryLutPath(const json& value)
	{
		if (value.is_string())
			return value.get<std::string>();
		if (!SceneBlend::IsValid(value) || value["states"].empty())
			return {};
		const auto& states = value["states"];
		const auto strongest = std::max_element(states.begin(), states.end(), [](const auto& lhs, const auto& rhs) {
			return lhs["weight"].template get<float>() < rhs["weight"].template get<float>();
		});
		const auto& state = (*strongest)["value"];
		return state.contains("Path") && state["Path"].is_string() ? state["Path"].template get<std::string>() : std::string{};
	}

	/** @brief Load/Clear acting on one scene context's LUT entry instead of the feature's own LUT. Scenes that
	 *  blend (weather, time of day) store the LUT as a one-state blend, so it fades with the scene. */
	void DrawLutContextControls(LUT& lut, const SceneSettingsManager::SceneContextId& context)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(context);
		const bool blended = !IsAllowed(rules, kLutPathSetting);
		const auto& setting = blended ? kLutBlendSetting : kLutPathSetting;
		const bool allowed = IsAllowed(rules, setting);
		const auto findEntry = [&] { return manager->FindContextUserEntry(context, setting.featureShortName, setting.settingPath, setting.settingKey); };
		const auto isLive = [&](std::optional<size_t> index) {
			const auto entries = manager->GetContextEntries(context);
			return index && *index < entries.size() && !entries[*index].deleted;
		};

		auto entryIndex = findEntry();

		ImGui::BeginGroup();
		ImGui::BeginDisabled(!allowed);
		if (Util::Button(T("feature.post_processing.lut.load", "Load"))) {
			lut.errMsg = LUT::ValidateLutFile(UnifiedPresetCatalog::GetSingleton().ResolveActivePackPath(lut.tempPath));
			if (lut.errMsg.empty()) {
				// A tombstoned entry holds no value; clear it so Load's write lands on a live entry.
				if (entryIndex && !isLive(entryIndex)) {
					manager->ClearContextTombstone(context, setting.featureShortName, setting.settingPath, setting.settingKey);
					entryIndex = std::nullopt;
				}
				const auto index = entryIndex ? entryIndex : manager->AddContextSetting(context, setting.featureShortName, setting.settingPath, setting.settingKey, true);
				if (index) {
					json value = lut.tempPath;
					if (blended) {
						// Load re-reads the file now, so an edited LUT is picked up and a bad one reports its error below.
						lut.blendCache.insert_or_assign(lut.tempPath, LUT::LoadLutFile(lut.tempPath));
						SceneBlend blend;
						blend.states.push_back({ { "value", { { "Path", lut.tempPath } } }, { "weight", 1.f } });
						value = blend;
					}
					const SceneSettingsManager::EntryValueUpdate update{ *index, std::move(value) };
					manager->UpdateContextEntryValues(context, { &update, 1 });
				}
			}
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!isLive(entryIndex));
		if (Util::Button(T("feature.post_processing.lut.clear", "Clear")))
			manager->RemoveContextSetting(context, *entryIndex);
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		ImGui::EndGroup();
		if (!allowed)
			Util::AddTooltip(T("feature.post_processing.lut.scene_unavailable_tooltip", "This scene cannot set a LUT."),
				Util::kTooltipWhenDisabled);
		else if (blended)
			Util::AddTooltip(T("feature.post_processing.lut.scene_blend_tooltip",
				"This scene's LUT fades in and out with the scene. The base LUT fills the rest."));
		if (!lut.errMsg.empty()) {
			ImGui::SameLine();
			Util::Text::Error("%s", lut.errMsg.c_str());
		}

		// Remove/Add above can shift indices, so the texture line re-resolves rather than reusing entryIndex.
		entryIndex = findEntry();
		const auto entries = manager->GetContextEntries(context);
		const auto* entry = entryIndex && *entryIndex < entries.size() ? &entries[*entryIndex] : nullptr;
		const auto entryPath = entry && !entry->deleted ? EntryLutPath(entry->value) : std::string{};
		if (!entryPath.empty()) {
			ImGui::Text(T("feature.post_processing.lut.scene_texture", "Scene Texture: %s"), entryPath.c_str());
			if (const auto cached = lut.blendCache.find(entryPath); cached != lut.blendCache.end() && !cached->second.error.empty())
				Util::Text::Error("%s", cached->second.error.c_str());
		} else
			ImGui::TextDisabled("%s", T("feature.post_processing.lut.scene_texture_inherited", "Scene Texture: inherited"));
	}
}

namespace CustomSceneControls
{
	bool DrawLutSceneControls(LUT& lut)
	{
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		if (!scene || scene->baseline)
			return false;
		DrawLutContextControls(lut, scene->contextId);
		return true;
	}

	std::pair<std::string, std::string> GetLutPage(const LUT& lut)
	{
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		if (!scene || scene->baseline)
			return { {}, lut.settings.LutPath };

		const auto& context = scene->contextId;
		auto key = std::format("{}|{}|{:X}|{}|{}", static_cast<int>(context.type), static_cast<int>(context.period),
			context.weatherId, static_cast<int>(context.locationType), context.locationFormKey);

		auto* manager = SceneSettingsManager::GetSingleton();
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(context);
		const auto& setting = IsAllowed(rules, kLutPathSetting) ? kLutPathSetting : kLutBlendSetting;
		const auto index = manager->FindContextUserEntry(context, setting.featureShortName, setting.settingPath, setting.settingKey);
		const auto entries = manager->GetContextEntries(context);
		std::string path;
		if (index && *index < entries.size() && !entries[*index].deleted)
			path = EntryLutPath(entries[*index].value);
		return { std::move(key), std::move(path) };
	}

	void RecordLutBaselineEdit(const LUT& lut)
	{
		SceneSettingsManager::GetSingleton()->RecordBaselineEdit(kLutPathSetting, lut.settings.LutPath);
	}
}
