#pragma once

#include "Feature.h"
#include "Utils/Setting.h"

/**
* @brief Shortens the time from a mouse or stick move to the picture that shows it. Two parts, always on for players:
* - Early poll (UpdateChain.h): the engine polls input late in an update, so the next update is the first to use it. The poll moves to
*   the start of the player's update, which saves one update.
* - Late look (LateLook.h): CS turns the camera by the look input itself, and each render adds the input read since.
*/
struct CameraLatencyFix : Feature
{
	CameraLatencyFix();

	virtual inline std::string GetName() override { return "Camera Latency Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.camera_latency_fix.name", "Camera Latency Fix"); }
	virtual inline std::string GetShortName() override { return "CameraLatencyFix"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.camera_latency_fix.description", "Shows mouse and gamepad look sooner. Reads input earlier in each game update and turns each rendered frame by the look input the game has not shown yet."),
			{ T("feature.camera_latency_fix.key_feature_1", "Early input poll: one game update less look latency"),
				T("feature.camera_latency_fix.key_feature_2", "Late look: the view follows the mouse at the render rate"),
				T("feature.camera_latency_fix.key_feature_3", "Third-person camera turning free of the character, for True Directional Movement") } };
	}

	virtual bool IsCore() const override { return true; }
	/** @brief Without it the view turns at the game's update rate, below the render rate, which looks like stutter. */
	virtual bool IsAlwaysEnabled() const override { return true; }
	virtual BootToggleLock GetBootToggleLock() const override;

	virtual void DrawSettings() override;
	/** @brief Late look's switch, for the Developer page. */
	void DrawDeveloperOptions();

	virtual void PostPostLoad() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	struct Settings
	{
		CS::Setting<bool> UnlockThirdPersonYaw = false;  // late look: third person's yaw input turns the camera alone (always with TDM)
		CS::Setting<bool> RawInput = true;               // off: the input thread reads the DirectInput mouse at 1 kHz
	} settings;

	// Developer Mode only. It is no part of Settings, so no settings file, preset or scene rule can turn it off.
	CS::Setting<bool> lateLook = true;

	/** @brief The input tap, the early poll and late look are in. They go in together at load, or not at all. Any thread. */
	bool hooksInstalled = false;
};
