#pragma once

#include "PostProcessFeature.h"

struct Vignette : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Vignette"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.vignette.name", "Vignette"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.vignette.description", "Simulates natural vignetting caused by angled rays hitting the film or sensor array."); }

	struct Settings
	{
		float FocalLength = 1.f;
		float Anamorphism = 1.f;
		float Power = 3.f;
	} settings;

	struct alignas(16) VignetteCB
	{
		Settings settings;
		float AspectRatio;

		float2 RcpDynRes;
		float pad[2];
	};

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	/**
	 * @brief This frame's constants for a pass of a_res pixels: the settings, with the focal length from Cinematic Camera
	 * while it drives the lens. The ORG chain latches them (Passes/Vignette.cpp).
	 */
	VignetteCB Constants(float2 a_res) const;
};
