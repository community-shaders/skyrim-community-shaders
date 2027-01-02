#include "LinearLighting.h"
#include "Snapshot/EngineReads.h"

#include <cmath>

#include "../I18n/I18n.h"
#include "State.h"
#include "Util.h"

#include "Effects11.h"
#include "Globals.h"
#include "InteriorSun.h"
#include "LightLimitFix/Common.h"
#include "PostProcessing.h"
#include "PostProcessingMode.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "ShaderCache.h"
#include "Snapshot/CoreFrame.h"
#include "Utils/ColorSpace.h"
#include "Utils/Game.h"

#define I18N_KEY_PREFIX "feature.linear_lighting."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LinearLighting::Settings,
	enableACEScg,
	gameGamma,
	diffuseGamma,
	diffuseMidReflectance,
	diffuseWhiteReflectance,
	directionalLightMult,
	pointLightMult,
	ambientMult,
	emitColorMult,
	glowmapMult,
	effectLightingMult,
	membraneEffectMult,
	bloodEffectMult,
	projectedEffectMult,
	deferredEffectMult,
	otherEffectMult,
	particleEffectMult,
	lightSpriteEffectMult,
	fireEffectMult,
	fireEffectCurve)

void LinearLighting::DrawSettings()
{
	using PostProcessingMode::Mode;
	const Mode mode = PostProcessingMode::Get();
	const bool overridden = mode != Mode::PostProcessing;
	const Util::LockedSection modeLock(overridden, mode == Mode::Effects11 ?
													   T(TKEY("overridden_by_effects11"), "Effects 11 overrides Linear Lighting.") :
													   T(TKEY("off_in_vanilla"), "Vanilla post processing turns Linear Lighting off."));

	// Read-only: Linear Lighting follows the mode, on with Post Processing and off otherwise.
	bool linearLightingDisplay = !overridden;
	ImGui::BeginDisabled();
	ImGui::Checkbox(T(TKEY("enable_linear_lighting"), "Enable Linear Lighting"), &linearLightingDisplay);
	ImGui::EndDisabled();
	Util::AddTooltip(T(TKEY("follows_mode_tooltip"),
						 "Linear Lighting is always on in Post Processing mode and off in the other modes. Physical Sky and Post Processing require it."),
		Util::kTooltipWhenDisabled);
	ImGui::Checkbox(T(TKEY("enable_acescg"), "Enable ACEScg Wide Gamut"), (bool*)&settings.enableACEScg);
	Util::Text::Secondary("%s", T(TKEY("startup_settings"), "Linear Lighting and working color space settings require a restart."));

	if (Util::BeginPillTabBar("##LinearLightingTabs")) {
		if (Util::BeginPillTabItem(T(TKEY("tab_general"), "General"))) {
			ImGui::SliderFloat(T(TKEY("directional_light_multiplier"), "Directional Light Multiplier"), &settings.directionalLightMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("ambient_multiplier"), "Ambient Multiplier"), &settings.ambientMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("glowmap_multiplier"), "Glowmap Multiplier"), &settings.glowmapMult, 0.0f, 10.0f, "%.2f");

			Util::EndPillTabItem();
		}

		if (Util::BeginPillTabItem(T(TKEY("tab_advanced"), "Advanced"))) {
			ImGui::SeparatorText(T(TKEY("color_calibration"), "Color Calibration"));
			ImGui::InputFloat(T(TKEY("diffuse_gamma"), "Diffuse Gamma"), &settings.diffuseGamma, 0.0f, 0.0f, "%.3f");
			ImGui::InputFloat(T(TKEY("diffuse_mid_reflectance"), "Diffuse Reflectance at 0.5"), &settings.diffuseMidReflectance, 0.0f, 0.0f, "%.6f");
			ImGui::InputFloat(T(TKEY("diffuse_white_reflectance"), "Diffuse White Reflectance"), &settings.diffuseWhiteReflectance, 0.0f, 0.0f, "%.3f");
			ImGui::TextWrapped("%s", T(TKEY("color_calibration_hint"), "Diffuse settings update immediately. Gamma: 0.1 to 4. White: 0.001 to 1. Midpoint: 0.0001 to 99.9% of white."));
			ImGui::InputFloat(T(TKEY("game_gamma"), "Game Gamma"), &settings.gameGamma, 0.0f, 0.0f, "%.3f");
			const bool valid = std::isfinite(settings.gameGamma) && settings.gameGamma >= 0.1f && settings.gameGamma <= 4.0f;
			ImGui::TextWrapped("%s", T(TKEY("game_gamma_hint"), "Game Gamma: 0.1 to 4. Apply to recompile shaders."));
			ImGui::BeginDisabled(!valid);
			if (Util::Button(T(TKEY("apply_game_gamma"), "Apply Game Gamma")))
				applyGameGamma = settings.gameGamma != configuredGameGamma;
			ImGui::EndDisabled();
			ImGui::SeparatorText(T(TKEY("multipliers"), "Multipliers"));
			ImGui::SliderFloat(T(TKEY("emissive_color_multiplier"), "Emissive Color Multiplier"), &settings.emitColorMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("point_light_multiplier"), "Point Light Multiplier"), &settings.pointLightMult, 0.0f, 10.0f, "%.2f");

			ImGui::SeparatorText(T(TKEY("effects"), "Effects"));
			ImGui::SliderFloat(T(TKEY("effect_lighting_multiplier"), "Effect Lighting Multiplier"), &settings.effectLightingMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("membrane_effects_multiplier"), "Membrane Effects Multiplier"), &settings.membraneEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("blood_effects_multiplier"), "Blood Effects Multiplier"), &settings.bloodEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("projected_effects_multiplier"), "Projected Effects Multiplier"), &settings.projectedEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("deferred_effects_multiplier"), "Deferred Effects Multiplier"), &settings.deferredEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("other_effects_multiplier"), "Other Effects Multiplier"), &settings.otherEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("particle_effects_multiplier"), "Particle Effects Multiplier"), &settings.particleEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("light_sprite_effects_multiplier"), "Light Sprite Effects Multiplier"), &settings.lightSpriteEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("fire_effects_multiplier"), "Fire Effects Multiplier"), &settings.fireEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("fire_effects_curve"), "Fire Effects Curve"), &settings.fireEffectCurve, FireEffectCurveMin, FireEffectCurveMax, "%.2f");

			Util::EndPillTabItem();
		}

		Util::EndPillTabBar();
	}
}

void LinearLighting::LoadSettings(json& o_json)
{
	settings = o_json;
	if (o_json.contains("vanillaDiffuseColorMult") && !o_json.contains("diffuseMidReflectance")) {
		const float scale = o_json.value("vanillaDiffuseColorMult", 1.0f);
		settings.diffuseMidReflectance *= scale;
		if (!o_json.contains("diffuseWhiteReflectance"))
			settings.diffuseWhiteReflectance = std::min(scale, 1.0f);
	}
	settings.fireEffectCurve = std::clamp(settings.fireEffectCurve, FireEffectCurveMin, FireEffectCurveMax);
	applyGameGamma = settings.gameGamma != configuredGameGamma;
}

void LinearLighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

bool LinearLighting::IsLinearLightingActive() const
{
	return configuredLinearLighting && !globals::features::effects11.IsActive();
}

void LinearLighting::PostSetupResources()
{
	assert(!configuredLinearLighting || globals::features::postProcessing.loaded);
	resourcesReady = true;
}

void LinearLighting::Reset()
{
	if (!resourcesReady)
		return;
	if (applyGameGamma && !IsLinearLightingActive())
		ApplyGameGamma();
	// Needs Post Processing's display transform, so Vanilla mode turns it off; Effects 11 gates it separately via IsActive.
	const bool linearLighting = globals::features::postProcessing.loaded &&
	                            PostProcessingMode::Get() != PostProcessingMode::Mode::Vanilla;
	const bool acescg = linearLighting && settings.enableACEScg;
	if (linearLighting != configuredLinearLighting || acescg != configuredACEScg || applyGameGamma)
		globals::shaderCache->Reload([this, linearLighting, acescg] {
			configuredLinearLighting = linearLighting;
			configuredACEScg = acescg;
			if (applyGameGamma)
				ApplyGameGamma();
		});
}

void LinearLighting::ApplyGameGamma()
{
	settings.gameGamma = std::clamp(std::isfinite(settings.gameGamma) ? settings.gameGamma : 1.6f, 0.1f, 4.0f);
	configuredGameGamma = settings.gameGamma;
	gameGammaDefine = std::format("{:.9f}", settings.gameGamma);
	applyGameGamma = false;
}

void LinearLighting::ClearShaderCache()
{
	if (!globals::d3d::context)
		return;
	globals::state->RequestHistoryReset();
	RenderGraph::Engine::Native::WaterEffects::ClearReflectionCube();
}

std::vector<std::pair<std::string_view, std::string_view>> LinearLighting::GetCommonShaderDefines()
{
	auto defines = GetShaderDefineOptions();
	if (IsLinearLightingActive())
		defines.emplace_back("ENABLE_LL", "");
	return defines;
}

std::vector<std::pair<std::string_view, std::string_view>> LinearLighting::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> options;
	if (IsACEScgActive())
		options.emplace_back("ENABLE_ACESCG", "");
	if (IsLinearLightingActive())
		options.emplace_back("CS_GAME_GAMMA", gameGammaDefine);
	return options;
}

void LinearLighting::RestoreDefaultSettings()
{
	settings = {};
	applyGameGamma = settings.gameGamma != configuredGameGamma;
}

LinearLighting::PerFrameData LinearLighting::GetCommonBufferData()
{
	auto data = PerFrameData{};
	const auto bounded = [](float value, float fallback, float min, float max) {
		return std::clamp(std::isfinite(value) ? value : fallback, min, max);
	};
	data.diffuseGamma = bounded(settings.diffuseGamma, 2.2f, 0.1f, 4.0f);
	data.diffuseWhiteReflectance = bounded(settings.diffuseWhiteReflectance, 1.0f, 0.001f, 1.0f);
	const float reflectance = bounded(settings.diffuseMidReflectance, 0.2871746f, 0.0001f, data.diffuseWhiteReflectance * 0.999f);
	const float midpoint = std::pow(0.5f, data.diffuseGamma);
	data.diffuseCurve = reflectance * (1.0f - midpoint) / (midpoint * (data.diffuseWhiteReflectance - reflectance));
	// Interior Sun's intensity applies whether or not Linear Lighting is active, as every directional consumer reads this multiplier
	const float interiorDirectionalIntensity = globals::features::interiorSun.GetDirectionalIntensity();
	data.directionalLightMult = interiorDirectionalIntensity;
	data.pointLightMult = 1.0f;
	data.ambientMult = 1.0f;
	data.glowmapMult = 1.0f;
	data.effectLightingMult = 1.0f;
	data.membraneEffectMult = 1.0f;
	data.bloodEffectMult = 1.0f;
	data.projectedEffectMult = 1.0f;
	data.deferredEffectMult = 1.0f;
	data.otherEffectMult = 1.0f;
	data.particleEffectMult = 1.0f;
	data.lightSpriteEffectMult = 1.0f;
	data.fireEffectMult = 1.0f;
	data.fireEffectCurve = 1.0f;

	data.isMainOrLoadingMenu = globals::state->IsMainOrLoadingMenuOpen();

	if (!loaded || !IsLinearLightingActive())
		return data;

	// Legacy light colors represent the response of a white Lambert surface. The colour Physical Sky puts in the sun light does not, and it
	// is in the light an update or two after the sky itself turns on or off.
	data.directionalLightMult = (Snapshot::Core().dirLightOverridden ? 1.0f : RE::NI_PI) * settings.directionalLightMult * interiorDirectionalIntensity;
	data.pointLightMult = RE::NI_PI * settings.pointLightMult;
	data.ambientMult = settings.ambientMult;
	data.glowmapMult = settings.glowmapMult;
	data.effectLightingMult = settings.effectLightingMult;
	data.membraneEffectMult = settings.membraneEffectMult;
	data.bloodEffectMult = settings.bloodEffectMult;
	data.projectedEffectMult = settings.projectedEffectMult;
	data.deferredEffectMult = settings.deferredEffectMult;
	data.otherEffectMult = settings.otherEffectMult;
	data.particleEffectMult = settings.particleEffectMult;
	data.lightSpriteEffectMult = settings.lightSpriteEffectMult;
	data.fireEffectMult = settings.fireEffectMult;
	data.fireEffectCurve = settings.fireEffectCurve;
	return data;
}

void LinearLighting::ModifySharedLighting(SharedLighting& lighting)
{
	if (!IsLinearLightingActive())
		return;
	// LightColorToWorking's rule for the sun light, from the captured colour.
	if (!lighting.directionalOverridden)
		lighting.directional.color = SRGBToWorking(lighting.directional.color);
	lighting.sun.color = SRGBToWorking(lighting.sun.color);
	for (auto* moon : { &lighting.masser, &lighting.secunda }) {
		moon->color = SRGBToWorking(moon->color);
		moon->tint = SRGBToWorking(moon->tint);
	}
}

void LinearLighting::SRGBToWorking(float* color) const
{
	if (IsLinearLightingActive())
		SRGBToWorking(color, IsACEScgActive());
}

void LinearLighting::SRGBToWorking(float* color, bool acescg)
{
	Util::ColorSpace::SRGBToLinear(color);
	if (acescg)
		Util::ColorSpace::SRGBGamutToAP1(color);
}

RE::NiColor LinearLighting::SRGBToWorking(RE::NiColor color) const
{
	SRGBToWorking(&color.red);
	return color;
}

RE::NiColor LinearLighting::LightColorToWorking(const RE::NiLight* light, bool effect, const RE::NiColor* a_diffuse) const
{
	if (!light)
		return {};
	const auto& diffuse = a_diffuse ? *a_diffuse : light->GetLightRuntimeData().diffuse;
	if (IsSunlightOverridden(light))
		return workingSunlightColor;

	auto color = effect ? static_cast<const RE::NiDirectionalLight*>(light)->GetDirectionalLightRuntimeData().effectColor : diffuse;
	if (!IsLinearLightingActive())
		return color;

	struct Memo
	{
		const RE::NiLight* light = nullptr;
		RE::NiColor source{};
		RE::NiColor result{};
		uint32_t frame = 0;
		bool effect = false;
		bool aces = false;
	};
	static thread_local Memo memo;
	const bool aces = IsACEScgActive();
	const uint32_t frame = globals::state->frameCount;
	if (memo.light == light && memo.frame == frame && memo.effect == effect && memo.aces == aces && memo.source == color)
		return memo.result;

	const auto source = color;
	auto* const point = netimmerse_cast<RE::NiPointLight*>(const_cast<RE::NiLight*>(light));
	const bool linear = point && LLFCommon::RuntimeLightDataExt::Get(point)->flags.any(LightLimitFix::LightFlags::Linear);
	if (!linear)
		Util::ColorSpace::SRGBToLinear(&color.red);
	if (aces)
		Util::ColorSpace::SRGBGamutToAP1(&color.red);
	memo = { light, source, color, frame, effect, aces };
	return color;
}

bool LinearLighting::IsSunlightOverridden(const RE::NiLight* light) const
{
	return light && light == workingSunlight && light->GetLightRuntimeData().diffuse == workingSunlightColor;
}

float LinearLighting::GetSunlightScale(const RE::NiLight* light) const
{
	return IsSunlightOverridden(light) ? 1.0f : GetSunlightScale();
}

float LinearLighting::GetSunlightScale()
{
	const auto* imageSpaceManager = CS_ENGINE_READ(ImageSpace, globals::game::imageSpaceManager);
	return imageSpaceManager ? imageSpaceManager->GetRuntimeData().data.baseData.hdr.sunlightScale : 1.0f;
}

void LinearLighting::SetSunlightColor(RE::NiLight* light, RE::NiColor color)
{
	if (!light)
		return;
	auto& diffuse = light->GetLightRuntimeData().diffuse;
	if (!IsSunlightOverridden(light))
		engineSunlightColor = diffuse;
	diffuse = color;
	workingSunlight = light;
	workingSunlightColor = color;
}

void LinearLighting::ClearSunlightColor(RE::NiLight* light)
{
	if (IsSunlightOverridden(light))
		light->GetLightRuntimeData().diffuse = engineSunlightColor;
	if (workingSunlight == light)
		workingSunlight = nullptr;
}

RE::NiColor LinearLighting::EngineLightColor(const RE::NiLight* light) const
{
	if (!light)
		return {};
	return IsSunlightOverridden(light) ? engineSunlightColor : light->GetLightRuntimeData().diffuse;
}

namespace
{
	LinearLighting::EngineAmbient ReadShaderManagerAmbient()
	{
		const auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		return { state->directionalAmbientTransform };
	}
}

LinearLighting::EngineAmbient LinearLighting::GetEngineAmbient() const
{
	return engineAmbient ? *engineAmbient : ReadShaderManagerAmbient();
}

namespace
{
	struct SetDirectionalAmbientColors
	{
		static void thunk(Effects11::DirectionalAmbientColors& DirectionalAmbientColors, RE::NiColor* AmbientSpecularTint, float AmbientSpecularFresnel)
		{
			auto& linearLighting = globals::features::linearLighting;
			if (linearLighting.IsLinearLightingActive()) {
				// The engine's own transform for what shades in its units; the converted one replaces it in the shader manager below.
				func(DirectionalAmbientColors, AmbientSpecularTint, AmbientSpecularFresnel);
				linearLighting.SetEngineAmbient(ReadShaderManagerAmbient());
				Effects11::DirectionalAmbientColors converted = DirectionalAmbientColors;
				for (auto& axis : converted.directionalAmbientColors) {
					for (auto& color : axis)
						color = linearLighting.SRGBToWorking(color);
				}

				RE::NiColor convertedSpecularTint{};
				auto* specularTint = AmbientSpecularTint;
				if (AmbientSpecularTint) {
					convertedSpecularTint = linearLighting.SRGBToWorking(*AmbientSpecularTint);
					specularTint = &convertedSpecularTint;
				}

				func(converted, specularTint, AmbientSpecularFresnel);
				return;
			}
			linearLighting.SetEngineAmbient(std::nullopt);
			func(DirectionalAmbientColors, AmbientSpecularTint, AmbientSpecularFresnel);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void LinearLighting::Load()
{
	ApplyGameGamma();
	// Matches Reset() so a saved Vanilla mode does not cost a shader reload on the first frame.
	configuredLinearLighting = loaded && globals::features::postProcessing.loaded && !PostProcessingMode::IsVanillaPending();
	configuredACEScg = configuredLinearLighting && settings.enableACEScg;

	// Installed regardless of the toggle so Reset() can enable Linear Lighting without a restart.
	stl::detour_thunk<SetDirectionalAmbientColors>(REL::RelocationID(98989, 105643));
}

#undef I18N_KEY_PREFIX
