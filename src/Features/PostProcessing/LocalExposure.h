#pragma once

#include "PostProcessFeature.h"

/// Local Exposure
/// Separates scene luminance into an edge-aware base layer and a detail layer.
/// Luminance analysis leaves scene color unchanged; Composite resolves the base
/// layer and applies the local adjustment with the current global exposure.
struct LocalExposure : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Local Exposure"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.local_exposure.name", "Local Exposure"); }
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.local_exposure.description",
			"Local Exposure balances bright and dark regions while retaining edge detail. Its luminance analysis is combined with Auto Exposure in the Composite pass.");
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct Settings
	{
		float Exposure = 0.7f;
		float Strength = 1.0f;
		float HighlightContrast = 0.75f;
		float ShadowContrast = 0.8f;
		float DetailStrength = 1.0f;
		float BaseBlend = 0.6f;
		float BlurredLuminanceKernelSize = 50.0f;
		float MiddleGreyBias = 0.0f;
		float HighlightThreshold = 1.0f;
		float ShadowThreshold = 1.0f;
		float HighlightThresholdStrength = 1.0f;
		float ShadowThresholdStrength = 1.0f;
	} settings;

	// Constant buffer shared by luminance analysis and Composite.
	struct alignas(16) LocalExposureCB
	{
		float ManualExposure;
		float Strength;
		float HighlightContrast;
		float ShadowContrast;

		float DetailStrength;
		float BaseBlend;
		float BlurRadius;
		float MiddleGreyBias;

		float HighlightThreshold;
		float ShadowThreshold;
		float HighlightThresholdStrength;
		float ShadowThresholdStrength;

		uint InputWidth;
		uint InputHeight;
		uint BlurredWidth;
		uint BlurredHeight;

		float LogLuminanceMin;
		float LogLuminanceMax;
		float Padding1[2];
	};
	static_assert(sizeof(LocalExposureCB) == 80 && offsetof(LocalExposureCB, LogLuminanceMax) == 68, "LocalExposure/common.hlsli's LocalExposureConstants has this layout");

	/**
	 * @brief The constants, latched by the pass (Passes/LocalExposure.cpp).
	 * @param a_inputWidth, a_inputHeight The scene image's size.
	 * @param a_blurWidth, a_blurHeight The blurred luminance's size.
	 */
	LocalExposureCB Constants(uint a_inputWidth, uint a_inputHeight, uint a_blurWidth, uint a_blurHeight) const;

	static constexpr uint s_MaxMips = 10;
	static constexpr uint s_BlurMip = 5;
	static constexpr uint s_MaxBlurRadius = 64;
	static constexpr uint s_GridDepth = 32;
	static constexpr uint s_GridTileSize = 64;

	/** @brief The log-luminance pyramid's mip count for a scene a_width by a_height. */
	static uint MipCount(uint a_width, uint a_height);

	/** @brief The pyramid level the broad blur reads, for a pyramid of a_mips levels. */
	static uint BlurMip(uint a_mips) { return std::min(s_BlurMip, a_mips - 1); }

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	virtual void DrawSettings() override;
};
