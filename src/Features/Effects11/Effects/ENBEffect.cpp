#include "ENBEffect.h"

#include "../SettingManager.h"
#include "Features/Effects11.h"

void ENBEffect::UpdateEffectVariables()
{
	float4 params01[7]{};

	const auto& frame = Effects11::FrameBlock();
	const auto& data = frame.imageSpace;
	auto& baseData = data.baseData;

	auto& modAmount = data.modAmount;
	auto& modData = data.modData;

	params01[2].x = baseData.hdr.receiveBloomThreshold;
	params01[2].y = baseData.hdr.white * frame.reinhardWhiteScale;

	params01[3].x = baseData.cinematic.saturation;
	params01[3].z = baseData.cinematic.contrast;
	params01[3].w = baseData.cinematic.brightness;

	params01[4] = float4{ baseData.tint.color.red,
		baseData.tint.color.green,
		baseData.tint.color.blue,
		baseData.tint.amount };

	params01[5] = float4{ modData.data[RE::ImageSpaceModData::kFadeR] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeG] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeB] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeAmount] * modAmount };

	params01[6] = float4{ 1, 1, 1, 1 };

	SetVectorVariable("Params01", &params01, sizeof(params01));

	auto& settingManager = SettingManager::GetSingleton();
	float4 enbParams01{};
	enbParams01.x = settingManager.GetInterpolatedTimeOfDayValue("Amount", "BLOOM");
	enbParams01.y = settingManager.GetInterpolatedTimeOfDayValue("Amount", "LENS");

	SetVectorVariable("ENBParams01", &enbParams01, sizeof(enbParams01));
}
