#pragma once

#include "Utils/Setting.h"

/**
* @brief The feature's settings, menu and lifecycle. The GPU work is ORGNewFeature's.
*
* This example scales the saturation of the finished world colour, before the water is drawn.
*/
struct NewFeature : Feature
{
public:
	/** @brief Binds the settings, so the render graph's frame revisions carry them. */
	NewFeature();

	virtual inline std::string GetName() override { return "New Feature"; }
	virtual std::string GetDisplayName() override { return T("feature.new_feature.name", "New Feature"); }
	virtual inline std::string GetShortName() override { return "NewFeature"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.new_feature.description", "Scales the colour saturation of the world."),
			{ T("feature.new_feature.key_feature_1", "Runs before the water, so the interface keeps its colours") } };
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	/** @brief Draws the settings. In native mode the menu runs on the render thread. */
	virtual void DrawSettings() override;
	/** @brief Sets the graph port up. */
	virtual void SetupResources() override;
	/** @brief Registers the feature's part of the diagnostic capture. */
	virtual void PostPostLoad() override;

	/** @brief Why the feature draws or not, for a diagnostic capture. Render thread. */
	std::string DescribeState() const;

	struct Settings
	{
		CS::Setting<bool> Enabled = true;
		CS::Setting<float> Saturation = 1.0f;
	} settings;
};
