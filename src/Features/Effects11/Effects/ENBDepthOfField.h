#pragma once

#include "ExtendedEffect.h"

class ENBDepthOfField : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbdepthoffield.fx"; }

	/** @brief Loads the effect, resets focus history and caches the image technique used when no UIName technique exists. */
	virtual bool Apply() override;
	virtual void Execute() override;
	virtual void UpdateEffectVariables() override;

	/** @brief This frame's aperture texture for other effects, or null if DOF did not run this frame. */
	ID3D11ShaderResourceView* GetApertureSRV() const;

	/** @brief The chain Execute runs: the selected UIName technique, or the fallback when the effect has none. */
	std::string GetChainTechnique() const;

	/** @brief Marks which helpers wrote their history, as Execute does, after a frame the ORG FX runtime rendered. */
	void MarkHistoryValid(bool a_aperture, bool a_focus)
	{
		apertureValid = a_aperture;
		focusValid = a_focus;
	}

protected:
	void CreateEffectTextures() override;

private:
	uint32_t idApertureTime = 0xFFFFFFFF;
	uint32_t idFocusingTime = 0xFFFFFFFF;
	uint32_t idEnableAdaptation = 0xFFFFFFFF;
	bool idsCached = false;
	bool apertureValid = false;
	bool focusValid = false;
	std::string fallbackTechnique;

	ID3D11ShaderResourceView* apertureSRV = nullptr;
	uint32_t apertureFrame = UINT32_MAX;
	bool swapHistory = false;
};
