#include "ENBAdaptation.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../SettingManager.h"
#include "Features/Effects11.h"
#include "Globals.h"

namespace
{
	constexpr float kSunMaskMarginRadians = DirectX::XMConvertToRadians(0.75f);
}

void ENBAdaptation::Unload()
{
	hasHistory = false;
	EffectBase::Unload();
}

ENBAdaptation::SunMaskCB ENBAdaptation::SunMaskConstants() const
{
	SunMaskCB constants{};
	const auto& frame = Snapshot::FrameCamera::Post();
	constants.CameraViewProj = frame.GetCameraViewProj();
	constants.CameraViewProjInverse = frame.GetCameraViewProjInverse();
	// The image covers the whole target.
	constants.DynamicResolution = float4{ 1.0f, 1.0f, 1.0f, 1.0f };
	// No pixel is nearer the sun than a cosine above 1: the shader returns every pixel as it is.
	constants.SunDirection = float4{ 0.0f, 0.0f, 1.0f, 0.0f };
	constants.MaskParams = float4{ 2.0f, 0.0f, 0.0f, 0.0f };

	auto& settingManager = SettingManager::GetSingleton();
	const auto& effects11 = globals::features::effects11;
	if (!effects11.enableEffect || !settingManager.GetValue<bool>("EnableProceduralSun", "EFFECT"))
		return constants;

	// Adaptation runs after the world pass, so gate on an exterior sky rather than State::inWorld
	const auto& game = Effects11::FrameBlock();
	if (!Snapshot::Core().fullSky || !game.sunPlaced || game.sunVisibility <= 0.0f)
		return constants;

	const auto sunDirection = game.sunDirection;
	const float maskAngle = effects11.proceduralSunAngularRadius + kSunMaskMarginRadians;
	const float sampleAngle = maskAngle + kSunMaskMarginRadians;
	constants.SunDirection = float4{ sunDirection.x, sunDirection.y, sunDirection.z, 0.0f };
	constants.MaskParams = float4{ std::cos(maskAngle), std::cos(sampleAngle), std::sin(sampleAngle), 0.0f };
	return constants;
}

void ENBAdaptation::UpdateEffectVariables()
{
	auto& settingManager = SettingManager::GetSingleton();

	if (!idsCached) {
		idForceMinMax = settingManager.GetSettingID("ForceMinMaxValues", "ADAPTATION");
		idAdaptTime = settingManager.GetSettingID("AdaptationTime", "ADAPTATION");
		idAdaptMin = settingManager.GetSettingID("AdaptationMin", "ADAPTATION");
		idAdaptMax = settingManager.GetSettingID("AdaptationMax", "ADAPTATION");
		idAdaptSens = settingManager.GetSettingID("AdaptationSensitivity", "ADAPTATION");
		idsCached = true;
	}

	auto forceMinMaxValues = settingManager.GetValue<bool>(idForceMinMax);

	float adaptationTime = settingManager.GetValue<float>(idAdaptTime);
	float deltaTime = Snapshot::VisualDelta();

	float4 adaptationParameters{};
	adaptationParameters.x = !forceMinMaxValues ? 0.0f : settingManager.GetValue<float>(idAdaptMin);
	adaptationParameters.y = !forceMinMaxValues ? 65535.0f : settingManager.GetValue<float>(idAdaptMax);
	adaptationParameters.z = settingManager.GetValue<float>(idAdaptSens);
	adaptationParameters.w = hasHistory && adaptationTime > 0.0f ? std::clamp(deltaTime / adaptationTime, 0.0f, 1.0f) : 1.0f;

	SetVectorVariable("AdaptationParameters", &adaptationParameters, sizeof(adaptationParameters));
}
