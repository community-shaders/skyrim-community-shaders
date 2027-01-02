#pragma once

#include "PostProcessFeature.h"

#include "Utils/Setting.h"

#include <array>

struct CODBloom : public PostProcessFeature
{
	CODBloom();

	virtual inline std::string GetType() const override { return "COD Bloom"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.codbloom.name", "COD Bloom"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.codbloom.description", "Bloom effect used in Call of Duty: Advanced Warfare. Expect HDR linear RGB inputs."); }

	constexpr static size_t s_BloomMips = 9;

	struct Settings
	{
		// bloom & lens
		float Threshold = 0.f;  // Scene EV100: 0 EV100 = 0.125 cd/m^2, K = 12.5, before exposure.
		float UpsampleRadius = 5.f;
		float BlendFactor = .01f;
		// Its used mip count sets the pass count. The render graph follows that count, not the factors (UsedMipsFor).
		CS::Setting<std::array<float, s_BloomMips - 1>> MipBlendFactor = std::array<float, s_BloomMips - 1>{ 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 0.f };
	} settings;

	struct alignas(16) BloomCB
	{
		// threshold
		float Threshold;
		// upsample
		float UpsampleRadius;
		float UpsampleMult;  // in composite: bloom mult
		float CurrentMipMult;
	};

	/**
	 * @brief The constants of one pass: the threshold pass's (a_mip 0; the downsamples read none), or the
	 * upsample's that accumulates into mip a_mip (1 to a_usedMips - 2). a_usedMips is the chain's run mip count.
	 */
	BloomCB Constants(int a_mip, int a_usedMips) const;

	/** @brief The mips the chain runs for a_factors, the blend factors: one fewer when the last mip's blend leaves the result unchanged. */
	static int UsedMipsFor(const std::array<float, s_BloomMips - 1>& a_factors);

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
};
