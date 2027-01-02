#pragma once

#include "ExtendedEffect.h"

class ENBEffect : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbeffect.fx"; }
	virtual bool IsRequired() const override { return true; }

	virtual void UpdateEffectVariables() override;
};
