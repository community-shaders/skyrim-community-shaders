#include "CustomSceneControls.h"

#include "SceneSettingsContextRules.h"
#include "SceneSettingsManager.h"
#include "SceneWidgetInterceptor.h"

namespace CustomSceneControls
{
	bool IsEditingScene()
	{
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		return scene && !scene->baseline;
	}

	std::optional<float> GetSceneFloat(const SceneSettingsManager::SettingIdentity& setting)
	{
		if (!IsEditingScene())
			return std::nullopt;

		const auto& context = SceneWidgetInterceptor::GetArmedContext()->contextId;
		const SceneSettingsManager::SettingEntry* supplier = nullptr;
		for (const auto& entry : SceneSettingsManager::GetSingleton()->GetContextEntries(context)) {
			if (entry.paused || entry.featureShortName != setting.featureShortName || entry.settingPath != setting.settingPath ||
				entry.settingKey != setting.settingKey || !SceneSettingsContextRules::EntryBelongsToContext(entry, context))
				continue;
			// The user's entry outranks a preset's, and the preset discovered last outranks the others.
			if (!supplier || supplier->source != SceneSettingsManager::EntrySource::User)
				supplier = &entry;
		}
		return supplier && !supplier->deleted && supplier->value.is_number() ? std::optional{ supplier->value.get<float>() } : std::nullopt;
	}

	void SetSceneFloats(std::span<const FloatSetting> values)
	{
		if (!IsEditingScene())
			return;

		// Copied: the writes below reapply the scene, and nothing here may depend on the armed page after that.
		const auto context = SceneWidgetInterceptor::GetArmedContext()->contextId;
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto find = [&](const SceneSettingsManager::SettingIdentity& setting) {
			return manager->FindContextUserEntry(context, setting.featureShortName, setting.settingPath, setting.settingKey);
		};

		for (const auto& [setting, value] : values) {
			if (const auto index = find(setting)) {
				const auto& entry = manager->GetContextEntries(context)[*index];
				const bool paused = entry.paused;
				if (entry.deleted)
					manager->ClearContextTombstone(context, setting.featureShortName, setting.settingPath, setting.settingKey);
				else if (paused)
					manager->TogglePauseContextEntry(context, *index);
			}
			if (!find(setting))
				manager->AddContextSetting(context, setting.featureShortName, setting.settingPath, setting.settingKey, true);
		}

		// Adding and clearing renumber the entries, so the indices are only read once all of them exist.
		std::vector<SceneSettingsManager::EntryValueUpdate> updates;
		for (const auto& [setting, value] : values)
			if (const auto index = find(setting))
				updates.push_back({ *index, value });
		manager->UpdateContextEntryValues(context, updates);
	}

	void RecordBaselineFloats(std::span<const FloatSetting> values)
	{
		for (const auto& [setting, value] : values)
			SceneSettingsManager::GetSingleton()->RecordBaselineEdit(setting, value);
	}
}
