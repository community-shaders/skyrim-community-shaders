#include "Effects11.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Effects11/ENBExtender.h"
#include "Effects11/Editor/Effects11Editor.h"
#include "Effects11/EffectManager.h"
#include "Effects11/Passes/FxRuntime.h"
#include "Effects11/PresetManager.h"
#include "Effects11/SettingManager.h"
#include "Effects11/SunRaysPasses.h"
#include "Effects11/WeatherManager.h"

#include "CloudShadows.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Globals.h"
#include "IBL.h"
#include "InteriorSun.h"
#include "LinearLighting.h"
#include "PostProcessing.h"
#include "PostProcessingMode.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ProceduralAurora.h"
#include "ShaderCache.h"
#include "SkySync.h"
#include "State.h"
#include "TerrainShadows.h"
#include "Utils/Game.h"
#include "Utils/Moon.h"
#include "Utils/ThreadSide.h"

bool Effects11::HasShaderDefine(RE::BSShader::Type)
{
	return IsActive();
}

namespace
{
	/** @brief The game's volumetric lighting settings, blended by Sky::Update for the current weather and time. */
	RE::BSVolumetricLightingRenderData& GetGameVolumetricLighting()
	{
		static auto& volumetricLighting = *reinterpret_cast<RE::BSVolumetricLightingRenderData*>(REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));
		return volumetricLighting;
	}

	/** @brief Whether Interior Sun lights the current cell. For the sky's hooks on the game thread, which can come before the
	 *  snapshot of a cell change. */
	bool InInteriorSunCell()
	{
		const auto* tes = globals::game::tes;
		return globals::features::interiorSun.loaded && tes && InteriorSun::CellHasSun(tes->interiorCell);
	}

	/** @brief Largest radiance the main render target can hold; the procedural sun is encoded below it for alpha blending. */
	float GetMainTargetRadianceLimit()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		switch (Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMAIN, Targets::View::Rtv))) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
			return 4096.0f;
		default:
			return 1.0f;
		}
	}

	/** @brief Whether the frame can have rays at all: an exterior with its sky drawn, and no full-screen menu. */
	bool SkyDrawsRays(const Effects11& a_effects11, const Effects11::Block& a_frame)
	{
		return a_effects11.enableEffect && !Util::IsInterior() && a_frame.hasSky && !Snapshot::Core().hideSky && !globals::state->IsFullScreenMenuOpen();
	}

	/** @brief The sky body the sun rays stream from this frame. */
	struct SunRaysLight
	{
		float3 color;
		RE::NiPoint3 direction;
		float billboardTan = 0.0f;
		float maskExponent = 0.0f;
		bool isSun = false;
	};

	/** @brief Picks the visible sun, else the Sky Sync moon when moon rays are on; false when neither qualifies. */
	bool SelectSunRaysLight(const Effects11::Block& a_frame, const Effects11::PerFrame& a_perFrame, bool a_sunRays, bool a_moonRays, SunRaysLight& a_light)
	{
		// The sun disc's mask falls off much more sharply than the larger, softer moon discs
		static constexpr float sunMaskExponent = 32.0f;
		static constexpr float moonMaskExponent = 4.0f;

		if (a_sunRays && a_frame.sunVisibility > 0.0f && a_frame.sunBlendValid) {
			const auto& blend = a_frame.sunBlend;
			a_light = { float3(blend.x, blend.y, blend.z) * blend.w, RE::NiPoint3(a_frame.sunDirection.x, a_frame.sunDirection.y, a_frame.sunDirection.z), a_perFrame.SunBillboardTan, sunMaskExponent, true };
			return true;
		}

		if (!a_moonRays)
			return false;

		const auto caster = static_cast<SkySync::Caster>(a_frame.moonCaster);
		if (caster == SkySync::Caster::Zenith)
			return false;

		const bool masser = caster == SkySync::Caster::Masser;
		const auto& moonColor = a_frame.moonColor;
		a_light = { float3(moonColor.x, moonColor.y, moonColor.z), RE::NiPoint3(a_frame.moonDirection.x, a_frame.moonDirection.y, a_frame.moonDirection.z), masser ? a_perFrame.MasserBillboardTan : a_perFrame.SecundaBillboardTan, moonMaskExponent, false };
		return true;
	}

	/** @brief Ray colour from the [RAYS] multipliers; sun rays also pick up a_skyColor, tinted by the sun. */
	float3 GetSunRaysColor(const SunRaysLight& a_light, float a_lightPeak, const float3& a_skyColor)
	{
		static constexpr float sunGain = 1.5f;
		static constexpr float skyGain = 0.5f;
		static constexpr float sunAmountScale = 3.0f;  // a sun summing to 1/3 or more lends the sky colour in full

		auto& settingManager = SettingManager::GetSingleton();
		if (!a_light.isSun)
			return a_light.color * settingManager.GetInterpolatedTimeOfDayValue("MoonRaysMultiplier", "RAYS");

		const float3 tint = (a_light.color + float3(1e-5f)) / a_lightPeak;
		const float multiplier = settingManager.GetInterpolatedTimeOfDayValue("SunRaysMultiplier", "RAYS");
		const float skyAmount = settingManager.GetInterpolatedTimeOfDayValue("SkyColorAmount", "RAYS") * multiplier;
		if (settingManager.GetValue<bool>("UseLinearMath", "RAYS"))
			return tint * multiplier + a_skyColor * skyAmount;

		const float sunAmount = std::clamp((a_light.color.x + a_light.color.y + a_light.color.z) * sunAmountScale, 0.0f, 1.0f);
		return a_light.color * tint * (sunGain * multiplier) + a_skyColor * tint * (sunAmount * skyAmount * skyGain);
	}
}

void Effects11::UpdateSkyScattering(PerFrame& a_data)
{
	auto& settingManager = SettingManager::GetSingleton();
	auto timeOfDay = [&](SettingName a_key, SettingName a_category = "SKYSCATTERING") {
		return settingManager.GetInterpolatedTimeOfDayValue(a_key, a_category);
	};

	const auto& frame = FrameBlock();

	// Mirror the direction below the horizon while the sun is hidden (e.g. by a weather)
	if (frame.hasSun) {
		auto direction = frame.sunDirection;
		if (frame.sunVisibility <= 0.0f && direction.z > 0.0f)
			direction.z = -direction.z;
		scatteringSunDirection = float3{ direction.x, direction.y, direction.z };
	}

	const float sunHeight = scatteringSunDirection.z;
	const float sunFade = std::sqrt(std::clamp(1.0f + 2.0f * sunHeight, 0.0f, 1.0f));

	const float colorFromSun = timeOfDay("ColorFromSun");
	const auto scatteringColor = settingManager.GetInterpolatedColorTimeOfDayValue("ScatteringColor", "SKYSCATTERING");
	const float3 color = {
		(1.0f + (frame.scatteringSunColor.x - 1.0f) * colorFromSun) * scatteringColor.x * sunFade,
		(1.0f + (frame.scatteringSunColor.y - 1.0f) * colorFromSun) * scatteringColor.y * sunFade,
		(1.0f + (frame.scatteringSunColor.z - 1.0f) * colorFromSun) * scatteringColor.z * sunFade
	};
	a_data.SkyScatteringColor = color;

	// Dust absorbs the channels the scattering color is weakest in, reddening the horizon band
	const float colorPeak = std::max({ color.x, color.y, color.z, 1e-6f });
	const float dustDensity = timeOfDay("DustDensity");
	const float dustTint = 2.0f * dustDensity * dustDensity;
	a_data.SkyScatteringDustTint = float3{
		std::max(0.0f, 1.0f - color.x / colorPeak) * dustTint,
		std::max(0.0f, 1.0f - color.y / colorPeak) * dustTint,
		std::max(0.0f, 1.0f - color.z / colorPeak) * dustTint
	};

	const float dustVolume = timeOfDay("DustVolume");
	const float horizonRange = timeOfDay("HorizonRange");
	const float atmosphereThickness = timeOfDay("AtmosphereThickness");
	const float airGlowRange = timeOfDay("AirGlowRange");
	const float sunGlowRange = timeOfDay("SunGlowRange");
	const float moonGlowRange = timeOfDay("MoonGlowRange");
	const float amount = timeOfDay("Amount");

	a_data.SkyScatteringIntensity = timeOfDay("Intensity");
	a_data.SkyScatteringShadowAmount = std::clamp(timeOfDay("ShadowAmount"), 0.0f, 1.0f);
	a_data.SkyScatteringAmount = amount * amount;
	a_data.SkyScatteringDustDarkening = timeOfDay("DustDarkening");
	a_data.SkyScatteringDustVolume = 0.02f / std::max(dustVolume * dustVolume, 1e-7f);
	a_data.SkyScatteringSunDirection = scatteringSunDirection;
	a_data.SkyScatteringSunVisibility = std::clamp((sunHeight + 0.1f) * 5.0f, 0.0f, 1.0f);
	a_data.SkyScatteringHorizonRange = 1.0f / std::max(horizonRange * horizonRange * horizonRange, 1e-6f);
	a_data.SkyScatteringAtmosphereThickness = 100.0f / std::max(atmosphereThickness * atmosphereThickness, 1e-6f);
	a_data.SkyScatteringAirGlowIntensity = timeOfDay("AirGlowIntensity");
	a_data.SkyScatteringAirGlowRange = 1.0f / std::max(airGlowRange * airGlowRange, 1e-6f);
	a_data.SkyScatteringSunGlowIntensity = timeOfDay("SunGlowIntensity");
	a_data.SkyScatteringSunGlowRange = 10.0f / std::max(sunGlowRange * sunGlowRange, 1e-6f);
	a_data.SkyScatteringMoonGlowAmount = timeOfDay("MoonGlowAmount");
	a_data.SkyScatteringMoonGlowRange = 10.0f / std::max(moonGlowRange * moonGlowRange, 1e-6f);
	a_data.SkyScatteringSunIntensity = timeOfDay("SunIntensity", "SKY");

	const float cloudsIntensity = timeOfDay("CloudsIntensity", "SKY");
	const auto cloudsColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("CloudsColorFilter", "SKY");
	a_data.CloudsIntensity = cloudsIntensity;
	a_data.CloudsColorFilter = float3{ cloudsColorFilter.x, cloudsColorFilter.y, cloudsColorFilter.z };
	a_data.CloudsVertexAlphaBoost = timeOfDay("CloudsVertexAlphaBoost", "SKY");
	a_data.CloudsEdgeClamp = settingManager.GetValue<float>("CloudsEdgeClamp", "SKY");
	a_data.CloudsEdgeFadePower = 64.0f - 60.0f * settingManager.GetValue<float>("CloudsEdgeFadeRange", "SKY");

	a_data.CloudsLightingSunIntensity = cloudsIntensity * timeOfDay("CloudsLightingSunMultiplier") + timeOfDay("CloudsLightingSunMinIntensity");
	a_data.CloudsLightingMoonIntensity = timeOfDay("CloudsLightingMoonIntensity");
	a_data.EnableCloudsLightingFromMoon = settingManager.GetValue<bool>("EnableCloudsLightingFromMoon", "SKYSCATTERING");
	a_data.CalculateCloudsEdgeFromScattering = settingManager.GetValue<bool>("CalculateCloudsEdgeFromScattering", "SKYSCATTERING");
	a_data.CloudsLightingDesaturation = std::clamp(timeOfDay("CloudsLightingDesaturation"), -1.0f, 1.0f);
	a_data.CloudsLightingForwardScattering = std::max(0.0f, timeOfDay("CloudsLightingForwardScattering"));
	a_data.CloudsLightingDensity = std::max(0.0f, timeOfDay("CloudsLightingDensity"));

	// Fallback sun size matches the vanilla sun billboard; moons without a bound get no rim or glow
	a_data.SunBillboardTan = frame.sunBillboardTan;
	a_data.MasserBillboardTan = frame.masserBillboardTan;
	a_data.SecundaBillboardTan = frame.secundaBillboardTan;
}

Effects11::PerFrame Effects11::GetCommonBufferData()
{
	if (!IsActive())
		return {};

	if (!loaded)
		return {};

	CheckCommonData();

	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	auto& settingManager = SettingManager::GetSingleton();
	PerFrame data{};

	data.Enable = enableEffect;
	data.ColorPow = settingManager.GetInterpolatedTimeOfDayValue("ColorPow", "ENVIRONMENT");
	if (enableEffect)
		data.SkyScaleMultiplier = settingManager.GetValue<bool>("DisableWrongSkyMath", "SKY") ? 0.0f : settingManager.GetInterpolatedTimeOfDayValue("GradientIntensity", "SKY");

	data.CloudsCurve = settingManager.GetInterpolatedTimeOfDayValue("CloudsCurve", "SKY");
	data.CloudsDesaturation = settingManager.GetInterpolatedTimeOfDayValue("CloudsDesaturation", "SKY");
	data.CloudsEdgeIntensity = settingManager.GetValue<bool>("EnableCloudsEdge", "SKYSCATTERING") ? settingManager.GetValue<float>("CloudsEdgeIntensity", "SKY") : 0.0f;
	data.CloudsEdgeMoonMultiplier = settingManager.GetInterpolatedTimeOfDayValue("CloudsEdgeMoonMultiplier", "SKY");

	// StarsCurve 1..4 maps to a 0..1 blend from linear stars toward stars^4
	data.StarsCurve = std::max((settingManager.GetInterpolatedTimeOfDayValue("StarsCurve", "SKY") - 1.0f) / 3.0f, 0.0f);
	data.StarsIntensity = settingManager.GetInterpolatedTimeOfDayValue("StarsIntensity", "SKY");
	data.MoonCurve = settingManager.GetInterpolatedTimeOfDayValue("MoonCurve", "SKY");
	data.EnableAnimatedStars = settingManager.GetValue<bool>("EnableAnimatedStars", "SKY");
	data.StarsAnimationTime = settingManager.GetValue<float>("StarsAnimationTime", "SKY");
	data.StarsAnimationDensity = settingManager.GetValue<float>("StarsAnimationDensity", "SKY");
	data.StarsAnimationIntensity = settingManager.GetValue<float>("StarsAnimationIntensity", "SKY");
	// The procedural aurora passes through unchanged so only its own settings shape it
	const bool proceduralAurora = globals::features::proceduralAurora.IsActive();
	data.AuroraIntensity = proceduralAurora ? 1.0f : settingManager.GetInterpolatedTimeOfDayValue("AuroraBorealisIntensity", "SKY");
	data.AuroraCurve = proceduralAurora ? 1.0f : settingManager.GetInterpolatedTimeOfDayValue("AuroraBorealisCurve", "SKY");
	data.FixBlackCrush = settingManager.GetValue<bool>("FixBlackCrush", "SKY");

	data.VolumetricRaysDesaturation = settingManager.GetInterpolatedTimeOfDayValue("Desaturation", "GAMEVOLUMETRICRAYS");
	auto colorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("ColorFilter", "GAMEVOLUMETRICRAYS");
	data.VolumetricRaysColorFilter = float3{ colorFilter.x, colorFilter.y, colorFilter.z };

	data.UseProceduralGradientWeights = enableEffect && settingManager.GetValue<bool>("UseProceduralGradientWeights", "SKY");
	data.ProceduralGradientWeightCurve = settingManager.GetInterpolatedTimeOfDayValue("ProceduralGradientWeightCurve", "SKY");

	data.LightSpriteIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "LIGHTSPRITE");
	data.LightSpriteCurve = settingManager.GetInterpolatedTimeOfDayValue("Curve", "LIGHTSPRITE");

	const auto fogColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("ColorFilter", "VOLUMETRICFOG");
	data.VolumetricFogColorFilter = float3{ fogColorFilter.x, fogColorFilter.y, fogColorFilter.z };
	data.VolumetricFogIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "VOLUMETRICFOG");
	data.VolumetricFogCurve = settingManager.GetInterpolatedTimeOfDayValue("Curve", "VOLUMETRICFOG");
	data.VolumetricFogOpacity = settingManager.GetInterpolatedTimeOfDayValue("Opacity", "VOLUMETRICFOG");
	data.VolumetricFogShadowAmount = settingManager.GetInterpolatedTimeOfDayValue("ShadowAmount", "VOLUMETRICFOG");
	data.VolumetricFogEnableLighting = settingManager.GetValue<bool>("EnableLighting", "VOLUMETRICFOG");
	data.VolumetricFogEnableShadows = settingManager.GetValue<bool>("EnableShadows", "VOLUMETRICFOG");

	const auto& frame = FrameBlock();
	const auto* sunCell = Snapshot::CurrentBlock<InteriorSun::Block>();
	const bool interiorSun = globals::features::interiorSun.loaded && sunCell && sunCell->cellHasSun;
	data.GameVolumetricRaysDisableDithering = !interiorSun && settingManager.GetValue<bool>("DisableGameDithering", "GAMEVOLUMETRICRAYS");
	// Interiors light VL from the lighting template, which the sunlight grade never touched
	data.GameVolumetricRaysLightScale = Util::IsInterior() ? float3{ 1.0f, 1.0f, 1.0f } : frame.directLightingUngradeScale;
	data.GameVolumetricRaysCustomContribution = frame.volumetricContribution;
	data.GameVolumetricRaysCustomColor = frame.volumetricColor;

	data.ParticleIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "PARTICLE");
	data.ParticleLightingInfluence = settingManager.GetInterpolatedTimeOfDayValue("LightingInfluence", "PARTICLE");
	data.ParticleAmbientInfluence = settingManager.GetInterpolatedTimeOfDayValue("AmbientInfluence", "PARTICLE");
	data.ParticlePointLightingInfluence = settingManager.GetInterpolatedTimeOfDayValue("PointLightingInfluence", "PARTICLE");

	data.EnableVolumetricRays = enableEffect && settingManager.GetValue<bool>("EnableVolumetricRays", "EFFECT");
	data.VolumetricRaysIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "VOLUMETRICRAYS");
	data.VolumetricRaysDensity = settingManager.GetInterpolatedTimeOfDayValue("Density", "VOLUMETRICRAYS");
	data.VolumetricRaysSkyColorAmount = settingManager.GetInterpolatedTimeOfDayValue("SkyColorAmount", "VOLUMETRICRAYS");
	// Indexed by [VOLUMETRICRAYS] Quality + 1; lower Quality values are finer.
	static constexpr uint32_t volumetricRaysSamples[4] = { 24, 16, 12, 8 };
	data.VolumetricRaysSampleCount = volumetricRaysSamples[std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>("Quality", "VOLUMETRICRAYS"))) + 1, 0, 3)];
	if (frame.hasSky)
		data.VolumetricRaysSkyColor = frame.horizonColor;

	data.EnableCloudsScattering = enableEffect && settingManager.GetValue<bool>("EnableCloudsScattering", "EFFECT");
	UpdateSkyScattering(data);

	data.FireIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "FIRE");
	data.FireCurve = settingManager.GetInterpolatedTimeOfDayValue("Curve", "FIRE");

	data.EnableProceduralSun = enableEffect && settingManager.GetValue<bool>("EnableProceduralSun", "EFFECT");

	data.EnableWater = enableEffect && settingManager.GetValue<bool>("EnableWater", "EFFECT");
	data.WaterWavesAmplitude = settingManager.GetInterpolatedTimeOfDayValue("WavesAmplitude", "WATER");
	data.WaterMuddiness = settingManager.GetValue<float>("Muddiness", "WATER");
	data.WaterSunLightingMultiplier = settingManager.GetValue<float>("SunLightingMultiplier", "WATER");
	data.WaterSunSpecularMultiplier = settingManager.GetValue<float>("SunSpecularMultiplier", "WATER");
	data.WaterFresnelMin = settingManager.GetValue<float>("FresnelMin", "WATER");
	data.WaterFresnelMax = settingManager.GetValue<float>("FresnelMax", "WATER");
	data.WaterFresnelMultiplier = settingManager.GetValue<float>("FresnelMultiplier", "WATER");
	data.WaterReflectionAmount = settingManager.GetValue<float>("ReflectionAmount", "WATER");

	{
		// The ENB keys describe a disc drawn across the sun billboard: Size is its radius as a share of
		// the billboard (0.04 per unit) and the glow fades out at the billboard edge. They are mapped to
		// the angular disc and halo through the billboard's measured angular size, so presets keep their sun.
		// Keeps the halo falloff finite: an infinite one makes the halo inf * 0 = NaN at the disc edge
		static constexpr float minHaloFalloffFactor = 1e-3f;
		const float billboardTan = std::max(data.SunBillboardTan, 1e-4f);
		const float size = std::max(settingManager.GetValue<float>("Size", "PROCEDURALSUN"), 0.0f);
		const float edgeSoftness = settingManager.GetValue<float>("EdgeSoftness", "PROCEDURALSUN");
		const float glowCurve = std::max(minHaloFalloffFactor, settingManager.GetInterpolatedTimeOfDayValue("GlowCurve", "PROCEDURALSUN"));

		const float diskRadius = std::min(size * 0.04f, 1.0f);
		proceduralSunAngularRadius = std::atan(diskRadius * billboardTan);

		data.ProceduralSunDiskCos = std::cos(proceduralSunAngularRadius);
		data.ProceduralSunHaloCos = 1.0f / std::sqrt(1.0f + billboardTan * billboardTan);
		// The old edge spanned softness^2 of the disc's squared radius, and the disc profile works in the same space
		data.ProceduralSunEdgeSoftness = std::clamp(edgeSoftness * edgeSoftness, 0.01f, 1.0f);
		data.ProceduralSunHaloFalloff = 100.0f / (std::max(1.0f - diskRadius * diskRadius, minHaloFalloffFactor) * glowCurve);
		data.ProceduralSunHaloIntensity = std::max(settingManager.GetInterpolatedTimeOfDayValue("GlowIntensity", "PROCEDURALSUN"), 0.0f);
		data.ProceduralSunRadianceLimit = GetMainTargetRadianceLimit();

		// L = E * referenceSolidAngle / solid angle: preset tonemaps break on a physical (~1e4 E) sun, so a disc of
		// this radius shows the sunlight itself, and smaller discs get brighter as the same energy concentrates
		static constexpr float referenceDiscRadius = DirectX::XMConvertToRadians(1.0f);
		// 4 pi sin^2(r / 2) is the solid angle 2 pi (1 - cos r), without the small-angle cancellation
		const auto solidAngle = [](float a_radius) {
			const float halfAngleSin = std::sin(a_radius * 0.5f);
			return 4.0f * std::numbers::pi_v<float> * halfAngleSin * halfAngleSin;
		};
		const float discSolidAngle = solidAngle(proceduralSunAngularRadius);
		data.ProceduralSunDiskRadiance = discSolidAngle > 0.0f ? solidAngle(referenceDiscRadius) / discSolidAngle : 0.0f;
	}

	perFrameCache = data;
	return data;
}

void Effects11::DrawSettings()
{
	Effects11Editor::GetSingleton().DrawLauncher();
}

bool Effects11::IsUseEffectEnabled() const
{
	return loaded && SettingManager::GetSingleton().GetValue<bool>("UseEffect", "GLOBAL");
}

bool Effects11::IsPresetEnabled() const
{
	auto& manager = EffectManager::GetSingleton();
	return IsUseEffectEnabled() && manager.IsInitialized() && manager.IsPresetLoaded();
}

void Effects11::ToggleEnabled()
{
	using PostProcessingMode::Mode;
	// Effects 11 running since startup has no prior mode, so it falls back to Post Processing when installed.
	static Mode modeBeforeEffects11 = Mode::PostProcessing;
	const Mode current = PostProcessingMode::Get();
	if (current == Mode::Effects11) {
		if (!PostProcessingMode::Set(modeBeforeEffects11))
			PostProcessingMode::Set(Mode::Vanilla);
		return;
	}
	if (PostProcessingMode::Set(Mode::Effects11))
		modeBeforeEffects11 = current;
}

void Effects11::SetUseEffect(bool enabled)
{
	auto& settingManager = SettingManager::GetSingleton();
	settingManager.SetValue<bool>(settingManager.GetSettingID("UseEffect", "GLOBAL"), enabled);
}

void Effects11::Load()
{
	ENBExtender::SuppressHelperPrompt();
}

void Effects11::PostPostLoad()
{
	Snapshot::RegisterCapture(&Effects11::Capture);
}

const Effects11::Block& Effects11::FrameBlock(std::source_location a_where)
{
	static const Block empty{};
	const Block* block = Snapshot::CurrentBlock<Block>(a_where);
	return block ? *block : empty;
}

const Effects11::Block& Effects11::GameSideBlock(std::source_location a_where)
{
	if (!ThreadSide::GameSideOfRunningSplit())
		return FrameBlock(a_where);
	static const Block empty{};
	const auto& building = Snapshot::Building();
	const Block* block = building ? building->Block<Block>() : nullptr;
	return block ? *block : empty;
}

void Effects11::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::effects11.loaded)
		return;
	Block block{};
	const auto toFloat3 = [](const auto& a_v) { return float3{ a_v.x, a_v.y, a_v.z }; };

	if (const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky)) {
		block.hasSky = true;
		block.factors.weatherBlend = sky->currentWeatherPct;
		block.gameHour = sky->currentGameHour;
		const auto& horizon = sky->skyColor[(uint)RE::TESWeather::ColorTypes::kHorizon];
		block.horizonColor = float3{ horizon.red, horizon.green, horizon.blue };

		// The outgoing weather is held past the transition, as the effects always blended from it.
		static RE::FormID heldLastWeather = 0;
		if (sky->lastWeather)
			heldLastWeather = sky->lastWeather->formID;
		auto& weatherManager = WeatherManager::GetSingleton();
		constexpr auto localMask = WeatherManager::LocalFormIDMask;
		block.factors.currentWeatherID = weatherManager.GetEffectiveWeatherID(sky->currentWeather ? sky->currentWeather->formID & localMask : 0);
		block.factors.lastWeatherID = weatherManager.GetEffectiveWeatherID(heldLastWeather & localMask);

		const auto& skySync = globals::features::skySync;
		if (auto* sun = sky->sun) {
			block.hasSun = true;
			block.sunPlaced = sun->root && sky->root;
			block.sunVisibility = Util::GetSunVisibility(sun);
			block.sunDirection = toFloat3(skySync.GetCelestialDirection(sky, SkySync::Caster::Sun));
			if (block.sunPlaced)
				block.sunOffset = toFloat3(sun->root->world.translate - sky->root->world.translate);
			if (sun->sunBase)
				if (const auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(sun->sunBase->GetGeometryRuntimeData().shaderProperty.get())) {
					const auto& blend = property->kBlendColor;
					block.sunBlendValid = true;
					block.sunBlend = float4{ blend.red, blend.green, blend.blue, blend.alpha };
				}
		}
		if (sky->root) {
			const auto& viewer = sky->root->world.translate;
			if (sky->sun && sky->sun->sunBase)
				block.sunBillboardTan = Util::GetBillboardHalfTan(sky->sun->sunBase.get(), viewer, block.sunBillboardTan);
			if (sky->masser && sky->masser->moonMesh)
				block.masserBillboardTan = Util::GetBillboardHalfTan(sky->masser->moonMesh.get(), viewer, 0.0f);
			if (sky->secunda && sky->secunda->moonMesh)
				block.secundaBillboardTan = Util::GetBillboardHalfTan(sky->secunda->moonMesh.get(), viewer, 0.0f);
		}
		const auto caster = skySync.GetMoonLightCaster(sky);
		block.moonCaster = static_cast<std::uint32_t>(caster);
		if (caster != SkySync::Caster::Zenith) {
			const bool masser = caster == SkySync::Caster::Masser;
			block.moonColor = Util::Moon::GetLightColor(masser ? sky->masser : sky->secunda, masser ? Util::Moon::MasserBaseColor : Util::Moon::SecundaBaseColor,
				skySync.settings.NewMoonIntensity.Adopted(), skySync.settings.CrescentMoonIntensity.Adopted(), skySync.settings.FullMoonIntensity.Adopted())
			                      .GetColor();
			block.moonDirection = toFloat3(skySync.GetCelestialDirection(sky, caster));
		}
	}
	EffectManager::GetSingleton().CaptureTimeOfDay(block, Util::IsGameInterior());
	// The sky's update graded these, on this thread.
	const auto& self = globals::features::effects11;
	block.scatteringSunColor = self.scatteringSunColor;
	block.directLightingUngradeScale = self.directLightingUngradeScale;
	const auto& volumetricLighting = GetGameVolumetricLighting();
	block.volumetricContribution = volumetricLighting.customColor.contribution;
	block.volumetricColor = float3{ volumetricLighting.color.red, volumetricLighting.color.green, volumetricLighting.color.blue };
	if (const auto* imageSpace = CS_ENGINE_READ(ImageSpace, globals::game::imageSpaceManager))
		block.imageSpace = imageSpace->GetRuntimeData().data;
	static const auto* reinhardWhiteScale = CS_ENGINE_READ(Ini, RE::GetINISetting("fReinhardWhiteScale:Display"));
	block.reinhardWhiteScale = reinhardWhiteScale ? reinhardWhiteScale->GetFloat() : 1.0f;
	a_builder.Set(block);
}

void Effects11::SetupPreset()
{
	// The active preset pack decides the preset; without one, or when it is gone, the default stays.
	auto& presetManager = PresetManager::GetSingleton();
	presetManager.DiscoverPresets();
	if (const auto presetId = UnifiedPresetCatalog::GetSingleton().GetActiveEffects11PresetId(); !presetId.empty())
		presetManager.SetActivePreset(presetId);
	EffectManager::GetSingleton().Initialize();
	// No shader has compiled against presetActive yet, so boot skips the Reload.
	resourcesReady = true;
	SyncPresetActive(false);
}

void Effects11::SetupResources()
{
	SunRaysPasses::Get().Setup();
}

void Effects11::Reset()
{
	if (auto& manager = EffectManager::GetSingleton(); manager.IsPresetLoaded())
		if (const auto failure = FxRuntime::Get().PresetFailure())
			manager.FailPreset(*failure);
	if (resourcesReady)
		SyncPresetActive(true);
	SunRaysPasses::Get().ObserveSwitches();
}

void Effects11::SyncPresetActive(bool a_reloadShaders)
{
	PostProcessingMode::ApplyPending();
	PostProcessingMode::ReturnHeld();
	// Nothing of a preset applies while its enbeffect.fx does not work.
	if (auto& manager = EffectManager::GetSingleton(); manager.IsInitialized() && !manager.IsPresetLoaded()) {
		if (presetActive)
			PostProcessingMode::LeaveEffects11();
		else if (IsUseEffectEnabled())
			SetUseEffect(false);
	}
	const bool enabled = IsPresetEnabled();
	if (enabled != presetActive) {
		// UseEffect can also turn on from an ini reload or preset switch; Post Processing must still yield.
		if (enabled)
			PostProcessingMode::Set(PostProcessingMode::Mode::Effects11);
		if (a_reloadShaders)
			globals::shaderCache->Reload([this, enabled] { presetActive = enabled; });
		else
			presetActive = enabled;
	}
	// CheckCommonData only clears this when a hook calls it, which may not happen outside the world.
	if (!presetActive)
		enableEffect = false;
}

float3 Curve(float3 color, float power)
{
	color.x = pow(std::max(color.x, 0.0f), power);
	color.y = pow(std::max(color.y, 0.0f), power);
	color.z = pow(std::max(color.z, 0.0f), power);

	return color;
}

float3 Desaturation(float3 color, float desaturation)
{
	float luminance = color.Dot({ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f });

	color.x = std::max(std::lerp(color.x, luminance, desaturation), 0.0f);
	color.y = std::max(std::lerp(color.y, luminance, desaturation), 0.0f);
	color.z = std::max(std::lerp(color.z, luminance, desaturation), 0.0f);

	return color;
}

float3 Intensity(float3 color, float intensity)
{
	return color * intensity;
}

float3 ColorFilter(float3 color, float3 colorFilter, float colorFilterAmount)
{
	color.x = std::lerp(color.x, 1.0f, colorFilterAmount);
	color.y = std::lerp(color.y, 1.0f, colorFilterAmount);
	color.z = std::lerp(color.z, 1.0f, colorFilterAmount);

	return color * colorFilter;
}

float3 NiToF3(RE::NiColor color)
{
	return { color.red, color.green, color.blue };
}

RE::NiColor F3ToNi(float3 color)
{
	return { color.x, color.y, color.z };
}

/** @brief A time-of-day setting moved from its interpolated value towards its Night value by nightWeight. */
static float GetNightWeightedValue(SettingManager& settingManager, SettingName key, SettingName category, float nightWeight)
{
	const float value = settingManager.GetInterpolatedTimeOfDayValue(key, category);
	return nightWeight > 0.0f ? std::lerp(value, settingManager.GetValue<TimeOfDayValue>(key, category)[TimeOfDayValue::Night], nightWeight) : value;
}

/** @brief Colour counterpart of GetNightWeightedValue. */
static float3 GetNightWeightedColor(SettingManager& settingManager, SettingName key, SettingName category, float nightWeight)
{
	const float3 value = settingManager.GetInterpolatedColorTimeOfDayValue(key, category);
	return nightWeight > 0.0f ? float3::Lerp(value, settingManager.GetValue<ColorTimeOfDayValue>(key, category)[ColorTimeOfDayValue::Night], nightWeight) : value;
}

namespace
{
	constexpr float minColorMean = 1e-4f;
	constexpr float minEffectLightingScale = 0.25f;
	constexpr float maxEffectLightingScale = 8.0f;
	constexpr float maxTransitionCorrection = 8.0f;

	float ColorMean(float3 color)
	{
		return color.Dot({ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f });
	}

	struct GradedTransition
	{
		float pct = 0.0f;
		RE::TESWeather::ColorTime first = RE::TESWeather::ColorTime::kDay;
		RE::TESWeather::ColorTime second = RE::TESWeather::ColorTime::kDay;
		float firstWeight = 1.0f;
	};

	std::optional<GradedTransition> GetGradedTransition(RE::Sky* a_sky)
	{
		const float pct = a_sky->currentWeatherPct;
		if (!(pct > 0.0f && pct < 1.0f) || !a_sky->currentWeather || !a_sky->lastWeather || a_sky->mode.get() != RE::Sky::Mode::kFull ||
			a_sky->extLightingOverride || a_sky->currentRoom || a_sky->previousRoom || Util::IsGameInterior())
			return std::nullopt;

		// The effect manager's weather ids are the render side's.
		const auto& frame = Effects11::GameSideBlock();
		const auto& weatherManager = WeatherManager::GetSingleton();
		if (!SettingManager::GetSingleton().IsWeatherSystemEnabled() ||
			weatherManager.FindWeatherEntry(frame.factors.currentWeatherID) == weatherManager.FindWeatherEntry(frame.factors.lastWeatherID))
			return std::nullopt;

		GradedTransition result{ pct };
		RE::Sky::COLOR_BLEND timeBlend{};
		a_sky->FillColorBlend(timeBlend, a_sky->currentWeather, pct, result.first, result.second);
		result.firstWeight = std::clamp(timeBlend.blend[0] + timeBlend.blend[2], 0.0f, 1.0f);
		return result;
	}

	RE::NiColor BlendColorTimes(const RE::Sky* a_sky, RE::Color a_first, RE::Color a_second, float a_firstWeight)
	{
		RE::Sky::COLOR_BLEND blend{};
		blend.RGBVal[0] = a_first;
		blend.RGBVal[1] = a_second;
		blend.blend[0] = a_firstWeight;
		blend.blend[1] = 1.0f - a_firstWeight;
		RE::NiColor result;
		a_sky->SetColor(result, &blend, 0.0f);
		return result;
	}

	float CorrectTransition(float a_graded, float a_target, float a_blended)
	{
		return a_blended > minColorMean ? a_graded * std::clamp(a_target / a_blended, 0.0f, maxTransitionCorrection) : a_graded;
	}

	RE::NiColor CorrectTransition(const RE::NiColor& a_graded, const RE::NiColor& a_target, const RE::NiColor& a_blended)
	{
		return { CorrectTransition(a_graded.red, a_target.red, a_blended.red),
			CorrectTransition(a_graded.green, a_target.green, a_blended.green),
			CorrectTransition(a_graded.blue, a_target.blue, a_blended.blue) };
	}

	/** @brief Sun scattering tint from a sun colour before SunIntensity, which only scales the sun itself. */
	float3 SunScatteringTint(const float3& a_sunColor)
	{
		// Normalized only when brighter than 1: a dim sun (e.g. at dusk) keeps the scattering dim
		const float sunColorPeak = std::max({ a_sunColor.x, a_sunColor.y, a_sunColor.z, 1.0f });
		return { std::max(a_sunColor.x, 0.0f) / sunColorPeak, std::max(a_sunColor.y, 0.0f) / sunColorPeak, std::max(a_sunColor.z, 0.0f) / sunColorPeak };
	}
}

RE::NiColor Effects11::GradeSunlight(const RE::NiColor& a_color) const
{
	// Interior Sun cells keep the incoming sunlight colour and intensity
	if (!enableEffect || InInteriorSunCell())
		return a_color;

	auto& settingManager = SettingManager::GetSingleton();

	// A near-zero scale would blow up the divide below, so treat it as unset
	static constexpr float minSunlightScale = 1e-3f;
	float sunlightScale = 1.0f;
	if (const auto& frame = GameSideBlock(); frame.hasSky) {
		const float rawSunlightScale = frame.imageSpace.baseData.hdr.sunlightScale;
		sunlightScale = rawSunlightScale > minSunlightScale ? rawSunlightScale : 1.0f;
	}

	// Sky Sync lights from the night sunlight colour once the sun sets, so grade it as night too
	const float nightWeight = globals::features::skySync.GetLightNightWeight();
	auto lightingValue = [&](SettingName key) { return GetNightWeightedValue(settingManager, key, "ENVIRONMENT", nightWeight); };

	float3 color = NiToF3(a_color) * sunlightScale;
	color = Curve(color, lightingValue("DirectLightingCurve"));
	color = Desaturation(color, lightingValue("DirectLightingDesaturation"));
	color = ColorFilter(color, GetNightWeightedColor(settingManager, "DirectLightingColorFilter", "ENVIRONMENT", nightWeight), lightingValue("DirectLightingColorFilterAmount"));
	color = Intensity(color, lightingValue("DirectLightingIntensity"));
	return F3ToNi(color / sunlightScale);
}

float3 Effects11::GradeSkyColors(std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_colors) const
{
	auto& settingManager = SettingManager::GetSingleton();

	float rawSunMean = 0.0f;
	float sunGradingRatio = 1.0f;
	if (!InInteriorSunCell()) {
		auto& dirLightColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSunlight];
		rawSunMean = ColorMean(NiToF3(dirLightColor));
		dirLightColor = GradeSunlight(dirLightColor);
		sunGradingRatio = rawSunMean > minColorMean ? ColorMean(NiToF3(dirLightColor)) / rawSunMean : 1.0f;
	}

	{
		auto& effectLightingColor = a_colors[(uint)RE::TESWeather::ColorTypes::kEffectLighting];
		const float ambientMean = ColorMean(NiToF3(a_colors[(uint)RE::TESWeather::ColorTypes::kAmbient]));
		const float ambientGradingRatio = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingIntensity", "ENVIRONMENT");
		const float totalMean = rawSunMean + ambientMean;
		const float sunShare = !Util::IsGameInterior() && totalMean > minColorMean ? rawSunMean / totalMean : 0.0f;
		const float scale = std::clamp(std::lerp(ambientGradingRatio, sunGradingRatio, sunShare), minEffectLightingScale, maxEffectLightingScale);
		effectLightingColor = F3ToNi(NiToF3(effectLightingColor) * scale);
	}

	// A preset handing fog to CS leaves the vanilla fog values for Exponential Height Fog's scene settings
	if (!IsHandedOff(E11Handoff::Feature::HeightFog)) {
		auto& fogFarColor = a_colors[(uint)RE::TESWeather::ColorTypes::kFogFar];

		auto fogFarColorF3 = NiToF3(fogFarColor);

		auto fogColorCurve = settingManager.GetInterpolatedTimeOfDayValue("FogColorCurve", "ENVIRONMENT");
		auto fogColorMultiplier = settingManager.GetInterpolatedTimeOfDayValue("FogColorMultiplier", "ENVIRONMENT");

		auto fogColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("FogColorFilter", "ENVIRONMENT");
		auto fogColorFilterAmount = settingManager.GetInterpolatedTimeOfDayValue("FogColorFilterAmount", "ENVIRONMENT");

		fogFarColorF3 = Curve(fogFarColorF3, fogColorCurve);
		fogFarColorF3 = ColorFilter(fogFarColorF3, fogColorFilter, fogColorFilterAmount);
		fogFarColorF3 = Intensity(fogFarColorF3, fogColorMultiplier);

		fogFarColor = F3ToNi(fogFarColorF3);

		auto& fogNearColor = a_colors[(uint)RE::TESWeather::ColorTypes::kFogNear];

		auto fogNearColorF3 = NiToF3(fogNearColor);

		fogNearColorF3 = Curve(fogNearColorF3, fogColorCurve);
		fogNearColorF3 = ColorFilter(fogNearColorF3, fogColorFilter, fogColorFilterAmount);
		fogNearColorF3 = Intensity(fogNearColorF3, fogColorMultiplier);

		fogNearColor = F3ToNi(fogNearColorF3);
	}

	float3 sunTint = scatteringSunColor;
	if (enableEffect) {
		{
			auto& sunColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSun];

			auto sunColorF3 = NiToF3(sunColor);

			sunColorF3 = Desaturation(sunColorF3, settingManager.GetInterpolatedTimeOfDayValue("SunDesaturation", "SKY"));
			sunColorF3 = ColorFilter(sunColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("SunColorFilter", "SKY"), 0.0f);

			sunTint = SunScatteringTint(sunColorF3);

			sunColorF3 = Intensity(sunColorF3, settingManager.GetInterpolatedTimeOfDayValue("SunIntensity", "SKY"));

			sunColor = F3ToNi(sunColorF3);
		}

		{
			auto& moonColor = a_colors[(uint)RE::TESWeather::ColorTypes::kMoonGlare];

			// Sky Sync tints the moons from night colours once the sun sets, so grade them towards night by the same weight
			const float nightWeight = globals::features::skySync.GetMoonNightWeight();
			auto moonValue = [&](SettingName key) { return GetNightWeightedValue(settingManager, key, "SKY", nightWeight); };

			auto moonColorF3 = NiToF3(moonColor);

			moonColorF3 = Curve(moonColorF3, moonValue("MoonCurve"));
			moonColorF3 = Desaturation(moonColorF3, moonValue("MoonDesaturation"));
			moonColorF3 = ColorFilter(moonColorF3, GetNightWeightedColor(settingManager, "MoonColorFilter", "SKY", nightWeight), 0.0f);
			moonColorF3 = Intensity(moonColorF3, moonValue("MoonIntensity"));

			moonColor = F3ToNi(moonColorF3);
		}

		{
			auto& sunGlareColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSunGlare];

			auto sunGlareColorF3 = NiToF3(sunGlareColor);

			sunGlareColorF3 = Intensity(sunGlareColorF3, settingManager.GetInterpolatedTimeOfDayValue("GlowIntensity", "SUNGLARE"));

			sunGlareColor = F3ToNi(sunGlareColorF3);
		}

		if (settingManager.GetValue<bool>("EnableWater", "EFFECT")) {
			auto& waterColor = a_colors[(uint)RE::TESWeather::ColorTypes::kWaterMultiplier];

			auto waterColorF3 = NiToF3(waterColor);

			waterColorF3 = Intensity(waterColorF3, settingManager.GetInterpolatedTimeOfDayValue("Brightness", "WATER"));

			waterColor = F3ToNi(waterColorF3);
		}

		float gradientIntensity = settingManager.GetInterpolatedTimeOfDayValue("GradientIntensity", "SKY");
		float gradientDesaturation = settingManager.GetInterpolatedTimeOfDayValue("GradientDesaturation", "SKY");

		{
			auto& horizonColor = a_colors[(uint)RE::TESWeather::ColorTypes::kHorizon];
			auto horizonColorF3 = NiToF3(horizonColor);

			horizonColorF3 = Curve(horizonColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientHorizonCurve", "SKY"));
			horizonColorF3 = ColorFilter(horizonColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientHorizonColorFilter", "SKY"), 0.0f);
			horizonColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientHorizonIntensity", "SKY") * gradientIntensity;
			horizonColorF3 = Desaturation(horizonColorF3, gradientDesaturation);

			horizonColor = F3ToNi(horizonColorF3);
		}

		{
			auto& lowerColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSkyLower];
			auto lowerColorF3 = NiToF3(lowerColor);

			lowerColorF3 = Curve(lowerColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientMiddleCurve", "SKY"));
			lowerColorF3 = ColorFilter(lowerColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientMiddleColorFilter", "SKY"), 0.0f);
			lowerColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientMiddleIntensity", "SKY") * gradientIntensity;
			lowerColorF3 = Desaturation(lowerColorF3, gradientDesaturation);

			lowerColor = F3ToNi(lowerColorF3);
		}

		{
			auto& upperColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSkyUpper];
			auto upperColorF3 = NiToF3(upperColor);

			upperColorF3 = Curve(upperColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientTopCurve", "SKY"));
			upperColorF3 = ColorFilter(upperColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientTopColorFilter", "SKY"), 0.0f);
			upperColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientTopIntensity", "SKY") * gradientIntensity;
			upperColorF3 = Desaturation(upperColorF3, gradientDesaturation);

			upperColor = F3ToNi(upperColorF3);
		}
	}

	return sunTint;
}

void Effects11::BlendGradedWeathers(RE::Sky* a_sky, std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_graded) const
{
	const auto transition = GetGradedTransition(a_sky);
	if (!transition)
		return;

	using ColorTypes = RE::TESWeather::ColorTypes;
	using ColorTime = RE::TESWeather::ColorTime;
	using SkyColors = std::array<RE::NiColor, ColorTypes::kTotal>;

	const bool nightSunlight = globals::features::skySync.GetLightNightWeight() >= 1.0f;
	const float moonNightWeight = globals::features::skySync.GetMoonNightWeight();
	auto weatherColors = [&](const RE::TESWeather* a_weather) {
		auto night = [&](uint32_t a_type) {
			const auto color = a_weather->colorData[a_type][ColorTime::kNight];
			return BlendColorTimes(a_sky, color, color, 1.0f);
		};

		SkyColors result;
		for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
			result[type] = BlendColorTimes(a_sky, a_weather->colorData[type][transition->first], a_weather->colorData[type][transition->second], transition->firstWeight);
		if (nightSunlight)
			result[ColorTypes::kSunlight] = night(ColorTypes::kSunlight);
		auto& moonGlare = result[ColorTypes::kMoonGlare];
		moonGlare += (night(ColorTypes::kMoonGlare) - moonGlare) * moonNightWeight;
		return result;
	};

	const float pct = transition->pct;
	SkyColors lastColors = weatherColors(a_sky->lastWeather);
	SkyColors currentColors = weatherColors(a_sky->currentWeather);
	SkyColors blendedColors;
	for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
		blendedColors[type] = lastColors[type] * (1.0f - pct) + currentColors[type] * pct;

	GradeSkyColors(blendedColors);
	{
		SettingManager::ScopedWeatherBlend lastBlend(0.0f);
		GradeSkyColors(lastColors);
	}
	{
		SettingManager::ScopedWeatherBlend currentBlend(1.0f);
		GradeSkyColors(currentColors);
	}

	for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
		a_graded[type] = CorrectTransition(a_graded[type], lastColors[type] * (1.0f - pct) + currentColors[type] * pct, blendedColors[type]);
}

void Effects11::OverrideWeather(RE::Sky* a_sky)
{
	if (!a_sky) {
		return;
	}

	auto& settingManager = SettingManager::GetSingleton();

	auto& colors = a_sky->skyColor;
	const float3 ungradedDirLightColor = NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSunlight]);

	float3 sunTint = GradeSkyColors(colors);
	BlendGradedWeathers(a_sky, colors);

	// The transition correction rescales kSun, so derive the tint from the corrected colour
	const float sunIntensity = settingManager.GetInterpolatedTimeOfDayValue("SunIntensity", "SKY");
	if (enableEffect && sunIntensity > minColorMean)
		sunTint = SunScatteringTint(NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSun]) / sunIntensity);

	// The game lights its VL with this colour too, but ENB presets tune [GAMEVOLUMETRICRAYS] against the ungraded sunlight
	{
		const float3 gradedDirLightColor = NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSunlight]);
		static constexpr float minGradedChannel = 1e-6f;
		auto ungradeScale = [](float a_ungraded, float a_graded) { return a_graded > minGradedChannel ? a_ungraded / a_graded : 1.0f; };
		directLightingUngradeScale = float3{ ungradeScale(ungradedDirLightColor.x, gradedDirLightColor.x), ungradeScale(ungradedDirLightColor.y, gradedDirLightColor.y),
			ungradeScale(ungradedDirLightColor.z, gradedDirLightColor.z) };
	}
	scatteringSunColor = sunTint;

	if (!IsHandedOff(E11Handoff::Feature::HeightFog)) {
		{
			a_sky->fogPower *= settingManager.GetInterpolatedTimeOfDayValue("FogCurveMultiplier", "ENVIRONMENT");
		}

		{
			auto fogAmountMultiplier = settingManager.GetInterpolatedTimeOfDayValue("FogAmountMultiplier", "ENVIRONMENT");
			fogAmountMultiplier = std::max(fogAmountMultiplier, 1e-4f);

			a_sky->fogNear /= fogAmountMultiplier;
			a_sky->fogFar /= fogAmountMultiplier;
		}
	}

	if (enableEffect) {
		// CloudsIntensity and CloudsColorFilter are applied by the sky shader, after CloudsCurve
		if (auto clouds = a_sky->clouds) {
			auto cloudsOpacity = settingManager.GetInterpolatedTimeOfDayValue("CloudsOpacity", "SKY");

			for (uint16_t i = 0; i < clouds->numLayers; i++)
				clouds->alphas[i] *= cloudsOpacity;
		}
	}

	// Cells lit by Interior Sun keep the game's rays, so scene and Interior Sun settings still shape the beams. Elsewhere,
	// presets zero [GAMEVOLUMETRICRAYS] interior values since vanilla interiors have no sun VL; keep the game's value there
	if (!InInteriorSunCell()) {
		auto applyMultiplier = [interior = Util::IsGameInterior()](float& a_value, float a_multiplier) {
			if (!interior || a_multiplier > 0.0f)
				a_value *= a_multiplier;
		};
		auto& volumetricLighting = GetGameVolumetricLighting();
		applyMultiplier(volumetricLighting.intensity, settingManager.GetInterpolatedTimeOfDayValue("Intensity", "GAMEVOLUMETRICRAYS"));
		applyMultiplier(volumetricLighting.samplingRepartition.rangeFactor, settingManager.GetInterpolatedTimeOfDayValue("RangeFactor", "GAMEVOLUMETRICRAYS"));
	}
}

void Effects11::CheckCommonData()
{
	if (!IsActive()) {
		enableEffect = false;
		return;
	}
	// The common data is the render side's. The Sky::Update hooks run while the render thread reads it, so they only read it too.
	if (ThreadSide::GameSideOfRunningSplit())
		return;

	static Util::FrameChecker checker;
	if (checker.IsNewFrame()) {
		auto& settingManager = SettingManager::GetSingleton();
		auto& effectManager = EffectManager::GetSingleton();

		enableEffect = !globals::state->IsFullScreenMenuOpen() && effectManager.IsPresetLoaded();

		effectManager.UpdateCommonData();

		settingManager.SetFactors(FrameBlock().factors);

		pointLighting.curve = settingManager.GetInterpolatedTimeOfDayValue("PointLightingCurve", "ENVIRONMENT");
		pointLighting.desaturation = settingManager.GetInterpolatedTimeOfDayValue("PointLightingDesaturation", "ENVIRONMENT");
		pointLighting.intensity = settingManager.GetInterpolatedTimeOfDayValue("PointLightingIntensity", "ENVIRONMENT");
	}
}

void Effects11::OverridePointLightColor(float3& a_color)
{
	a_color = Curve(a_color, pointLighting.curve);
	a_color = Desaturation(a_color, pointLighting.desaturation);
	a_color = Intensity(a_color, pointLighting.intensity);
}

void Effects11::OverrideAmbientLighting(DirectionalAmbientColors& DirectionalAmbientColors)
{
	auto& settingManager = SettingManager::GetSingleton();
	const float desaturation = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingDesaturation", "ENVIRONMENT");
	const float intensity = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingIntensity", "ENVIRONMENT");

	auto& colors = DirectionalAmbientColors.directionalAmbientColors;
	// ENB desaturates only side 3 (Y-), not the whole cube
	auto& desaturatedSide = colors[1][1];
	desaturatedSide = F3ToNi(Desaturation(NiToF3(desaturatedSide), desaturation));

	for (auto& axis : colors) {
		for (auto& ambientLightingColor : axis)
			ambientLightingColor = F3ToNi(Intensity(NiToF3(ambientLightingColor), intensity));
	}
}

void Effects11::BlendGradedAmbient(RE::Sky* a_sky, DirectionalAmbientColors& a_graded)
{
	const auto transition = GetGradedTransition(a_sky);
	if (!transition)
		return;

	auto weatherAmbient = [&](const RE::TESWeather* a_weather) {
		auto axes = [](const RE::BGSDirectionalAmbientLightingColors::Directional& a_directional) { return std::array{ a_directional.x, a_directional.y, a_directional.z }; };
		const auto firstAxes = axes(a_weather->directionalAmbientLightingColors[transition->first].directional);
		const auto secondAxes = axes(a_weather->directionalAmbientLightingColors[transition->second].directional);

		DirectionalAmbientColors result;
		for (size_t axis = 0; axis < firstAxes.size(); ++axis) {
			result.directionalAmbientColors[axis][0] = BlendColorTimes(a_sky, firstAxes[axis].max, secondAxes[axis].max, transition->firstWeight);
			result.directionalAmbientColors[axis][1] = BlendColorTimes(a_sky, firstAxes[axis].min, secondAxes[axis].min, transition->firstWeight);
		}
		return result;
	};

	const float pct = transition->pct;
	DirectionalAmbientColors lastAmbient = weatherAmbient(a_sky->lastWeather);
	DirectionalAmbientColors currentAmbient = weatherAmbient(a_sky->currentWeather);
	DirectionalAmbientColors blendedAmbient;
	for (size_t axis = 0; axis < 3; ++axis) {
		for (size_t side = 0; side < 2; ++side)
			blendedAmbient.directionalAmbientColors[axis][side] = lastAmbient.directionalAmbientColors[axis][side] * (1.0f - pct) + currentAmbient.directionalAmbientColors[axis][side] * pct;
	}

	OverrideAmbientLighting(blendedAmbient);
	{
		SettingManager::ScopedWeatherBlend lastBlend(0.0f);
		OverrideAmbientLighting(lastAmbient);
	}
	{
		SettingManager::ScopedWeatherBlend currentBlend(1.0f);
		OverrideAmbientLighting(currentAmbient);
	}

	for (size_t axis = 0; axis < 3; ++axis) {
		for (size_t side = 0; side < 2; ++side) {
			auto& graded = a_graded.directionalAmbientColors[axis][side];
			graded = CorrectTransition(graded, lastAmbient.directionalAmbientColors[axis][side] * (1.0f - pct) + currentAmbient.directionalAmbientColors[axis][side] * pct,
				blendedAmbient.directionalAmbientColors[axis][side]);
		}
	}
}

const SettingManager::Factors* Effects11::GameFactors() const
{
	return IsActive() && ThreadSide::GameSideOfRunningSplit() && Snapshot::Building() ? &GameSideBlock().factors : nullptr;
}

void Effects11::OnSkyUpdateColors(RE::Sky* a_sky)
{
	const SettingManager::ScopedFactors factors(GameFactors());
	CheckCommonData();
	if (enableEffect)
		OverrideWeather(a_sky);
}

bool Effects11::WantsTonemapOwnership()
{
	CheckCommonData();

	// The initialized check must be part of ownership, not just of rendering: if it were only
	// checked at render time, the arbiter would still report Effects11 as the owner while the
	// vanilla pass ran, having already stripped Post Processing's tonemap flag and skipped its
	// pipeline for that frame.
	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized() || !effectManager.IsPresetLoaded())
		return false;

	// Post Processing tonemapping and Effects 11 tonemapping cannot share the frame; when PP
	// wants ownership, this preset yields (avoids a black screen). Only asked with no main or loading menu open.
	auto& postProcessing = globals::features::postProcessing;
	if (postProcessing.loaded && postProcessing.WantsTonemapOwnership(false))
		return false;

	return enableEffect && !SettingManager::GetSingleton().GetValue<bool>("UseOriginalPostProcessing", "EFFECT");
}

bool Effects11::ReplacedTonemapperThisFrame() const
{
	return FxRuntime::Get().RanThisFrame();
}

void Effects11::ModifySky(std::uint32_t a_skyObjectType)
{
	// State::UpdateSkyShaderPermutation ran first and already flagged both the sun disc and its
	// glare; only narrow that to the disc when a preset is actually driving the procedural sun
	if (!enableEffect)
		return;

	auto state = globals::state;

	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);

	if (static_cast<RE::BSSkyShaderProperty::SkyObject>(a_skyObjectType) == RE::BSSkyShaderProperty::SkyObject::SO_SUN) {
		state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);
	}
}

bool Effects11::DrawsVolumetricRays() const
{
	// The apply pass lights the rays with SunColor, which is premultiplied by the sun's visibility,
	// so with the sun faded out (overcast, rain, fog, night) the passes would only add black
	const auto& frame = FrameBlock();
	return SkyDrawsRays(*this, frame) && frame.sunVisibility > 0.0f && SettingManager::GetSingleton().GetValue<bool>("EnableVolumetricRays", "EFFECT");
}

std::optional<Effects11::SunRaysConstants> Effects11::SunRays()
{
	const auto& frame = FrameBlock();
	if (!SkyDrawsRays(*this, frame))
		return std::nullopt;

	auto& settingManager = SettingManager::GetSingleton();
	const bool sunRays = settingManager.GetValue<bool>("EnableSunRays", "EFFECT");
	const bool moonRays = settingManager.GetValue<bool>("EnableMoonRays", "EFFECT");
	if (!sunRays && !moonRays)
		return std::nullopt;

	const PerFrame perFrame = GetCommonBufferData();
	SunRaysLight light;
	if (!SelectSunRaysLight(frame, perFrame, sunRays, moonRays, light))
		return std::nullopt;

	const float lightPeak = std::max({ light.color.x, light.color.y, light.color.z });
	if (lightPeak <= 1e-4f || light.billboardTan <= 0.0f)
		return std::nullopt;

	const auto viewProj = Snapshot::FrameCamera::Post().GetCameraViewProj().Transpose();
	const auto clip = DirectX::SimpleMath::Vector4::Transform(DirectX::SimpleMath::Vector4(light.direction.x, light.direction.y, light.direction.z, 0.0f), viewProj);
	if (clip.w <= 1e-6f)
		return std::nullopt;

	// Past this the blur no longer reaches the screen from the light's projected position
	static constexpr float maxLightNdcOffset = 2.5f;
	const float2 lightNdc = { clip.x / clip.w, clip.y / clip.w };
	if (std::max(std::abs(lightNdc.x), std::abs(lightNdc.y)) >= maxLightNdcOffset)
		return std::nullopt;

	// Step counts are indexed by [RAYS] Quality + 2, blur factors by Type, or MoonType for moon rays
	static constexpr uint32_t blurSteps[3][5] = { { 7, 6, 5, 4, 4 }, { 7, 6, 6, 5, 4 }, { 7, 7, 6, 5, 4 } };
	static constexpr uint32_t compositeSteps[5] = { 8, 8, 7, 6, 4 };
	static constexpr float shortBlur[5] = { 0.15f, 0.3f, 0.6f, 0.3f, 0.9f };
	static constexpr float longBlur[5] = { 0.4f, 0.7f, 0.6f, 1.0f, 0.9f };
	const int qualityIndex = std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>("Quality", "RAYS"))) + 2, 0, 4);
	const int type = std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>(light.isSun ? SettingName("Type") : SettingName("MoonType"), "RAYS"))), 0, 4);

	SunRaysConstants passes{};
	SunRaysData data{};
	data.LightUV = float2{ lightNdc.x * 0.5f + 0.5f, 0.5f - lightNdc.y * 0.5f };
	data.LightDirection = float3{ light.direction.x, light.direction.y, light.direction.z };
	data.LightBillboardTan = light.billboardTan;
	data.RaysColor = GetSunRaysColor(light, lightPeak, perFrame.VolumetricRaysSkyColor);
	data.MaskBrightness = lightPeak;
	data.MaskExponent = light.maskExponent;
	passes[0] = data;

	data.BlurFactor = shortBlur[type];
	data.StepCount = blurSteps[0][qualityIndex];
	passes[1] = data;

	data.BlurFactor = longBlur[type];
	data.StepCount = blurSteps[1][qualityIndex];
	data.WeightedSteps = 1;
	data.UseNoise = 1;
	passes[2] = data;

	data.BlurFactor = shortBlur[type];
	data.StepCount = blurSteps[2][qualityIndex];
	data.WeightedSteps = 0;
	passes[3] = data;

	data.StepCount = compositeSteps[qualityIndex];
	data.UseNoise = qualityIndex == 4;
	passes[4] = data;

	return passes;
}
