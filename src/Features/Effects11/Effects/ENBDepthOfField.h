#pragma once

#include "ExtendedEffect.h"

class ENBDepthOfField : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbdepthoffield.fx"; }

	/** @brief Loads the effect, resets focus history and caches the image technique used when no UIName technique exists. */
	virtual bool Apply() override;
	virtual void UpdateEffectVariables() override;

	/** @brief The chain that runs: the selected UIName technique, or the fallback when the effect has none. */
	std::string GetChainTechnique() const;

	/** @brief Which helper techniques the ORG FX runtime ran this frame. The next frame blends with their history. */
	void MarkHistoryValid(bool a_aperture, bool a_focus)
	{
		apertureValid = a_aperture;
		focusValid = a_focus;
	}

private:
	uint32_t idApertureTime = 0xFFFFFFFF;
	uint32_t idFocusingTime = 0xFFFFFFFF;
	bool idsCached = false;
	bool apertureValid = false;
	bool focusValid = false;
	std::string fallbackTechnique;
};
