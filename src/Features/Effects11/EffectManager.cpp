#include "EffectManager.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "D3D11StateBackup.h"
#include "Editor/Effects11Editor.h"
#include "Features/Effects11.h"
#include "Features/RainRefraction.h"
#include "Globals.h"
#include "Menu.h"
#include "Overlays/PresetOverlays.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include "ORG/ORGFxRuntime.h"
#include "PresetManager.h"
#include "SettingManager.h"
#include "TextureManager.h"
#include "Utils/Logging.h"
#include "Utils/ThreadSide.h"
#include "WeatherManager.h"

#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <vector>

namespace
{
	using namespace Effects11Util;

	constexpr float kNeutralLuminance[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

	/** @brief The target ImageSpaceEffectHDR::Render last wrote adapted luminance to, replaying its downsample walk. */
	std::optional<RE::RENDER_TARGET> GetEngineAdaptedLuminanceTarget()
	{
		// The render target manager is stored inline at this relocation.
		static REL::Relocation<RE::BSGraphics::RenderTargetManager*> renderTargetManager{ REL::RelocationID(524970, 411451) };
		static REL::Relocation<int32_t*> luminanceSwap{ REL::RelocationID(528109, 415054) };
		// Render walks down from kHDR_DOWNSAMPLE0 in quarter steps until it reaches finalSize
		const uint32_t finalSize = Effects11::FrameBlock().multipleLuminanceReferences ? 2 : 1;
#if defined(SKYRIM_CROSS_VR) || defined(ENABLE_SKYRIM_AE)
		const auto& source = renderTargetManager->GetRenderTargetProperties(RE::RENDER_TARGETS::kHDR_DOWNSAMPLE0);
#else
		const auto& source = renderTargetManager->GetRenderTargetProperties(RE::RENDER_TARGETS::kHDR_DOWNSAMPLE0);
#endif
		uint32_t width = source.width;
		uint32_t height = source.height;
		int32_t target = RE::RENDER_TARGETS::kHDR_DOWNSAMPLE0;
		while (finalSize < width || finalSize < height) {
			width = std::max((width + 3) / 4, finalSize);
			height = std::max((height + 3) / 4, finalSize);
			++target;
		}

		// The final level ping-pongs with the target two slots up; the swap selects the one written last
		const int32_t swap = *luminanceSwap;
		if (swap != 0 && swap != 1)
			return std::nullopt;
		target += 2 * swap;
		if (target > RE::RENDER_TARGETS::kHDR_DOWNSAMPLE13)
			return std::nullopt;
		return static_cast<RE::RENDER_TARGET>(target);
	}
}

EffectManager& EffectManager::GetSingleton()
{
	static EffectManager instance;
	return instance;
}

uint32_t EffectManager::GetFailedEffectCount() const
{
	uint32_t count = 0;
	const Effect* allEffects[] = { &enbDepthOfField, &enbBloom, &enbLens, &enbAdaptation, &enbEffect, &enbEffectPostPass };
	for (const auto* effect : allEffects)
		if (effect->IsFilePresent() && !effect->GetErrors().empty())
			count++;
	return count;
}

std::vector<std::string> EffectManager::GetAllErrors() const
{
	std::vector<std::string> result;
	const Effect* allEffects[] = { &enbDepthOfField, &enbBloom, &enbLens, &enbAdaptation, &enbEffect, &enbEffectPostPass };
	for (const auto* effect : allEffects)
		if (effect->IsFilePresent() && !effect->GetErrors().empty())
			for (const auto& err : effect->GetErrors())
				result.push_back(fmt::format("{}: {}", effect->GetName(), err));
	return result;
}

void EffectManager::Initialize()
{
	TextureManager::GetSingleton().Initialize();
	RegisterSettings();
	SettingManager::GetSingleton().Load();
	CreateCommonResources();
	Apply();

	// Verify all critical common resources are initialized correctly
	struct ResourceCheck
	{
		const void* resource;
		const char* name;
	};

	const ResourceCheck checks[] = {
		{ quadVertexBuffer.get(), "quadVertexBuffer" },
		{ inputLayout.get(), "inputLayout" },
		{ rasterizerState.get(), "rasterizerState" },
		{ blendState.get(), "blendState" },
		{ copyVertexShader.get(), "copyVertexShader" },
		{ copyPixelShader.get(), "copyPixelShader" },
		{ colorCorrectionComputeShader.get(), "colorCorrectionComputeShader" },
		{ colorCorrectionConstantBuffer.get(), "colorCorrectionConstantBuffer" },
		{ ditherConstantBuffer.get(), "ditherConstantBuffer" },
	};

	bool resourcesValid = true;
	for (const auto& [resource, name] : checks) {
		if (!resource) {
			logger::error("[EffectManager] {} failed to initialize", name);
			resourcesValid = false;
		}
	}

	if (!resourcesValid) {
		logger::error("[EffectManager] Initialization failed due to missing resources");
		initialized = false;
	} else {
		initialized = true;
	}
}

void EffectManager::LogPresetStatus() const
{
	auto& presetManager = PresetManager::GetSingleton();

	if (IsPresetLoaded()) {
		logger::info("[EFFECTS11] Preset loaded from '{}', settings from '{}'",
			presetManager.GetENBSeriesPath().string(),
			presetManager.GetENBSeriesIniPath().string());
		return;
	}

	// Effects11 stays inert without a preset, so make the reason findable
	if (!enbEffect.IsFilePresent()) {
		logger::warn("[EFFECTS11] No preset in use: '{}' not found", enbEffect.GetFilePath().string());
	} else {
		const auto& errors = enbEffect.GetErrors();
		logger::error("[EFFECTS11] No preset in use: '{}' failed to load: {}", enbEffect.GetFilePath().string(),
			errors.empty() ? "unknown error" : errors.back());
	}
}

void EffectManager::Apply()
{
	// Overlays must be read before compiling, since #define values are taken from them while preprocessing
	Overlays::Manager::GetSingleton().LoadFiles();
	Overlays::Manager::GetSingleton().ClearCompiledDefines();

	// The ORG FX runtime reads these effects' variables; it builds again from the reloaded effects.
	ORGFxRuntime::Get().Invalidate();

	if (auto& rainRefraction = globals::features::rainRefraction; rainRefraction.loaded)
		rainRefraction.LoadPresetRaindrops(PresetManager::GetSingleton().GetENBSeriesPath());

	enbDepthOfField.Apply();
	enbBloom.Apply();
	enbLens.Apply();
	enbAdaptation.Apply();
	enbEffect.Apply();
	enbEffectPostPass.Apply();

#ifdef ENABLE_ENB_EXTENDER
	for (auto* effect : AllEffects()) {
		if (effect->IsCompiled())
			effect->LoadWeatherData();
	}
#endif

	Overlays::Manager::GetSingleton().OnStoresLoaded();
	LogPresetStatus();
}

void EffectManager::Load()
{
	Overlays::Manager::GetSingleton().LoadFiles();
	for (auto* effect : AllEffects()) {
		effect->Load();
#ifdef ENABLE_ENB_EXTENDER
		if (effect->IsCompiled())
			effect->LoadWeatherData();
#endif
		effect->UpdateUIVariables();
	}
	Overlays::Manager::GetSingleton().OnStoresLoaded();
}

bool EffectManager::Save()
{
	bool ok = true;
	for (auto* effect : AllEffects())
		ok &= effect->Save();
	return ok;
}

void EffectManager::RegisterSettings()
{
	auto& settingManager = SettingManager::GetSingleton();

	settingManager.RegisterBoolSetting("UseEffect", "GLOBAL", false, false);

	settingManager.RegisterBoolSetting("UseOriginalPostProcessing", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableAdaptation", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableBloom", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableLens", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnablePostPassShader", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableProceduralSun", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableCloudShadows", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableCloudsScattering", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableImageBasedLighting", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableVolumetricRays", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableSunRays", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableMoonRays", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableDepthOfField", "EFFECT", false, false);
	settingManager.RegisterBoolSetting("EnableWater", "EFFECT", false, false);

	settingManager.RegisterFloatSetting("Brightness", "COLORCORRECTION", 1.0f, 0.0f, 10000.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("GammaCurve", "COLORCORRECTION", 1.0f, 1.0f, 2.2f, 0.01f, false);

	settingManager.RegisterBoolSetting("EnableMultipleWeathers", "WEATHER", false, false);
	settingManager.RegisterBoolSetting("EnableLocationWeather", "WEATHER", false, false);

	settingManager.RegisterFloatSetting("DawnDuration", "TIMEOFDAY", 2.0f, 0.1f, 6.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("SunriseTime", "TIMEOFDAY", 7.0f, 2.0f, 12.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("DayTime", "TIMEOFDAY", 13.0f, 0.0f, 24.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("SunsetTime", "TIMEOFDAY", 19.0f, 0.0f, 23.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("DuskDuration", "TIMEOFDAY", 2.0f, 0.1f, 6.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("NightTime", "TIMEOFDAY", 1.0f, 0.0f, 24.0f, 0.01f, false);

	settingManager.RegisterFloatSetting("AdaptationSensitivity", "ADAPTATION", 0.5f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("AdaptationTime", "ADAPTATION", 1.0f, 0.05f, 100.0f, 0.01f, false);
	settingManager.RegisterBoolSetting("ForceMinMaxValues", "ADAPTATION", false, false);
	settingManager.RegisterFloatSetting("AdaptationMin", "ADAPTATION", 0.1f, 0.0f, 65536.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("AdaptationMax", "ADAPTATION", 10.0f, 0.0f, 65536.0f, 0.01f, false);

	settingManager.RegisterFloatSetting("FocusingTime", "DEPTHOFFIELD", 1.0f, 0.1f, 10.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("ApertureTime", "DEPTHOFFIELD", 1.0f, 0.1f, 10.0f, 0.01f, false);

	settingManager.RegisterTimeOfDaySetting("Brightness", "WATER", 1.0f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("WavesAmplitude", "WATER", 1.0f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterFloatSetting("Muddiness", "WATER", 1.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("SunLightingMultiplier", "WATER", 0.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("SunSpecularMultiplier", "WATER", 1.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("FresnelMin", "WATER", 0.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("FresnelMax", "WATER", 1.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("FresnelMultiplier", "WATER", 1.0f, 0.0f, 4.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("ReflectionAmount", "WATER", 1.0f, 0.0f, 1.0f, 0.01f, false);

	settingManager.RegisterTimeOfDaySetting("Intensity", "FIRE", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Curve", "FIRE", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.SetSettingLegacyKey("Intensity", "FIRE", "FireIntensity");
	settingManager.SetSettingLegacyKey("Curve", "FIRE", "FireCurve");

	settingManager.RegisterTimeOfDaySetting("Amount", "BLOOM", 0.1f, 0.0f, 10.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("Amount", "LENS", 1.0f, 0.0f, 10.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("DirectLightingIntensity", "ENVIRONMENT", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("DirectLightingCurve", "ENVIRONMENT", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("DirectLightingDesaturation", "ENVIRONMENT", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("AmbientLightingIntensity", "ENVIRONMENT", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("AmbientLightingDesaturation", "ENVIRONMENT", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("PointLightingIntensity", "ENVIRONMENT", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("PointLightingCurve", "ENVIRONMENT", 1.0f, 0.1f, 4.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("PointLightingDesaturation", "ENVIRONMENT", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("DirectLightingColorFilter", "ENVIRONMENT", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("DirectLightingColorFilterAmount", "ENVIRONMENT", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("FogColorMultiplier", "ENVIRONMENT", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("FogColorCurve", "ENVIRONMENT", 1.0f, 0.0f, 8.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("FogAmountMultiplier", "ENVIRONMENT", 1.0f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("FogCurveMultiplier", "ENVIRONMENT", 1.0f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("FogColorFilter", "ENVIRONMENT", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("FogColorFilterAmount", "ENVIRONMENT", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("ColorPow", "ENVIRONMENT", 1.0f, 1.0f, 2.2f, 0.01f, true);

	settingManager.RegisterBoolSetting("DisableWrongSkyMath", "SKY", false, false);
	settingManager.RegisterBoolSetting("FixBlackCrush", "SKY", false, false);
	settingManager.RegisterTimeOfDaySetting("GradientIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GradientDesaturation", "SKY", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GradientTopIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GradientTopCurve", "SKY", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("GradientTopColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("GradientMiddleIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GradientMiddleCurve", "SKY", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("GradientMiddleColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("GradientHorizonIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GradientHorizonCurve", "SKY", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("GradientHorizonColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("CloudsIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsCurve", "SKY", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsDesaturation", "SKY", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsOpacity", "SKY", 1.0f, 0.0f, 5.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("CloudsColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("SunIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("SunDesaturation", "SKY", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("SunColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("MoonIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("MoonDesaturation", "SKY", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("MoonColorFilter", "SKY", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("MoonCurve", "SKY", 1.0f, 1.0f, 3.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("StarsIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("StarsCurve", "SKY", 1.0f, 1.0f, 4.0f, 0.01f, true);
	settingManager.RegisterBoolSetting("EnableAnimatedStars", "SKY", false, false);
	settingManager.RegisterFloatSetting("StarsAnimationTime", "SKY", 0.3f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("StarsAnimationDensity", "SKY", 10.0f, 0.0f, 10.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("StarsAnimationIntensity", "SKY", 10.0f, 0.0f, 10.0f, 0.01f, false);
	settingManager.RegisterTimeOfDaySetting("AuroraBorealisIntensity", "SKY", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("AuroraBorealisCurve", "SKY", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsVertexAlphaBoost", "SKY", 0.0f, 0.0f, 2.0f, 0.01f, true);
	settingManager.RegisterFloatSetting("CloudsEdgeClamp", "SKY", 0.5f, 0.05f, 8.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("CloudsEdgeIntensity", "SKY", 2.0f, 0.0f, 30000.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("CloudsEdgeFadeRange", "SKY", 1.0f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterTimeOfDaySetting("CloudsEdgeMoonMultiplier", "SKY", 2.0f, 0.0f, 100.0f, 0.01f, true);
	settingManager.RegisterBoolSetting("UseProceduralGradientWeights", "SKY", false, false);
	settingManager.RegisterTimeOfDaySetting("ProceduralGradientWeightCurve", "SKY", 4.0f, 1.0f, 32.0f, 0.01f, true);

	settingManager.RegisterFloatSetting("Size", "PROCEDURALSUN", 1.0f, 0.0f, 12.0f, 0.01f, false);
	settingManager.RegisterFloatSetting("EdgeSoftness", "PROCEDURALSUN", 0.4f, 0.0f, 1.0f, 0.01f, false);
	settingManager.RegisterTimeOfDaySetting("GlowIntensity", "PROCEDURALSUN", 0.4f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("GlowCurve", "PROCEDURALSUN", 10.0f, 0.0f, 100.0f, 0.01f, true);

	settingManager.RegisterBoolSetting("EnableCloudsLightingFromMoon", "SKYSCATTERING", true, false);
	settingManager.RegisterBoolSetting("CalculateCloudsEdgeFromScattering", "SKYSCATTERING", false, false);
	settingManager.RegisterBoolSetting("EnableCloudsEdge", "SKYSCATTERING", true, false);
	settingManager.RegisterTimeOfDaySetting("AtmosphereThickness", "SKYSCATTERING", 1.0f, 0.05f, 100.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("HorizonRange", "SKYSCATTERING", 0.5f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Intensity", "SKYSCATTERING", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Amount", "SKYSCATTERING", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("DustVolume", "SKYSCATTERING", 0.2f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("DustDensity", "SKYSCATTERING", 0.2f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("DustDarkening", "SKYSCATTERING", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("ShadowAmount", "SKYSCATTERING", 0.3f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("ColorFromSun", "SKYSCATTERING", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("ScatteringColor", "SKYSCATTERING", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterTimeOfDaySetting("AirGlowIntensity", "SKYSCATTERING", 0.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("AirGlowRange", "SKYSCATTERING", 0.2f, 0.05f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("SunGlowIntensity", "SKYSCATTERING", 0.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("SunGlowRange", "SKYSCATTERING", 0.2f, 0.05f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("MoonGlowAmount", "SKYSCATTERING", 0.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("MoonGlowRange", "SKYSCATTERING", 0.2f, 0.1f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingSunMultiplier", "SKYSCATTERING", 0.0f, 0.0f, 100.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingSunMinIntensity", "SKYSCATTERING", 0.1f, 0.0f, 100.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingMoonIntensity", "SKYSCATTERING", 0.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingDensity", "SKYSCATTERING", 1.0f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingDesaturation", "SKYSCATTERING", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("CloudsLightingForwardScattering", "SKYSCATTERING", 0.0f, 0.0f, 5.0f, 0.01f, true);

	settingManager.RegisterBoolSetting("EnableLighting", "VOLUMETRICFOG", false, false);
	settingManager.RegisterBoolSetting("EnableShadows", "VOLUMETRICFOG", true, false);
	settingManager.RegisterTimeOfDaySetting("Intensity", "VOLUMETRICFOG", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Curve", "VOLUMETRICFOG", 1.0f, 0.1f, 8.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("ShadowAmount", "VOLUMETRICFOG", 0.5f, 0.0f, 0.8f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Opacity", "VOLUMETRICFOG", 1.0f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("ColorFilter", "VOLUMETRICFOG", { 1.0f, 1.0f, 1.0f }, true);

	settingManager.RegisterTimeOfDaySetting("MultiplicativeAmount", "IMAGEBASEDLIGHTING", 0.0f, 0.0f, 10.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("GlowIntensity", "SUNGLARE", 1.0f, 0.0f, 1000.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("Intensity", "PARTICLE", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("LightingInfluence", "PARTICLE", 0.5f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("AmbientInfluence", "PARTICLE", 0.5f, 0.0f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("PointLightingInfluence", "PARTICLE", 1.0f, 0.0f, 10.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("Intensity", "LIGHTSPRITE", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Curve", "LIGHTSPRITE", 1.0f, 0.1f, 8.0f, 0.01f, true);

	settingManager.RegisterBoolSetting("Enable", "RAIN", true, false);
	settingManager.RegisterTimeOfDaySetting("MotionStretch", "RAIN", 0.28f, 0.0f, 1.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("MotionTransparency", "RAIN", 0.1f, 0.0f, 1.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("Amount", "CLOUDSHADOWS", 0.5f, 0.0f, 4.0f, 0.01f, true);

	settingManager.RegisterTimeOfDaySetting("Intensity", "GAMEVOLUMETRICRAYS", 1.0f, 0.0f, 1000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("RangeFactor", "GAMEVOLUMETRICRAYS", 1.0f, 0.0f, 100.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Desaturation", "GAMEVOLUMETRICRAYS", 0.0f, -1.0f, 1.0f, 0.01f, true);
	settingManager.RegisterColorTimeOfDaySetting("ColorFilter", "GAMEVOLUMETRICRAYS", { 1.0f, 1.0f, 1.0f }, true);
	settingManager.RegisterBoolSetting("DisableGameDithering", "GAMEVOLUMETRICRAYS", false, false);

	settingManager.RegisterFloatSetting("Quality", "VOLUMETRICRAYS", 0.0f, -1.0f, 2.0f, 1.0f, false);
	settingManager.RegisterTimeOfDaySetting("Intensity", "VOLUMETRICRAYS", 0.2f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("Density", "VOLUMETRICRAYS", 1.0f, 0.1f, 10.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("SkyColorAmount", "VOLUMETRICRAYS", 0.5f, 0.0f, 100.0f, 0.01f, true);

	settingManager.RegisterBoolSetting("UseLinearMath", "RAYS", false, false);
	settingManager.RegisterFloatSetting("Quality", "RAYS", 2.0f, -2.0f, 2.0f, 1.0f, false);
	settingManager.RegisterFloatSetting("Type", "RAYS", 0.0f, 0.0f, 4.0f, 1.0f, false);
	settingManager.RegisterFloatSetting("MoonType", "RAYS", 0.0f, 0.0f, 4.0f, 1.0f, false);
	settingManager.RegisterTimeOfDaySetting("SunRaysMultiplier", "RAYS", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("MoonRaysMultiplier", "RAYS", 1.0f, 0.0f, 30000.0f, 0.01f, true);
	settingManager.RegisterTimeOfDaySetting("SkyColorAmount", "RAYS", 0.0f, 0.0f, 100.0f, 0.01f, true);

	settingManager.SetCategoryDependency("BLOOM", "EnableBloom", "EFFECT");
	settingManager.SetCategoryDependency("LENS", "EnableLens", "EFFECT");
	settingManager.SetCategoryDependency("ADAPTATION", "EnableAdaptation", "EFFECT");
	settingManager.SetCategoryDependency("PROCEDURALSUN", "EnableProceduralSun", "EFFECT");
	settingManager.SetCategoryDependency("CLOUDSHADOWS", "EnableCloudShadows", "EFFECT");
	settingManager.SetCategoryDependency("SKYSCATTERING", "EnableCloudsScattering", "EFFECT");
	settingManager.SetCategoryDependency("IMAGEBASEDLIGHTING", "EnableImageBasedLighting", "EFFECT");
	settingManager.SetCategoryDependency("VOLUMETRICRAYS", "EnableVolumetricRays", "EFFECT");

	settingManager.SetSettingDependency("ProceduralGradientWeightCurve", "SKY", "UseProceduralGradientWeights", "SKY");
	settingManager.SetSettingDependency("StarsAnimationTime", "SKY", "EnableAnimatedStars", "SKY");
	settingManager.SetSettingDependency("StarsAnimationDensity", "SKY", "EnableAnimatedStars", "SKY");
	settingManager.SetSettingDependency("StarsAnimationIntensity", "SKY", "EnableAnimatedStars", "SKY");
	settingManager.SetSettingDependency("AdaptationMin", "ADAPTATION", "ForceMinMaxValues", "ADAPTATION");
	settingManager.SetSettingDependency("AdaptationMax", "ADAPTATION", "ForceMinMaxValues", "ADAPTATION");

	settingManager.SetCategoryExteriorOnly("RAIN", true);
	settingManager.SetCategoryExteriorOnly("SKYLIGHTING", true);
	settingManager.SetCategoryExteriorOnly("CLOUDSHADOWS", true);
	settingManager.SetCategoryExteriorOnly("IMAGEBASEDLIGHTING", true);
	settingManager.SetCategoryExteriorOnly("VOLUMETRICRAYS", true);
	settingManager.SetCategoryExteriorOnly("RAYS", true);
	settingManager.SetCategoryExteriorOnly("SKYSCATTERING", true);
	settingManager.SetCategoryExteriorOnly("GAMEVOLUMETRICRAYS", true);

	// Cache IDs for performance
	ids.useBloom = settingManager.GetSettingID("EnableBloom", "EFFECT");
	ids.useLens = settingManager.GetSettingID("EnableLens", "EFFECT");
	ids.useAdaptation = settingManager.GetSettingID("EnableAdaptation", "EFFECT");
	ids.usePostPass = settingManager.GetSettingID("EnablePostPassShader", "EFFECT");
	ids.useDepthOfField = settingManager.GetSettingID("EnableDepthOfField", "EFFECT");

	ids.enableMultipleWeathers = settingManager.GetSettingID("EnableMultipleWeathers", "WEATHER");
	ids.enableLocationWeather = settingManager.GetSettingID("EnableLocationWeather", "WEATHER");

	ids.nightTime = settingManager.GetSettingID("NightTime", "TIMEOFDAY");
	ids.sunriseTime = settingManager.GetSettingID("SunriseTime", "TIMEOFDAY");
	ids.dawnDuration = settingManager.GetSettingID("DawnDuration", "TIMEOFDAY");
	ids.dayTime = settingManager.GetSettingID("DayTime", "TIMEOFDAY");
	ids.sunsetTime = settingManager.GetSettingID("SunsetTime", "TIMEOFDAY");
	ids.duskDuration = settingManager.GetSettingID("DuskDuration", "TIMEOFDAY");

	ids.brightness = settingManager.GetSettingID("Brightness", "COLORCORRECTION");
	ids.gammaCurve = settingManager.GetSettingID("GammaCurve", "COLORCORRECTION");

	ids.enableRain = settingManager.GetSettingID("Enable", "RAIN");
}

void EffectManager::ExecuteEffect(EffectBase& a_effect, uint32_t enableSettingID)
{
	if (!WillEffectRun(a_effect, enableSettingID))
		return;

	a_effect.profiler = globals::profiler;
	UpdateEffectValues(a_effect);
	a_effect.Execute();
	a_effect.profiler = nullptr;
}

void EffectManager::UpdateEffectValues(EffectBase& a_effect)
{
#ifdef ENABLE_ENB_EXTENDER
	const float weatherBlend = Effects11Editor::GetSingleton().IsOpen() ? (commonData.weather[2] > 0.5f ? 1.0f : 0.0f) : commonData.weather[2];
	a_effect.ApplyWeatherBlending(weatherBlend, currentWeatherID, previousWeatherID);
	a_effect.ApplyTimeOfDayInterpolation();
#endif
	UpdateCommonVariablesForEffect(a_effect);
	a_effect.UpdateExternBindings();
	a_effect.UpdateEffectVariables();
}

bool EffectManager::ExecuteEffects(RE::BSGraphics::RenderTargetData& a_input, RE::BSGraphics::RenderTargetData& a_output)
{
	if (!initialized)
		return false;

	auto context = globals::d3d::context;
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);

	// Without the copy shaders the result cannot reach a_output (e.g. a failed ReloadShaders),
	// so leave the frame to the stock pass before touching kMAIN
	if (!rasterizerState || !blendState || !quadVertexBuffer || !inputLayout || !renderer || !copyVertexShader || !copyPixelShader)
		return false;

	// Without a preset nothing writes TextureSDRTemp, so the output RT would be copied from a
	// never-written texture, i.e. a black screen
	if (!IsPresetLoaded())
		return false;

	D3D11FullStateBackup stateBackup;
	stateBackup.Save(context);

	// Effects sample kMAIN as TextureOriginal, so mirror any other input into it
	auto& textureOriginal = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	// Engine target fields can be tripwire handles: the passes below take the DXVK objects they wrap.
	if (&a_input != &textureOriginal && a_input.SRV && textureOriginal.RTV)
		CopyToTarget(RenderGraph::Engine::Tripwire::Unwrap(a_input.texture), RenderGraph::Engine::Tripwire::Unwrap(a_input.SRV), RenderGraph::Engine::Tripwire::Unwrap(textureOriginal.texture), RenderGraph::Engine::Tripwire::Unwrap(textureOriginal.RTV));

	// Set our render state
	context->RSSetState(rasterizerState.get());
	context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
	context->OMSetDepthStencilState(nullptr, 0);

	UINT stride = sizeof(float) * 5;
	UINT offset = 0;
	ID3D11Buffer* vertexBuffers[] = { quadVertexBuffer.get() };
	context->IASetVertexBuffers(0, 1, vertexBuffers, &stride, &offset);
	context->IASetInputLayout(inputLayout.get());
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	globals::profiler->BeginPass("Effects11::ColorCorrection");
	ApplyColorCorrection(RenderGraph::Engine::Tripwire::Unwrap(textureOriginal.UAV));
	globals::profiler->EndPass();

	auto& textureManager = TextureManager::GetSingleton();

	ExecuteEffect(enbDepthOfField, ids.useDepthOfField);

	if (WillEffectRun(enbBloom, ids.useBloom) || WillEffectRun(enbLens, ids.useLens) || WillEffectRun(enbAdaptation, ids.useAdaptation))
		textureManager.UpdateDownsampledTexture(RenderGraph::Engine::Tripwire::Unwrap(textureOriginal.SRV));

	ExecuteEffect(enbBloom, ids.useBloom);
	ExecuteEffect(enbLens, ids.useLens);
	ExecuteEffect(enbAdaptation, ids.useAdaptation);
	ExecuteEffect(enbEffect);
	ExecuteEffect(enbEffectPostPass, ids.usePostPass);

	PublishAdaptedLuminance(WillEffectRun(enbAdaptation, ids.useAdaptation) ? enbAdaptation.GetOutputSRV() : nullptr);

	textureManager.IncrementTextureSwap();

	auto* textureSDRTemp = textureManager.GetCommonTexture("TextureSDRTemp");
	bool wroteOutput = false;
	if (textureSDRTemp && a_output.RTV) {
		globals::profiler->BeginPass("Effects11::CopyToOutput");
		wroteOutput = CopyTexture(textureSDRTemp->srv.get(), RenderGraph::Engine::Tripwire::Unwrap(a_output.RTV));
		globals::profiler->EndPass();
	}

	stateBackup.Restore(context);
	stateBackup.Release();

	return wroteOutput;
}

std::string EffectManager::LoadShaderFile(const char* path)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open()) {
		logger::error("[EFFECTS11] Failed to open shader file: {}", path);
		return {};
	}
	return { std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>() };
}

void EffectManager::CreateCommonResources()
{
	CreateQuadGeometry();
	CreateRenderStates();
	CreateCopyShaders();
	CreateColorCorrectionShader();
}

void EffectManager::CreateQuadGeometry()
{
	// Create a fullscreen quad vertex buffer that all effects can share
	struct QuadVertex
	{
		float position[3];
		float texCoord[2];
	};

	QuadVertex vertices[] = {
		{ { -1.0f, -1.0f, 0.0f }, { 0.0f, 1.0f } },  // Bottom left
		{ { -1.0f, 1.0f, 0.0f }, { 0.0f, 0.0f } },   // Top left
		{ { 1.0f, -1.0f, 0.0f }, { 1.0f, 1.0f } },   // Bottom right
		{ { 1.0f, 1.0f, 0.0f }, { 1.0f, 0.0f } }     // Top right
	};

	D3D11_BUFFER_DESC bufferDesc = {};
	bufferDesc.Usage = D3D11_USAGE_DEFAULT;
	bufferDesc.ByteWidth = sizeof(vertices);
	bufferDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	bufferDesc.CPUAccessFlags = 0;

	D3D11_SUBRESOURCE_DATA initData = {};
	initData.pSysMem = vertices;

	DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&bufferDesc, &initData, quadVertexBuffer.put()));
	Util::SetResourceName(quadVertexBuffer.get(), "Effects11::QuadVertexBuffer");

	// Create input layout for ENB post-processing
	D3D11_INPUT_ELEMENT_DESC inputElementDescs[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 }
	};

	auto vertexShaderSource = LoadShaderFile("Data\\Shaders\\Effects11\\QuadVS.hlsl");
	if (vertexShaderSource.empty())
		return;

	winrt::com_ptr<ID3DBlob> vertexShaderBlob;
	winrt::com_ptr<ID3DBlob> errorBlob;
	HRESULT hr = D3DCompile(vertexShaderSource.data(), vertexShaderSource.size(), "QuadVS.hlsl", nullptr, nullptr,
		"main", "vs_4_0", 0, 0, vertexShaderBlob.put(), errorBlob.put());

	if (FAILED(hr)) {
		if (errorBlob) {
			logger::error("[EFFECTS11] Failed to compile input layout vertex shader: {}", static_cast<char*>(errorBlob->GetBufferPointer()));
		}
		return;
	}

	hr = globals::d3d::device->CreateInputLayout(inputElementDescs, ARRAYSIZE(inputElementDescs),
		vertexShaderBlob->GetBufferPointer(),
		vertexShaderBlob->GetBufferSize(),
		inputLayout.put());
	if (FAILED(hr)) {
		logger::error("[EFFECTS11] Failed to create shared input layout for ENB effects");
	}
	Util::SetResourceName(inputLayout.get(), "EffectManager::InputLayout");
}

void EffectManager::CreateRenderStates()
{
	// Rasterizer state for fullscreen quads
	D3D11_RASTERIZER_DESC rastDesc = {};
	rastDesc.FillMode = D3D11_FILL_SOLID;
	rastDesc.CullMode = D3D11_CULL_NONE;
	rastDesc.FrontCounterClockwise = FALSE;
	rastDesc.DepthBias = 0;
	rastDesc.DepthBiasClamp = 0.0f;
	rastDesc.SlopeScaledDepthBias = 0.0f;
	rastDesc.DepthClipEnable = TRUE;
	rastDesc.ScissorEnable = FALSE;
	rastDesc.MultisampleEnable = FALSE;
	rastDesc.AntialiasedLineEnable = FALSE;

	DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&rastDesc, rasterizerState.put()));
	Util::SetResourceName(rasterizerState.get(), "EffectManager::RasterizerState");

	// Blend state for standard rendering (no blending)
	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.AlphaToCoverageEnable = FALSE;
	blendDesc.IndependentBlendEnable = FALSE;
	blendDesc.RenderTarget[0].BlendEnable = FALSE;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

	DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blendDesc, blendState.put()));
	Util::SetResourceName(blendState.get(), "EffectManager::BlendState");
}

void EffectManager::CreateCopyShaders()
{
	auto vertexShaderSource = LoadShaderFile("Data\\Shaders\\Effects11\\QuadVS.hlsl");
	if (vertexShaderSource.empty())
		return;

	winrt::com_ptr<ID3DBlob> vsBlob, errorBlob;
	HRESULT hr = D3DCompile(vertexShaderSource.data(), vertexShaderSource.size(), "QuadVS.hlsl", nullptr, nullptr,
		"main", "vs_4_0", 0, 0, vsBlob.put(), errorBlob.put());

	if (FAILED(hr)) {
		if (errorBlob) {
			logger::error("[EFFECTS11] Failed to compile copy vertex shader: {}", static_cast<char*>(errorBlob->GetBufferPointer()));
		}
		return;
	}

	hr = globals::d3d::device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, copyVertexShader.put());
	if (FAILED(hr)) {
		logger::error("[EFFECTS11] Failed to create copy vertex shader");
		return;
	}
	Util::SetResourceName(copyVertexShader.get(), "EffectManager::CopyVS");

	auto pixelShaderSource = LoadShaderFile("Data\\Shaders\\Effects11\\CopyPS.hlsl");
	if (pixelShaderSource.empty())
		return;

	winrt::com_ptr<ID3DBlob> psBlob;
	errorBlob = nullptr;  // Holds any vertex shader warnings, and put() requires an empty pointer
	// Dual-target shader: its includes resolve under Data\Shaders.
	Util::CustomInclude include;
	hr = D3DCompile(pixelShaderSource.data(), pixelShaderSource.size(), "CopyPS.hlsl", nullptr, &include,
		"main", "ps_5_0", 0, 0, psBlob.put(), errorBlob.put());

	if (FAILED(hr)) {
		if (errorBlob) {
			logger::error("[EFFECTS11] Failed to compile copy pixel shader: {}", static_cast<char*>(errorBlob->GetBufferPointer()));
		}
		return;
	}

	hr = globals::d3d::device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, copyPixelShader.put());
	if (FAILED(hr)) {
		logger::error("[EFFECTS11] Failed to create copy pixel shader");
		return;
	}
	Util::SetResourceName(copyPixelShader.get(), "EffectManager::CopyPS");

	// Optional: without it PublishAdaptedLuminance falls back to a neutral value
	const D3D_SHADER_MACRO broadcastDefines[] = { { "BROADCAST_FIRST_TEXEL", "" }, { nullptr, nullptr } };
	winrt::com_ptr<ID3DBlob> broadcastBlob;
	if (SUCCEEDED(D3DCompile(pixelShaderSource.data(), pixelShaderSource.size(), "CopyPS.hlsl", broadcastDefines, &include,
			"main", "ps_5_0", 0, 0, broadcastBlob.put(), nullptr)) &&
		SUCCEEDED(globals::d3d::device->CreatePixelShader(broadcastBlob->GetBufferPointer(), broadcastBlob->GetBufferSize(), nullptr, broadcastPixelShader.put())))
		Util::SetResourceName(broadcastPixelShader.get(), "EffectManager::BroadcastPS");
	else
		logger::warn("[EFFECTS11] Failed to create broadcast pixel shader; the engine luminance gets a neutral value");

	D3D11_BUFFER_DESC cbDesc{};
	cbDesc.ByteWidth = 16;
	cbDesc.Usage = D3D11_USAGE_DYNAMIC;
	cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	globals::d3d::device->CreateBuffer(&cbDesc, nullptr, ditherConstantBuffer.put());
	Util::SetResourceName(ditherConstantBuffer.get(), "Effects11::DitherCB");

	logger::info("[EFFECTS11] Created texture copy shaders successfully");
}

void EffectManager::CreateColorCorrectionShader()
{
	auto computeShaderSource = LoadShaderFile("Data\\Shaders\\Effects11\\ColorCorrectionCS.hlsl");
	if (computeShaderSource.empty())
		return;

	winrt::com_ptr<ID3DBlob> csBlob, errorBlob;
	// Dual-target shader: its includes resolve under Data\Shaders.
	Util::CustomInclude include;
	HRESULT hr = D3DCompile(computeShaderSource.data(), computeShaderSource.size(), "ColorCorrectionCS.hlsl", nullptr, &include,
		"main", "cs_5_0", 0, 0, csBlob.put(), errorBlob.put());

	if (FAILED(hr)) {
		if (errorBlob) {
			logger::error("[EFFECTS11] Failed to compile color correction compute shader: {}", static_cast<char*>(errorBlob->GetBufferPointer()));
		}
		return;
	}

	hr = globals::d3d::device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, colorCorrectionComputeShader.put());
	if (FAILED(hr)) {
		logger::error("[EFFECTS11] Failed to create color correction compute shader");
		return;
	}
	Util::SetResourceName(colorCorrectionComputeShader.get(), "EffectManager::ColorCorrectionCS");

	// Create constant buffer
	D3D11_BUFFER_DESC cbDesc = {};
	cbDesc.Usage = D3D11_USAGE_DYNAMIC;
	cbDesc.ByteWidth = sizeof(float) * 4;  // Brightness, GammaCurve, padding[2]
	cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

	hr = globals::d3d::device->CreateBuffer(&cbDesc, nullptr, colorCorrectionConstantBuffer.put());
	Util::SetResourceName(colorCorrectionConstantBuffer.get(), "Effects11::ColorCorrectionCB");
	if (FAILED(hr)) {
		logger::error("[EFFECTS11] Failed to create color correction constant buffer");
		return;
	}
	Util::SetResourceName(colorCorrectionConstantBuffer.get(), "EffectManager::ColorCorrectionCB");

	logger::info("[EFFECTS11] Created color correction compute shader successfully");
}

void EffectManager::UpdateCommonData()
{
	ThreadSide::ExpectRender("Effects11's common data");
	commonData = {};
	currentWeatherID = previousWeatherID = 0;

	const auto& frame = Effects11::FrameBlock();

	// Update timer
	{
		// Visual-only: the effects' timer and frame-rate readout advance by the render delta (0 while paused).
		auto delta = Snapshot::VisualDelta();

		static double timer = 0.0;
		timer += delta;

		// Wrap in double: as a float, milliseconds lose sub-frame precision after a few hours of play
		auto modifiedTimer = static_cast<float>(std::fmod(timer * 1000.0, 16777216.0) / 16777216.0);

		// Exponential smoothing with a ~0.5s time constant so Timer.y doesn't jitter per frame
		static constexpr float fpsSmoothingRate = 2.0f;
		if (delta > 0.0f)
			averageFps += (1.0f / delta - averageFps) * std::clamp(delta * fpsSmoothingRate, 0.0f, 1.0f);

		commonData.timer[0] = modifiedTimer;
		commonData.timer[1] = averageFps;
		commonData.timer[2] = static_cast<float>(frameCount % 9999);
		commonData.timer[3] = delta;

		frameCount++;
	}

	// Update weather
	{
		if (frame.hasSky) {
			auto& weatherManager = WeatherManager::GetSingleton();
			currentWeatherID = frame.currentWeather;
			previousWeatherID = frame.previousWeather;
			commonData.weather[0] = static_cast<float>(currentWeatherID);
			commonData.weather[1] = static_cast<float>(previousWeatherID);
			commonData.weather[2] = frame.weatherPct;
			commonData.weather[3] = frame.gameHour;

			commonData.enbWeather[0] = static_cast<float>(weatherManager.GetWeatherIndex(currentWeatherID));
			commonData.enbWeather[1] = static_cast<float>(weatherManager.GetWeatherIndex(previousWeatherID));
			commonData.enbWeather[2] = commonData.weather[2];
			commonData.enbWeather[3] = commonData.weather[3];
		}
	}

	TimeOfDayInto(frame, Util::IsInterior(), commonData);

	commonData.fieldOfView = frame.worldFOV;

	UpdateCursorData();
	UpdateLightParameters();
}

void EffectManager::TimeOfDayInto(const Effects11::Block& a_frame, bool a_interior, CommonVariableData& a_out) const
{
	auto& settingManager = SettingManager::GetSingleton();

	// Clamp current time to valid range
	float currentTime = a_frame.hasSky ? std::clamp(a_frame.gameHour, 0.0f, 24.0f) : 12.0f;

	// Load time of day settings using cached IDs
	const float nightTime = settingManager.GetValue<float>(ids.nightTime);
	const float sunriseTime = settingManager.GetValue<float>(ids.sunriseTime);
	const float dawnDuration = settingManager.GetValue<float>(ids.dawnDuration);
	const float dayTime = settingManager.GetValue<float>(ids.dayTime);
	const float sunsetTime = settingManager.GetValue<float>(ids.sunsetTime);
	const float duskDuration = settingManager.GetValue<float>(ids.duskDuration);

	a_out.eInteriorFactor = a_interior;

	// Initialize and set factors
	float factors[static_cast<int>(TimeOfDayFactorIndex::Count)] = { 0.0f };

	if (!a_out.eInteriorFactor) {
		// Calculate transition points
		const float dawnStart = sunriseTime - dawnDuration;
		const float dawnMid = sunriseTime - (dawnDuration * 0.5f);
		const float duskMid = sunsetTime + (duskDuration * 0.5f);
		const float duskEnd = sunsetTime + duskDuration;

		// Time points array with 24h wraparound
		const float timePoints[] = {
			nightTime, dawnStart, dawnMid, sunriseTime, dayTime, sunsetTime, duskMid, duskEnd,
			nightTime + 24.0f, dawnStart + 24.0f, dawnMid + 24.0f, sunriseTime + 24.0f,
			dayTime + 24.0f, sunsetTime + 24.0f, duskMid + 24.0f, duskEnd + 24.0f
		};

		// Find current and next time periods
		int currentIdx = 0, nextIdx = 0;
		float currentPeriodTime = 0.0f, nextPeriodTime = 24.0f;

		for (int i = 0; i < 16; i++) {
			const float t = timePoints[i];
			if (currentTime >= t && t >= currentPeriodTime) {
				currentIdx = i;
				currentPeriodTime = t;
			}
			if (t > currentTime && nextPeriodTime >= t) {
				nextIdx = i;
				nextPeriodTime = t;
			}
		}

		// Map time point indices to time of day factors
		constexpr int factorMapping[] = {
			static_cast<int>(TimeOfDayFactorIndex::Night),
			static_cast<int>(TimeOfDayFactorIndex::Night),
			static_cast<int>(TimeOfDayFactorIndex::Dawn),
			static_cast<int>(TimeOfDayFactorIndex::Sunrise),
			static_cast<int>(TimeOfDayFactorIndex::Day),
			static_cast<int>(TimeOfDayFactorIndex::Sunset),
			static_cast<int>(TimeOfDayFactorIndex::Dusk),
			static_cast<int>(TimeOfDayFactorIndex::Night)
		};
		const int currentFactor = factorMapping[currentIdx % 8];
		const int nextFactor = factorMapping[nextIdx % 8];

		// Calculate blend weight
		float timeDiff = std::abs(nextPeriodTime - currentPeriodTime);
		if (timeDiff == 0.0f)
			timeDiff = 1.0f;

		const float blend = std::abs(currentTime - currentPeriodTime) / timeDiff;

		if (currentFactor == nextFactor) {
			factors[currentFactor] = 1.0f;
		} else {
			factors[currentFactor] = std::clamp(1.0f - blend, 0.0f, 1.0f);
			factors[nextFactor] = std::clamp(blend, 0.0f, 1.0f);
		}

		constexpr float dayPowerCurve = 0.6f;
		float powDay = std::pow(factors[static_cast<int>(TimeOfDayFactorIndex::Day)], dayPowerCurve);
		powDay = std::clamp(powDay, 0.0f, 1.0f);

		if (powDay > FLT_MIN) {
			const float complement = 1.0f - powDay;

			if (factors[static_cast<int>(TimeOfDayFactorIndex::Sunrise)] > FLT_MIN) {
				factors[static_cast<int>(TimeOfDayFactorIndex::Sunrise)] = std::clamp(complement, 0.0f, 1.0f);
			}

			if (factors[static_cast<int>(TimeOfDayFactorIndex::Sunset)] > FLT_MIN) {
				factors[static_cast<int>(TimeOfDayFactorIndex::Sunset)] = std::clamp(complement, 0.0f, 1.0f);
			}
		}

		factors[static_cast<int>(TimeOfDayFactorIndex::Day)] = powDay;

		// Assign to output arrays
		a_out.timeOfDay1[static_cast<int>(TimeOfDay1Index::Dawn)] = factors[static_cast<int>(TimeOfDayFactorIndex::Dawn)];
		a_out.timeOfDay1[static_cast<int>(TimeOfDay1Index::Sunrise)] = factors[static_cast<int>(TimeOfDayFactorIndex::Sunrise)];
		a_out.timeOfDay1[static_cast<int>(TimeOfDay1Index::Day)] = factors[static_cast<int>(TimeOfDayFactorIndex::Day)];
		a_out.timeOfDay1[static_cast<int>(TimeOfDay1Index::Sunset)] = factors[static_cast<int>(TimeOfDayFactorIndex::Sunset)];
		a_out.timeOfDay2[static_cast<int>(TimeOfDay2Index::Dusk)] = factors[static_cast<int>(TimeOfDayFactorIndex::Dusk)];
		a_out.timeOfDay2[static_cast<int>(TimeOfDay2Index::Night)] = factors[static_cast<int>(TimeOfDayFactorIndex::Night)];
	}

	// Calculate distance to night time (handling 24h wraparound)
	float distToNight = std::abs(currentTime - nightTime);
	if (distToNight > 12.0f) {
		distToNight = 24.0f - distToNight;
	}

	// Calculate distance to day time (handling 24h wraparound)
	float distToDay = std::abs(currentTime - dayTime);
	if (distToDay > 12.0f) {
		distToDay = 24.0f - distToDay;
	}

	// Night/day factor: 0.0 = pure night, 1.0 = pure day
	// Based on relative proximity to day vs night times
	if (distToNight + distToDay > 0.0f) {
		a_out.eNightDayFactor = distToNight / (distToNight + distToDay);
	} else {
		a_out.eNightDayFactor = 0.5f;  // Fallback if both distances are 0
	}

	a_out.timeOfDay2[static_cast<int>(TimeOfDay2Index::InteriorDay)] = a_out.eInteriorFactor * a_out.eNightDayFactor;
	a_out.timeOfDay2[static_cast<int>(TimeOfDay2Index::InteriorNight)] = a_out.eInteriorFactor * (1.0f - a_out.eNightDayFactor);
}

void EffectManager::UpdateCursorData()
{
	commonData.tempInfo1[0] = cursorPosition[0];
	commonData.tempInfo1[1] = cursorPosition[1];

	// Shaders get the cursor while a UI that shows it is open, e.g. for click-to-focus depth of field
	auto* menu = globals::menu;
	const bool cursorVisible = (menu && menu->IsOpen()) || Effects11Editor::GetSingleton().IsOpen();
	if (cursorVisible && ImGui::GetCurrentContext()) {
		const auto& io = ImGui::GetIO();
		if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
			cursorPosition[0] = std::clamp(io.MousePos.x / io.DisplaySize.x, 0.0f, 1.0f);
			cursorPosition[1] = std::clamp(io.MousePos.y / io.DisplaySize.y, 0.0f, 1.0f);
			commonData.tempInfo1[0] = cursorPosition[0];
			commonData.tempInfo1[1] = cursorPosition[1];
			commonData.tempInfo1[2] = 1.0f;

			if (!io.WantCaptureMouse) {
				commonData.tempInfo1[3] = static_cast<float>((io.MouseDown[0] ? 1 : 0) | (io.MouseDown[1] ? 2 : 0) | (io.MouseDown[2] ? 4 : 0));
				if (io.MouseClicked[0]) {
					lastLeftClick[0] = cursorPosition[0];
					lastLeftClick[1] = cursorPosition[1];
				}
				if (io.MouseClicked[1]) {
					lastRightClick[0] = cursorPosition[0];
					lastRightClick[1] = cursorPosition[1];
				}
			}
		}
	}

	commonData.tempInfo2[0] = lastLeftClick[0];
	commonData.tempInfo2[1] = lastLeftClick[1];
	commonData.tempInfo2[2] = lastRightClick[0];
	commonData.tempInfo2[3] = lastRightClick[1];
}

void EffectManager::UpdateLightParameters()
{
	const auto& frame = Effects11::FrameBlock();
	if (!frame.hasSun || !frame.sunPlaced)
		return;

	const float visibility = frame.sunVisibility;
	if (visibility <= 0.0f)
		return;

	// Sky Sync repositions the sun node, so its offset from the sky root is the synced sun direction
	const auto sunDirection = frame.sunOffset;
	const auto viewProj = Snapshot::FrameCamera::Post().GetCameraViewProjUnjittered().Transpose();
	const auto clip = DirectX::SimpleMath::Vector4::Transform(DirectX::SimpleMath::Vector4(sunDirection.x, sunDirection.y, sunDirection.z, 0.0f), viewProj);
	if (clip.w <= 0.0f)
		return;

	commonData.lightParameters[0] = clip.x / clip.w;
	commonData.lightParameters[1] = clip.y / clip.w;
	commonData.lightParameters[3] = visibility;
}

bool EffectManager::WillEffectRun(EffectBase& a_effect, uint32_t enableSettingID)
{
	return a_effect.IsCompiled() && (enableSettingID == 0xFFFFFFFF || SettingManager::GetSingleton().GetValue<bool>(enableSettingID));
}

void EffectManager::PublishAdaptedLuminance(ID3D11ShaderResourceView* a_adaptation)
{
	static REL::Relocation<RE::ImageSpaceTexture*> luminanceHistory{ RELOCATION_ID(513464, 391302) };

	const auto adapted = GetEngineAdaptedLuminanceTarget();
	if (!adapted)
		return;
	const auto target = *adapted;
	// Engine target fields can be tripwire handles: DXVK's context takes the object they wrap.
	auto* luminanceRTV = RenderGraph::Engine::Tripwire::Unwrap(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[target].RTV);
	if (!luminanceRTV)
		return;

	if (!a_adaptation || !broadcastPixelShader || !CopyTexture(a_adaptation, luminanceRTV, false, broadcastPixelShader.get()))
		globals::d3d::context->ClearRenderTargetView(luminanceRTV, kNeutralLuminance);

	// Same fields the engine sets when it acquires a render target into an ImageSpaceTexture
	if (luminanceHistory->renderTarget != target) {
		luminanceHistory->texture.reset();
		luminanceHistory->renderTarget = target;
		luminanceHistory->unk0C = UINT32_MAX;
	}
}

void EffectManager::UpdateCommonVariablesForEffect(Effect& effect)
{
	if (!effect.IsCompiled())
		return;

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);

	// Engine target fields can be tripwire handles: the effect variable takes the DXVK object.
	effect.SetShaderResourceVariable("TextureDepth",
		RenderGraph::Engine::Tripwire::Unwrap(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV));

	static const std::string renderTargets[] = {
		"RenderTargetRGBA32", "RenderTargetRGBA64", "RenderTargetRGBA64F",
		"RenderTargetR16F", "RenderTargetR32F", "RenderTargetRGB32F",
		"RenderTarget1024", "RenderTarget512", "RenderTarget256", "RenderTarget128",
		"RenderTarget64", "RenderTarget32", "RenderTarget16"
	};

	auto& textureManager = TextureManager::GetSingleton();
	for (const auto& targetName : renderTargets) {
		if (auto* texture = textureManager.FindCommonTexture(targetName))
			effect.SetShaderResourceVariable(targetName, texture->srv.get());
	}

	effect.SetVectorVariable("Timer", commonData.timer, sizeof(commonData.timer));
	effect.SetVectorVariable("Weather", commonData.enbWeather, sizeof(commonData.enbWeather));
	effect.SetVectorVariable("WeatherAndTime", commonData.enbWeather, sizeof(commonData.enbWeather));
	effect.SetVectorVariable("TimeOfDay1", commonData.timeOfDay1, sizeof(commonData.timeOfDay1));
	effect.SetVectorVariable("TimeOfDay2", commonData.timeOfDay2, sizeof(commonData.timeOfDay2));
	effect.SetVectorVariable("ENightDayFactor", &commonData.eNightDayFactor, sizeof(commonData.eNightDayFactor));
	effect.SetVectorVariable("EInteriorFactor", &commonData.eInteriorFactor, sizeof(commonData.eInteriorFactor));
	effect.SetVectorVariable("FieldOfView", &commonData.fieldOfView, sizeof(commonData.fieldOfView));
	effect.SetVectorVariable("tempInfo1", commonData.tempInfo1, sizeof(commonData.tempInfo1));
	effect.SetVectorVariable("tempInfo2", commonData.tempInfo2, sizeof(commonData.tempInfo2));
	effect.SetVectorVariable("LightParameters", commonData.lightParameters, sizeof(commonData.lightParameters));

	static constexpr float adaptiveQuality = 0.0f;
	effect.SetVectorVariable("AdaptiveQuality", &adaptiveQuality, sizeof(adaptiveQuality));

	static constexpr float tempF[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	effect.SetVectorVariable("tempF1", tempF, sizeof(tempF));
	effect.SetVectorVariable("tempF2", tempF, sizeof(tempF));
	effect.SetVectorVariable("tempF3", tempF, sizeof(tempF));

	static constexpr float bloomSize[4] = { 1024.0f, 1.0f / 1024.0f, 1.0f, 1.0f };
	effect.SetVectorVariable("BloomSize", bloomSize, sizeof(bloomSize));

	if (&effect != &enbDepthOfField)
		effect.SetShaderResourceVariable("TextureAperture", enbDepthOfField.GetApertureSRV());
}

void EffectManager::CopyToTarget(ID3D11Texture2D* a_source, ID3D11ShaderResourceView* a_sourceSRV, ID3D11Texture2D* a_dest, ID3D11RenderTargetView* a_destRTV)
{
	auto context = globals::d3d::context;

	const bool distinct = a_source && a_dest && a_source != a_dest;
	D3D11_TEXTURE2D_DESC srcDesc{}, dstDesc{};
	if (distinct) {
		a_source->GetDesc(&srcDesc);
		a_dest->GetDesc(&dstDesc);
	}
	const bool layoutsMatch = srcDesc.Format == dstDesc.Format && srcDesc.Width == dstDesc.Width && srcDesc.Height == dstDesc.Height &&
	                          srcDesc.MipLevels == dstDesc.MipLevels && srcDesc.ArraySize == dstDesc.ArraySize &&
	                          srcDesc.SampleDesc.Count == dstDesc.SampleDesc.Count && srcDesc.SampleDesc.Quality == dstDesc.SampleDesc.Quality;
	if (distinct && layoutsMatch)
		context->CopyResource(a_dest, a_source);
	else
		CopyTexture(a_sourceSRV, a_destRTV, false);

	ID3D11RenderTargetView* nullRTV = nullptr;
	context->OMSetRenderTargets(1, &nullRTV, nullptr);
}

bool EffectManager::CopyTexture(ID3D11ShaderResourceView* a_source, ID3D11RenderTargetView* a_dest, bool a_dither, ID3D11PixelShader* a_pixelShader)
{
	if (!a_source || !a_dest || !copyPixelShader || !copyVertexShader) {
		static Util::OnceFlag logged;
		if (logged.First())
			logger::warn("[EFFECTS11] Invalid parameters or shaders not initialized for texture copy");
		return false;
	}

	auto context = globals::d3d::context;

	// Set viewport based on destination render target
	winrt::com_ptr<ID3D11Resource> resource;
	a_dest->GetResource(resource.put());
	winrt::com_ptr<ID3D11Texture2D> texture;
	if (!resource || !resource.try_as(texture) || !texture) {
		logger::error("[EFFECTS11] Failed to get Texture2D from destination render target");
		return false;
	}
	D3D11_TEXTURE2D_DESC texDesc;
	texture->GetDesc(&texDesc);

	D3D11_VIEWPORT viewport = {};
	viewport.TopLeftX = 0.0f;
	viewport.TopLeftY = 0.0f;
	viewport.Width = static_cast<float>(texDesc.Width);
	viewport.Height = static_cast<float>(texDesc.Height);
	viewport.MinDepth = 0.0f;
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	// Set up for copy operation
	context->OMSetRenderTargets(1, &a_dest, nullptr);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetState(rasterizerState.get());
	context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);

	// Set IA state
	UINT stride = 20;  // 3 floats position + 2 floats texcoord
	UINT offset = 0;
	ID3D11Buffer* vbs[] = { quadVertexBuffer.get() };
	context->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
	context->IASetInputLayout(inputLayout.get());
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	// Set shaders
	context->VSSetShader(copyVertexShader.get(), nullptr, 0);
	context->PSSetShader(a_pixelShader ? a_pixelShader : copyPixelShader.get(), nullptr, 0);

	// Update dither frame count
	if (ditherConstantBuffer) {
		const float ditherAmplitude = a_dither ? 1.0f / 255.0f : 0.0f;

		D3D11_MAPPED_SUBRESOURCE mapped;
		if (SUCCEEDED(context->Map(ditherConstantBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			struct DitherCB
			{
				uint32_t frameCount;
				float amplitude;
				uint32_t pad[2];
			};
			*static_cast<DitherCB*>(mapped.pData) = { frameCount, ditherAmplitude, { 0, 0 } };
			context->Unmap(ditherConstantBuffer.get(), 0);
		}
		ID3D11Buffer* cbs[] = { ditherConstantBuffer.get() };
		context->PSSetConstantBuffers(0, 1, cbs);
	}

	// Set source texture
	context->PSSetShaderResources(0, 1, &a_source);

	// Draw fullscreen quad
	context->Draw(4, 0);

	// Clean up SRV binding
	ID3D11ShaderResourceView* nullSRV = nullptr;
	context->PSSetShaderResources(0, 1, &nullSRV);
	return true;
}

void EffectManager::ApplyColorCorrection(ID3D11UnorderedAccessView* textureUAV)
{
	if (!textureUAV || !colorCorrectionComputeShader || !colorCorrectionConstantBuffer) {
		logger::warn("[EFFECTS11] Invalid parameters or shaders not initialized for color correction");
		return;
	}

	auto& settingManager = SettingManager::GetSingleton();

	auto brightness = settingManager.GetValue<float>(ids.brightness);
	auto gammaCurve = settingManager.GetValue<float>(ids.gammaCurve);

	auto context = globals::d3d::context;

	// Update constant buffer with current settings
	D3D11_MAPPED_SUBRESOURCE mapped;
	HRESULT hr = context->Map(colorCorrectionConstantBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
	if (FAILED(hr)) {
		logger::warn("[EFFECTS11] Failed to map color correction constant buffer");
		return;
	}
	{
		struct ColorCorrectionCB
		{
			float brightness;
			float gammaCurve;
			uint32_t frameCount;
			uint32_t pad;
		};
		auto* cbData = static_cast<ColorCorrectionCB*>(mapped.pData);
		cbData->brightness = brightness;
		cbData->gammaCurve = gammaCurve;
		cbData->frameCount = frameCount;
		context->Unmap(colorCorrectionConstantBuffer.get(), 0);
	}

	// Set compute shader and resources
	context->CSSetShader(colorCorrectionComputeShader.get(), nullptr, 0);
	ID3D11Buffer* bufferArray[] = { colorCorrectionConstantBuffer.get() };
	context->CSSetConstantBuffers(0, 1, bufferArray);
	context->CSSetUnorderedAccessViews(0, 1, &textureUAV, nullptr);

	// Get texture dimensions for dispatch
	winrt::com_ptr<ID3D11Resource> resource;
	textureUAV->GetResource(resource.put());
	winrt::com_ptr<ID3D11Texture2D> texture;
	if (!resource || !resource.try_as(texture) || !texture) {
		logger::error("[EFFECTS11] Failed to get Texture2D from UAV in ApplyColorCorrection");
	} else {
		D3D11_TEXTURE2D_DESC texDesc;
		texture->GetDesc(&texDesc);

		// Dispatch compute shader (8x8 thread groups)
		UINT dispatchX = (texDesc.Width + 7) / 8;
		UINT dispatchY = (texDesc.Height + 7) / 8;
		context->Dispatch(dispatchX, dispatchY, 1);
	}

	// Clear bindings
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	ID3D11Buffer* nullCB = nullptr;
	context->CSSetShader(nullptr, nullptr, 0);
	context->CSSetConstantBuffers(0, 1, &nullCB);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
}

void EffectManager::ReloadShaders()
{
	// The Create* helpers also (re)create these buffers through com_ptr::put(), which requires them to be empty
	copyVertexShader = nullptr;
	copyPixelShader = nullptr;
	broadcastPixelShader = nullptr;
	ditherConstantBuffer = nullptr;
	colorCorrectionComputeShader = nullptr;
	colorCorrectionConstantBuffer = nullptr;
	CreateCopyShaders();
	CreateColorCorrectionShader();
}
