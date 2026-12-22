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

	/** @brief Whether snow and rain take an added drift: a setting asks for one, or one has built up. */
	[[nodiscard]] bool DriftsPrecipitation() const { return PrecipitationActive() || hasDrift; }

	/**
	 * @brief Adds the shared wind's drift to a snow or rain emitter's values: the difference between our wind and the engine's, plus
	 * the gust push, integrated over game time. Render thread.
	 * @param a_rain True for rain, false for snow.
	 * @param a_windVelocity The emitter's own wind, as the engine set it.
	 * @param a_compositeOffset The emitter's scroll offset. Wraps at a_cubeSize.
	 * @param a_frameVelocity The emitter's movement in the frame, the rain streaks' direction.
	 */
	void DriftPrecipitation(bool a_rain, const RE::NiPoint3& a_windVelocity, float a_cubeSize, RE::NiPoint3& a_compositeOffset, RE::NiPoint3& a_frameVelocity);

	/**
	 * @brief Advances the drift of the snow or rain to this render's game time and returns its velocity, world units per game second.
	 * More calls at one time change nothing. Render thread.
	 * @param a_rain True for rain, false for snow.
	 * @param a_windVelocity The emitter's own wind, as the engine set it.
	 */
	float2 StepPrecipitationDrift(bool a_rain, const RE::NiPoint3& a_windVelocity);

private:
	void ApplySettings();
	[[nodiscard]] bool PrecipitationActive() const { return GetPrecipitationGust() > 0.0f || ShiftsActive(); }

	struct Drift
	{
		double time = -1.0;  // Wind::GetSeconds() at the last step
		float2 velocity{};   // world units per game second, x and y
		double total[2]{};
	};
	Drift drifts[2];  // snow, rain
	// An offset that has built up stays applied when the settings are turned off, so the snow and rain pattern does not jump.
	bool hasDrift = false;
};
