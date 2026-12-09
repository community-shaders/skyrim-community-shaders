#pragma once

#include "Feature.h"
#include "Utils/Setting.h"

/**
* @brief Camera Latency Fix (decision 278): shortens the time from a mouse or stick move to the picture that shows it.
*
* Two parts, each with its own toggle:
* - Early poll (every mode): the engine polls input late in an update, so the next update reads it and its camera shows it one update
*   later still. The poll moves to the start of the player's update, which saves one update (CameraLatencyFix/UpdateChain.h).
* - Late look (native only): each render turns the snapshot's camera by the look input the game has not shown yet, with the game's
*   own gains and limits (CameraLatencyFix/LateLook.h). The game consumes the same input, so the next snapshot lands where the view is.
*
* Native mode reads the mouse and gamepad on the input thread (Input/InputThread.h). Its mouse source is a setting: Raw Input (default)
* or the game's DirectInput mouse read by the thread at 1 kHz.
*
* Notes: docs/development/plans/rel-camfix.md; the engine's chain: rel-enginelat.md.
*/
struct CameraLatencyFix : Feature
{
	/** @brief Binds the settings the game and render sides read. */
	CameraLatencyFix();

	virtual inline std::string GetName() override { return "Camera Latency Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.camera_latency_fix.name", "Camera Latency Fix"); }
	virtual inline std::string GetShortName() override { return "CameraLatencyFix"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.camera_latency_fix.description", "Shows mouse and gamepad look sooner. Reads input earlier in each game update and, with the native renderer, turns each rendered frame by the look input the game has not shown yet."),
			{ T("feature.camera_latency_fix.key_feature_1", "Early input poll: one game update less look latency in every mode"),
				T("feature.camera_latency_fix.key_feature_2", "Late look: the view follows the mouse at the render rate (native renderer)"),
				T("feature.camera_latency_fix.key_feature_3", "Turns itself off when another mod reshapes look input") } };
	}

	virtual bool IsCore() const override { return true; }

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief Installs the early poll, and in native the input tap and the look capture. Off in VR. */
	virtual void PostPostLoad() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	struct Settings
	{
		CS::Setting<bool> EarlyPoll = true;               // poll input at the start of the player's update
		CS::Setting<bool> LateLook = true;                // native: turn each render by the unconsumed look input
		CS::Setting<bool> AutoDisable = true;             // the residual monitor may turn late look off
		CS::Setting<float> MaxCorrectionDegrees = 30.0f;  // the most late look turns the view, for yaw and pitch each
		CS::Setting<bool> RawInput = true;                // native: the input thread reads the mouse with Raw Input; off, with DirectInput at 1 kHz
	} settings;
};
