#pragma once

#include "Feature.h"

/**
 * @brief Settings page for the shared Wind service (src/Wind.h).
 *
 * The service itself runs regardless of this page; it publishes the wind direction, storminess and gusts that grass
 * and trees read. This page holds the settings that belong to the shared wind rather than to one consumer.
 */
struct WindFeature : Feature
{
	virtual inline std::string GetName() override { return "Wind"; }
	virtual std::string GetDisplayName() override { return T("feature.wind.name", "Wind"); }
	virtual inline std::string GetShortName() override { return "Wind"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual bool IsCore() const override { return true; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.wind.description", "Shared wind for grass and trees, and gusts for grass."), {} };
	}

	struct Settings
	{
		// How often gusts come: 1 = a chance of a gust about every 14 seconds, 2 = twice as often.
		float GustFrequency = 1.0f;
	};

	Settings settings;

	virtual void DrawSettings() override;
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

private:
	void ApplySettings();
};
