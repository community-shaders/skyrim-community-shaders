#pragma once

#include "PostProcessFeature.h"

struct HistogramAutoExposure : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Histogram Auto Exposure"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.histogram_auto_exposure.name", "Histogram Auto Exposure"); }
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.histogram_auto_exposure.description",
			"Auto exposure and eye adaptation method that uses a histogram to calculate average screen brightness. Expects HDR linear RGB inputs.");
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }
	virtual bool IsActive() const override;

	struct Settings
	{
		float ExposureCompensation = 0.f;

		// auto exposure
		float2 AdaptationRange = { -2.f, 6.f };  // Scene EV100: L = 2^(EV100 - 3) cd/m^2, K = 12.5.
		float2 AdaptArea = { .6f, .6f };

		float AdaptSpeed = 1.5f;

		// purkinje
		float PurkinjeStartEV = 1.5f;  // Scene EV100 before exposure, same calibration as AdaptationRange.
		float PurkinjeMaxEV = -1.f;    // Scene EV100 before exposure.
		float PurkinjeStrength = 0.f;
	} settings;

	struct alignas(16) AutoExposureCB
	{
		float2 AdaptArea;
		float2 AdaptationRange;
		float AdaptLerp;
		float ExposureCompensation;
		float PurkinjeStartEV;
		float PurkinjeMaxEV;
		float PurkinjeStrength;
		float ExposureTarget;  // Metered luminance after exposure, before tone mapping.

		float pad[2];
	};
	static_assert(sizeof(AutoExposureCB) == 48);
	static_assert(offsetof(AutoExposureCB, ExposureTarget) == 36);

	/** @brief a_reset: the adaptation takes the measured value at once this frame. */
	AutoExposureCB Constants(bool a_reset) const;

	/** @brief CS_Histogram's group counts for an input a_width by a_height. */
	static std::array<uint32_t, 2> HistogramGroups(uint a_width, uint a_height);

	virtual void OnShadersRecompiled() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	void DrawCameraExposureReadout();

	// From the pass's readbacks.
	std::array<uint32_t, 256> histogramData = {};
	float meteredLuminance = 0.18f;  // the adapted scene luminance
	bool restartRequested = false;   // the pass takes it and restarts the adaptation
	int64_t adaptationReadbackFrame = -1;

	struct ExposureParameters
	{
		float2 LuminanceRange;
		float CompensationEV = 0.0f;
		float ExposureAtISO100 = 1.0f;
		float ExposureTarget = 0.18f;
	};
	ExposureParameters GetExposureParameters() const;
	/// Last completed GPU metering result; never waits for the GPU.
	float GetPreExposure() const;
};
