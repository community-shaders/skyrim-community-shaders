#pragma once

#include "ExtendedEffect.h"

class ENBAdaptation : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbadaptation.fx"; }

	virtual void Unload() override;
	virtual void UpdateEffectVariables() override;

	/** @brief Whether the ORG FX runtime ran the Draw technique, whose output the next frame adapts from. */
	void MarkHistoryValid(bool a_written) { hasHistory = a_written; }

	/** @brief Mirrors SunMaskConstants in AdaptationSunMaskPS.hlsl, which reads the matrices' rows. */
	struct alignas(16) SunMaskCB
	{
		Matrix CameraViewProj;
		Matrix CameraViewProjInverse;
		float4 SunDirection;
		float4 DynamicResolution;
		float4 MaskParams;
	};

	/** @brief The side of the sun mask's square texture, that of the smallest downsampled frame it reads. */
	static constexpr uint32_t kSunMaskSize = 256;

	/** @brief This frame's constants. Without a [PROCEDURALSUN] disc to mask, the mask leaves every pixel as it is. */
	SunMaskCB SunMaskConstants() const;

private:
	bool hasHistory = false;

	uint32_t idForceMinMax = 0xFFFFFFFF;
	uint32_t idAdaptTime = 0xFFFFFFFF;
	uint32_t idAdaptMin = 0xFFFFFFFF;
	uint32_t idAdaptMax = 0xFFFFFFFF;
	uint32_t idAdaptSens = 0xFFFFFFFF;
	bool idsCached = false;
};
