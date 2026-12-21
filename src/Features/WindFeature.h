#pragma once

#include "Feature.h"

/**
 * @brief Settings page for the shared Wind service (src/Wind.h).
 *
 * The service itself runs regardless of this page; it publishes the wind direction, storminess and gusts that grass, trees
 * and precipitation read. This page holds the settings that belong to the shared wind rather than to one consumer: how
 * often gusts come, and how strongly gusts push snow and rain.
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
		return { T("feature.wind.description", "Shared wind for grass, trees, snow and rain, and gusts for grass, snow and rain."), {} };
	}

	struct Settings
	{
		bool Enabled = true;
		// How often gusts come: 1 = a chance of a gust about every 14 seconds, 2 = twice as often.
		float GustFrequency = 1.0f;
		// Snow and rain are pushed along the wind by the gust: 1 = about 1500 world units per second at a full gust. 0 = off.
		float PrecipitationGust = 1.0f;
		// Storm wind shifts (Wind::ShiftTuning): wander, gust turns and lulls in rain and windy snow.
		bool Shifts = true;
		float Turbulence = 1.0f;
		float TurnChance = 1.0f;
		float MaxAngle = 110.0f;
		float SnapMix = 0.3f;
		float Lulls = 1.0f;
		float Smoothing = 0.2f;  // seconds; short so the grass around the player stays in step with the snow
	};

	Settings settings;

	virtual void DrawSettings() override;
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Snow and rain gust strength, clamped, or 0 when the page is off or disabled. */
	[[nodiscard]] float GetPrecipitationGust() const;

	/** @brief True when storm wind shifts are on (the page is loaded and enabled, and Shifts is on). */
	[[nodiscard]] bool ShiftsActive() const { return loaded && settings.Enabled && settings.Shifts; }

private:
	void ApplySettings();
};
