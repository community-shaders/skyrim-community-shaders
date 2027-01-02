#pragma once

#include <optional>
#include <span>

#include "SceneSettingsManager.h"

/// Scene authoring for settings whose feature UI the widget interceptor cannot bind.
namespace CustomSceneControls
{
	/// One float setting and the value a preset button gives it.
	struct FloatSetting
	{
		SceneSettingsManager::SettingIdentity setting;
		float value = 0.0f;
	};

	/** @brief Whether the page being drawn edits a scene layer rather than the feature's own values. */
	bool IsEditingScene();

	/** @brief The value the armed scene page itself supplies for a setting, or nullopt when it supplies none. */
	std::optional<float> GetSceneFloat(const SceneSettingsManager::SettingIdentity& setting);

	/** @brief Writes every value into the armed scene page as the user's own entries, creating, restoring or resuming them as needed. */
	void SetSceneFloats(std::span<const FloatSetting> values);

	/** @brief Main-menu preset buttons bypass the widget interceptor, so report their values like intercepted edits. */
	void RecordBaselineFloats(std::span<const FloatSetting> values);
}
