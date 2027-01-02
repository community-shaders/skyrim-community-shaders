#include "SkySync.h"
#include "../I18n/I18n.h"
#include "Compat/Compat.h"
#include "Diagnostics/Capture/Helpers.h"
#include "RE/B/BSVolumetricLightingRenderData.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "LinearLighting.h"
#include "Utils/Climate.h"
#include "Utils/Game.h"
#include "Utils/GameThread.h"
#include "Utils/ThreadSide.h"

#define I18N_KEY_PREFIX "feature.sky_sync."

#include "PhysicalSky.h"
#include "Simulation/Step.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SkySync::Settings,
	Enabled,
	OverrideSkyNorth,
	SkyNorthAngle,
	UseAlternateSunPath,
	MoonLightSource,
	SunPath,
	CustomAngle,
	MinShadowElevation,
	ShadowTransitionDuration,
	DimSunlightUnderHorizon,
	DimVolumetricLighting,
	HorizonFadeHours,
	HorizonFadeElevation,
	HorizonElevation,
	NewMoonIntensity,
	CrescentMoonIntensity,
	FullMoonIntensity,
	DisabledWorldspaces)

SkySync::SkySync()
{
	CS_BIND_SETTINGS("SkySync", settings, Enabled, UseAlternateSunPath, MoonLightSource, SunPath, CustomAngle, MinShadowElevation,
		ShadowTransitionDuration, DimSunlightUnderHorizon, DimVolumetricLighting, HorizonFadeHours, HorizonFadeElevation, HorizonElevation,
		NewMoonIntensity, CrescentMoonIntensity, FullMoonIntensity, OverrideSkyNorth, SkyNorthAngle);
}

void SkySync::DrawSettings()
{
	const char* sunPathNames[] = {
		T(TKEY("sun_path_southern"), "Southern Sky"),
		T(TKEY("sun_path_northern"), "Northern Sky"),
		T(TKEY("sun_path_vanilla"), "Vanilla"),
		T(TKEY("sun_path_custom"), "Custom")
	};
	const char* moonLightSourceNames[] = {
		T(TKEY("moon_light_source_brightest"), "Brightest"),
		T(TKEY("moon_light_source_masser"), "Masser"),
		T(TKEY("moon_light_source_secunda"), "Secunda")
	};

	Util::Checkbox(T(TKEY("enabled"), "Enabled"), settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("enabled_tooltip"), "Enable or disable Sky Sync features."));
	}

	Util::Checkbox(T(TKEY("use_alternate_sun_path"), "Use alternate sun path"), settings.UseAlternateSunPath);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("use_alternate_sun_path_tooltip"), "Calculate sun position based on time of day and season instead of vanilla movement."));
	}

	if (settings.UseAlternateSunPath) {
		Util::SliderInt(T(TKEY("sun_path"), "Sun path"), settings.SunPath, 0, static_cast<uint8_t>(SunPath::Count) - 1, sunPathNames[settings.SunPath.Get()], ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("sun_path_tooltip"), "Choose the trajectory the sun takes across the sky."));
		}

		if (settings.SunPath == static_cast<int32_t>(SunPath::Custom)) {
			Util::SliderFloat(T(TKEY("custom_angle"), "Custom angle"), settings.CustomAngle, -90.0f, 90.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted(T(TKEY("custom_angle_tooltip"), "Set a custom angle for the sun's trajectory."));
			}
		}
	}

	Util::SliderInt(T(TKEY("moon_light_source"), "Moon light source"), settings.MoonLightSource, 0, static_cast<uint8_t>(MoonLightSource::Count) - 1, moonLightSourceNames[settings.MoonLightSource.Get()], ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("moon_light_source_tooltip"), "Select which moon casts shadows during the night."));
	}

	Util::SliderFloat(T(TKEY("min_shadow_elevation"), "Min Shadow Elevation"), settings.MinShadowElevation, 0.0f, 45.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("min_shadow_elevation_tooltip"), "The minimum angle sunlight will set to. Caps shadow length. Higher = shorter shadows at sunset/sunrise."));
	}

	Util::SliderFloat(T(TKEY("shadow_transition_duration"), "Shadow Transition Duration"), settings.ShadowTransitionDuration, 0.0f, 500.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shadow_transition_duration_tooltip"), "How long (in game-time units) the shadow direction takes to fade between sources. 300 = ~15 seconds at timescale 20."));
	}

	Util::SliderFloat(T(TKEY("horizon_elevation"), "Effective Horizon"), settings.HorizonElevation, MinHorizonElevation, 0.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("horizon_elevation_tooltip"), "Elevation treated as the horizon, where light fades to zero and the sun and moons hand over. Lower it to let the light fade out slightly below the visible horizon."));
	}

	Util::Checkbox(T(TKEY("dim_sunlight_under_horizon"), "Dim Sunlight Under Horizon"), settings.DimSunlightUnderHorizon);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("dim_sunlight_under_horizon_tooltip"), "Fade directional light to zero as the sun or moon approaches the horizon."));
	}

	Util::Checkbox(T(TKEY("fade_volumetric_lighting"), "Fade Volumetric Lighting"), settings.DimVolumetricLighting);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("fade_volumetric_lighting_tooltip"), "Also fade volumetric lighting with the directional dim around dawn and dusk."));
	}

	if (settings.DimSunlightUnderHorizon || settings.DimVolumetricLighting) {
		Util::SliderFloat(T(TKEY("horizon_fade_duration"), "Moonlight Fade Duration"), settings.HorizonFadeHours, 0.0f, MaxHorizonFadeHours, "%.1f h", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("horizon_fade_duration_tooltip"), "How long (in game hours) moonlight takes to fade in once a moon casts shadows."));
		}

		Util::SliderFloat(T(TKEY("horizon_fade_elevation"), "Horizon Fade Elevation"), settings.HorizonFadeElevation, 0.0f, MaxHorizonFadeElevation, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("horizon_fade_elevation_tooltip"), "Height above the horizon at which the sun or moon light starts fading out. Higher = longer fade."));
		}
	}

	Util::SliderFloat(T(TKEY("new_moon_intensity"), "New Moon Intensity"), settings.NewMoonIntensity, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	Util::SliderFloat(T(TKEY("crescent_intensity"), "Crescent Intensity"), settings.CrescentMoonIntensity, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	Util::SliderFloat(T(TKEY("full_moon_intensity"), "Full Moon Intensity"), settings.FullMoonIntensity, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);

	Util::Checkbox(T(TKEY("override_sky_north"), "Override Sky North"), settings.OverrideSkyNorth);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("override_sky_north_tooltip"), "Set the north heading for the sky and its lighting. The compass keeps the cell's original north."));
	if (settings.OverrideSkyNorth)
		Util::SliderFloat(T(TKEY("sky_north_angle"), "Sky North Angle"), settings.SkyNorthAngle, 0.0f, 360.0f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);

	if (ImGui::TreeNodeEx(T(TKEY("disabled_worldspaces"), "Disabled Worldspaces"), ImGuiTreeNodeFlags_None)) {
		Util::TextUnformattedDisabled(T(TKEY("disabled_worldspaces_hint"), "Sky Sync leaves lighting to vanilla in these worldspaces."));

		if (Util::WorldspaceListEditor(settings.DisabledWorldspaces))
			PublishDisabledWorldspaces();

		ImGui::TreePop();
	}
}

void SkySync::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.SkyNorthAngle = std::clamp(settings.SkyNorthAngle.Get(), 0.0f, 360.0f);
	settings.MoonLightSource = std::clamp(settings.MoonLightSource.Get(), static_cast<int32_t>(MoonLightSource::Brightest), static_cast<int32_t>(MoonLightSource::Secunda));
	settings.SunPath = std::clamp(settings.SunPath.Get(), static_cast<int32_t>(SunPath::Southern), static_cast<int32_t>(SunPath::Custom));
	settings.CustomAngle = std::clamp(settings.CustomAngle.Get(), -90.0f, 90.0f);
	settings.MinShadowElevation = std::clamp(settings.MinShadowElevation.Get(), 0.0f, 45.0f);
	settings.HorizonFadeHours = std::clamp(settings.HorizonFadeHours.Get(), 0.0f, MaxHorizonFadeHours);
	settings.HorizonFadeElevation = std::clamp(settings.HorizonFadeElevation.Get(), 0.0f, MaxHorizonFadeElevation);
	settings.HorizonElevation = std::clamp(settings.HorizonElevation.Get(), MinHorizonElevation, 0.0f);
	PublishDisabledWorldspaces();
}

void SkySync::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SkySync::RestoreDefaultSettings()
{
	settings = {};
	PublishDisabledWorldspaces();
}

void SkySync::PublishDisabledWorldspaces()
{
	GameThread::Queue("Sky Sync's disabled worldspaces", [this, list = settings.DisabledWorldspaces]() mutable {
		disabledWorldspaces.Set(std::move(list));
	});
}

void SkySync::PostPostLoad()
{
	if (Util::Moon::IsMoonAndStarsLoaded())
		logger::info("[Sky Sync] Moon and Stars detected, compatibility enabled");

	if (Compat::IsLoaded(Compat::Mod::Evlas)) {
		DisableOnConflict("EVLaS");
		return;
	}

	stl::detour_thunk<Sky_Update>(REL::RelocationID(25682, 26229));
	Util::SetCelestialTransitionHandlerAvailable(true);
	Snapshot::RegisterCapture(&SkySync::Capture);
	Diagnostics::Capture::RegisterSnapshot("skysync.json", Diagnostics::Capture::Thread::Game, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::skySync.DescribeState(); });

	gSunPosition = reinterpret_cast<RE::NiPoint3*>(REL::RelocationID(527924, 414871).address());

	gVolumetricLighting = reinterpret_cast<RE::BSVolumetricLightingRenderData*>(
		REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));

	logger::info("[Sky Sync] Installed hooks");
}

void SkySync::DataLoaded()
{
	const auto data = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
	if (data && (data->LookupLoadedModByName("DVLaSS.esp"sv) || data->LookupLoadedLightModByName("DVLaSS.esp"sv)))
		DisableOnConflict("DVLaSS");

	if (const auto collection = CS_ENGINE_READ(Ini, globals::game::gameSettingCollection)) {
		gSunAlphaTransTime = collection->GetSetting("fSunAlphaTransTime");
		gWeatherFlashDirectional = collection->GetSetting("fWeatherFlashDirectional");
	}
}

std::string SkySync::DescribeState() const
{
	static constexpr std::array kNames{ "Sun", "Masser", "Secunda", "Zenith" };
	const auto name = [](Caster a_caster) { return kNames[static_cast<std::size_t>(a_caster)]; };
	const auto vector = [](const RE::NiPoint3& a_value) { return json{ a_value.x, a_value.y, a_value.z }; };
	json j;
	j["enabled"] = settings.Enabled.Adopted();
	j["steersLight"] = active;
	j["interiorCell"] = currentCellInterior;
	j["worldspaceDisabled"] = worldspaceDisabled;
	j["interiorCelestialsRequested"] = interiorCelestialsRequested.load();
	j["gameHour"] = lastGameHour;
	auto& fader = j["shadowCaster"];
	fader["source"] = name(shadowFader.source);
	fader["target"] = name(shadowFader.target);
	fader["transitioning"] = shadowFader.transitioning;
	fader["progress"] = shadowFader.Progress(settings.ShadowTransitionDuration.Adopted());
	fader["direction"] = vector(shadowFader.currentDir);
	fader["intensity"] = shadowFader.intensityFactor;
	fader["casterFade"] = shadowFader.casterFade;
	fader["immediateTransitionReady"] = immediateTransitionReady;
	for (std::size_t i = 0; i < BodyCount; ++i)
		j["bodies"][kNames[i]] = { { "direction", vector(rawDirections[i]) }, { "color", { colors[i].x, colors[i].y, colors[i].z, colors[i].w } } };
	j["horizonDim"] = currentDim;
	j["sunBelowHorizon"] = sunBelowHorizon;
	j["moonlightFade"] = moonlightFade;
	j["skyRotation"] = { { "applied", skyRotationApplied }, { "current", currentSkyRotation }, { "cellNorth", cellNorthRotation } };
	return j.dump(1);
}

namespace
{
	/** @brief None without a texture. */
	std::optional<RE::Moon::Phases::Phase> TexturePhase(const RE::Moon* a_moon)
	{
		if (!a_moon || !a_moon->moonMesh)
			return std::nullopt;
		const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(a_moon->moonMesh->GetGeometryRuntimeData().shaderProperty.get());
		const auto texture = prop ? prop->GetBaseTexture() : nullptr;
		return texture ? std::optional(Util::Moon::GetPhaseFromTexture(texture->name.c_str())) : std::nullopt;
	}
}

void SkySync::Capture(Snapshot::Builder& a_builder)
{
	auto& skySync = globals::features::skySync;
	if (!skySync.loaded)
		return;
	const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
	Block block{};
	for (std::size_t i = 0; i < BodyCount; ++i) {
		block.rawDirections[i] = skySync.GetComputedDirection(sky, static_cast<Caster>(i));
		block.directions[i] = skySync.GetCelestialDirection(sky, static_cast<Caster>(i));
	}
	block.blend = skySync.GetDirectionalLightBlend(sky);
	block.active = skySync.active;
	block.lightColors = skySync.appliedLightColors;
	const auto& fader = skySync.shadowFader;
	block.debug = {
		.masser = { skySync.colors[static_cast<std::size_t>(Caster::Masser)], TexturePhase(sky ? sky->masser : nullptr) },
		.secunda = { skySync.colors[static_cast<std::size_t>(Caster::Secunda)], TexturePhase(sky ? sky->secunda : nullptr) },
		.horizonDim = skySync.currentDim,
		.shadowTarget = fader.target,
		.shadowDirection = fader.currentDir,
		.transitionIntensity = fader.intensityFactor,
		.casterFade = fader.casterFade,
		.transition = fader.transitioning ? std::optional(fader.Progress(skySync.settings.ShadowTransitionDuration.Adopted())) : std::nullopt,
	};
	a_builder.Set(block);
}

void SkySync::GameLoaded()
{
	Util::RequestGameLoadTransition();
}

void SkySync::DisableOnConflict(std::string_view conflictName)
{
	failedLoadedMessage = fmt::format("Disabled as {} has been detected, both cannot be used together", conflictName);
	loaded = false;
	settings.Enabled = false;
	Util::SetCelestialTransitionHandlerAvailable(false);
	logger::warn("[Sky Sync] {}", failedLoadedMessage);
}

void SkySync::OnSkyUpdateColors(RE::Sky* sky)
{
	if (!settings.Enabled.Adopted() || !active || !sky)
		return;

	auto& dirLight = sky->skyColor[static_cast<uint>(RE::TESWeather::ColorTypes::kSunlight)];
	dirLight *= GetLightFactor(settings.DimSunlightUnderHorizon.Adopted());

	// Only dim VL when fade toggle is enabled.
	if (gVolumetricLighting && settings.DimVolumetricLighting.Adopted())
		gVolumetricLighting->intensity *= GetLightFactor(true);
}

void SkySync::ApplyMoonlightColors(RE::Sky* sky)
{
	moonNightWeight = 0.0f;
	lightNightWeight = 0.0f;
	if (!settings.Enabled.Adopted() || !active || !sky || !sunBelowHorizon || !LightsFromWeather(sky))
		return;

	// Vanilla blends sunset into night on the climate's colour timings, which outlast the sun, so drop the time blend
	const float currentWeight = sky->currentWeatherPct;
	const float lastWeight = sky->lastWeather ? 1.0f - currentWeight : 0.0f;

	auto nightBlend = [&](RE::TESWeather::ColorType type) {
		auto nightColor = [type](const RE::TESWeather* weather) {
			return weather ? weather->colorData[type][RE::TESWeather::ColorTime::kNight] : RE::Color{};
		};
		return RE::Sky::COLOR_BLEND{ { nightColor(sky->currentWeather), {}, nightColor(sky->lastWeather), {} }, { currentWeight, 0.0f, lastWeight, 0.0f } };
	};

	// Full night at once, since the light is dimmed out at the handover; undimmed, vanilla's blend avoids a pop
	if (settings.DimSunlightUnderHorizon.Adopted()) {
		auto sunlightBlend = nightBlend(RE::TESWeather::ColorTypes::kSunlight);
		sky->SetColor(sky->skyColor[RE::TESWeather::ColorTypes::kSunlight], &sunlightBlend, 0.0f);
		lightNightWeight = 1.0f;
	}

	// Moon::Update tints the discs with this; ease it in with the moonlight, as the moons stay visible through the handover
	auto moonGlareBlend = nightBlend(RE::TESWeather::ColorTypes::kMoonGlare);
	RE::NiColor nightMoonGlare;
	sky->SetColor(nightMoonGlare, &moonGlareBlend, 0.0f);
	auto& moonGlare = sky->skyColor[RE::TESWeather::ColorTypes::kMoonGlare];
	moonNightWeight = twilightCap;
	moonGlare += (nightMoonGlare - moonGlare) * moonNightWeight;

	if (gVolumetricLighting && settings.DimVolumetricLighting.Adopted())
		*gVolumetricLighting = BlendNightVolumetricLighting(sky, currentWeight, lastWeight);
}

bool SkySync::LightsFromWeather(const RE::Sky* sky)
{
	return sky->currentWeather && sky->mode.get() == RE::Sky::Mode::kFull && !sky->extLightingOverride && !sky->currentRoom && !sky->previousRoom;
}

void SkySync::AddFlashAmbient(const RE::Sky* sky) const
{
	// As vanilla: none mid-transition, capped at 1 and the lightning colour
	const float flash = std::min(heldFlashScale * sky->flash, 1.0f);
	if (flash <= 0.0f || sky->lastWeather || !LightsFromWeather(sky) || !sky->sun || !sky->sun->light)
		return;

	const RE::NiColor base = sky->skyColor[RE::TESWeather::ColorTypes::kSunlight] * GetLightFactor(settings.DimSunlightUnderHorizon.Adopted());
	const auto flashed = [flash](float channel, uint8_t cap) { return std::max(channel, std::min(channel + flash, cap / 255.0f)); };
	const auto& cap = sky->currentWeather->data.lightningColor;
	const RE::NiColor total{ flashed(base.red, cap.red), flashed(base.green, cap.green), flashed(base.blue, cap.blue) };

	const SettingManager::ScopedFactors factors(globals::features::effects11.GameFactors());
	auto working = [](const RE::NiColor& color) { return globals::features::linearLighting.SRGBToWorking(globals::features::effects11.GradeSunlight(color)); };
	const RE::NiColor added = (working(total) - working(base)) * (sky->sun->light->GetLightRuntimeData().fade * LinearLighting::GetSunlightScale());

	// Half on +Z, half on the mean: walls get half, undersides none
	// The frame's capture reads the ambient after Sky::Update.
	auto& ambient = CS_ENGINE_READ(ShaderManagerState, globals::game::smState)->directionalAmbientTransform;  // game-write: Sky::UpdateColors runs on the game thread
	const RE::NiPoint3 share{ added.red * 0.5f, added.green * 0.5f, added.blue * 0.5f };
	for (size_t channel = 0; channel < 3; ++channel)
		ambient.rotate.entry[channel][2] += share[channel];
	ambient.translate += share;
}

RE::BSVolumetricLightingRenderData SkySync::GetDefaultVolumetricLighting()
{
	// Resolve once but read live, as the console can change them
	static const auto intensity = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingIntensity:Display"));
	static const auto customColorContribution = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingCustomColorContribution:Display"));
	static const auto densityContribution = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingDensityContribution:Display"));
	static const auto densityScale = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingDensityScale:Display"));
	static const auto windSpeedScale = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingWindSpeedScale:Display"));
	static const auto windFallingSpeed = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingWindFallingSpeed:Display"));
	static const auto phaseContribution = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingPhaseContribution:Display"));
	static const auto phaseScattering = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingPhaseScattering:Display"));
	static const auto rangeFactor = CS_ENGINE_READ(Ini, RE::GetINISetting("fVolumetricLightingRangeFactor:Display"));

	auto value = [](const RE::Setting* setting) { return setting ? setting->GetFloat() : 0.0f; };
	return {
		value(intensity),
		{ value(customColorContribution) },
		{ 1.0f, 1.0f, 1.0f },
		{ value(densityContribution), value(densityScale), value(windSpeedScale), value(windFallingSpeed) },
		{ value(phaseContribution), value(phaseScattering) },
		{ value(rangeFactor) }
	};
}

RE::BSVolumetricLightingRenderData SkySync::BlendNightVolumetricLighting(const RE::Sky* sky, float currentWeight, float lastWeight)
{
	auto nightVolumetricLighting = [](const RE::TESWeather* weather) {
		const auto form = weather ? weather->volumetricLighting[RE::TESWeather::ColorTime::kNight] : nullptr;
		return form ? static_cast<const RE::BSVolumetricLightingRenderData&>(*form) : GetDefaultVolumetricLighting();
	};

	// Vanilla accumulates the render data as a flat array of floats
	constexpr size_t FloatCount = sizeof(RE::BSVolumetricLightingRenderData) / sizeof(float);
	static_assert(FloatCount * sizeof(float) == sizeof(RE::BSVolumetricLightingRenderData));
	RE::BSVolumetricLightingRenderData result{};
	auto accumulate = [&](const RE::BSVolumetricLightingRenderData& data, float weight) {
		const auto source = reinterpret_cast<const float*>(&data);
		const auto target = reinterpret_cast<float*>(&result);
		for (size_t i = 0; i < FloatCount; ++i)
			target[i] += source[i] * weight;
	};

	accumulate(nightVolumetricLighting(sky->currentWeather), currentWeight);
	if (lastWeight > 0.0f)
		accumulate(nightVolumetricLighting(sky->lastWeather), lastWeight);
	return result;
}

void SkySync::Sky_Update::thunk(RE::Sky* sky, float deltaTime)
{
	// Sky::Update runs on the game thread before the snapshot capture, so its engine reads count as captures.
	const Snapshot::EngineReads::CaptureScope scope;
	auto& lightning = globals::features::physicalSky.lightning;
	lightning.SuppressVanilla(sky);
	auto& skySync = globals::features::skySync;
	// Keep the flash out of the caster's colour; AddFlashAmbient places it
	const bool holdFlash = skySync.settings.Enabled.Adopted() && skySync.active && gWeatherFlashDirectional;
	if (holdFlash)
		skySync.heldFlashScale = std::exchange(gWeatherFlashDirectional->data.f, 0.0f);  // game-write: Sky::Update runs on the game thread
	func(sky, deltaTime);
	if (holdFlash)
		gWeatherFlashDirectional->data.f = std::exchange(skySync.heldFlashScale, 0.0f);  // game-write: Sky::Update runs on the game thread
	lightning.SuppressVanilla(sky);
	if (sky && sky->sun)
		globals::features::linearLighting.ClearSunlightColor(sky->sun->light.get());
	skySync.PreparePendingTransitions();
	if (skySync.Update(sky))
		Util::CompleteCelestialTransition();
}

void SkySync::PreparePendingTransitions()
{
	const auto request = Util::ConsumeCelestialTransitionRequest();
	if (!request.timeJump && !request.gameLoad)
		return;

	if (request.gameLoad) {
		shadowFader.Reset();
		currentCell = nullptr;
		currentCellInterior = false;
		currentCellWorldspace = nullptr;
		currentSkyRotation = D3D11_FLOAT32_MAX;
	}

	immediateTransitionReady = true;
}

bool SkySync::Update(const RE::Sky* sky)
{
	ThreadSide::ExpectGame("Sky Sync's sky state");
	std::fill(std::begin(rawDirections), std::end(rawDirections), RE::NiPoint3{});
	active = false;
	appliedLightColors.reset();
	currentDim = 1.0f;

	if (!settings.Enabled.Adopted()) {
		ResetSkyRotation(sky);
		return std::exchange(immediateTransitionReady, false);
	}

	if (!sky)
		return false;

	const auto sun = sky->sun;
	const auto climate = sky->currentClimate;
	const auto player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
	if (!sun || !climate || !player)
		return false;

	// The world map opened in an interior shows the worldspace outside.
	const auto playerCell = player->GetParentCell();
	const bool mapFromInterior = playerCell && playerCell->IsInteriorCell() && !Util::ShowsInterior(playerCell);
	const auto cell = mapFromInterior ? nullptr : playerCell;
	bool resetTransition = false;

	const bool cellChanged = cell != currentCell;
	if (cellChanged) {
		const auto prevCell = currentCell;
		const bool resetFaderForCellChange = cell && prevCell &&
		                                     (cell->IsInteriorCell() != currentCellInterior ||
												 cell->GetRuntimeData().worldSpace != currentCellWorldspace);
		// Crossing exterior cells must not cut a sun/moon fade short; only a new space or a first cell snaps it.
		// The map is a new space too, and its one Sky::Update must end the fade.
		resetTransition = !prevCell || resetFaderForCellChange || mapFromInterior;
		if (!cell)
			currentCell = nullptr;  // keep the cache in sync so a cell-less frame doesn't reset every frame
		if (resetFaderForCellChange)
			shadowFader.Reset();
	}
	if (cell)
		SetSkyRotation(sky, cell);
	if (mapFromInterior) {
		const auto* tes = CS_ENGINE_READ(TES, globals::game::tes);
		currentCellWorldspace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		cellNorthRotation = currentCellWorldspace ? currentCellWorldspace->northRotation : 0.0f;
		ApplySkyRotation(sky);
	}

	// Exterior worldspaces run unless listed as disabled; interior cells require the sunlight-shadows flag.
	worldspaceDisabled = disabledWorldspaces.Lists(currentCellWorldspace);
	if (worldspaceDisabled) {
		// Vanilla drives the sun in a disabled worldspace, so a pending transition has nothing to wait for
		return std::exchange(immediateTransitionReady, false);
	}
	active = !cell || !cell->IsInteriorCell() || cell->cellFlags.all(static_cast<RE::TESObjectCELL::Flag>(CellFlagExt::kSunlightShadows));
	if (!active && !interiorCelestialsRequested.load(std::memory_order_relaxed))
		return false;

	const float hour = sky->currentGameHour;

	RE::NiPoint3 directions[BodyCount] = {};
	float intensities[BodyCount] = {};

	const RE::NiPoint3 sunDir = GetSunDirectionAtHour(climate->timing, hour);
	const float sunHeight = GetHeightAboveHorizon(sunDir);

	ProcessSun(sky, sunDir, sunHeight, directions, intensities);
	ProcessMoon(sky, Caster::Masser, directions, intensities);
	ProcessMoon(sky, Caster::Secunda, directions, intensities);
	std::copy(std::begin(directions), std::end(directions), std::begin(rawDirections));
	if (!active)
		return false;

	sunBelowHorizon = sunHeight < 0.0f;
	// A sun below the horizon never casts, so skip the search
	if (!sunBelowHorizon)
		HoldLowSunDirection(climate->timing, hour, sunDir, directions[static_cast<int>(Caster::Sun)]);

	const auto calendar = CS_ENGINE_READ(Calendar, globals::game::calendar);
	// The main iteration's seconds, as the simulation lane's step holds the global delta.
	const float deltaTime = CS_ENGINE_READ(Timer, Simulation::FrameSeconds());
	float fadeAdvance = calendar ? std::max(deltaTime * calendar->GetTimescale(), 0.0f) : 0.0f;

	// The clock can outrun real time (waiting, fast travel) or move while frames are paused
	// (console, scrubbing), so advance by whichever of the two elapsed more.
	if (lastGameHour >= 0.0f) {
		const float hourDelta = std::remainder(hour - lastGameHour, HoursPerDay);  // shortest way round the clock
		fadeAdvance = std::max(fadeAdvance, std::abs(hourDelta) * SecondsPerGameHour);
	}
	lastGameHour = hour;

	const bool transitionCompleted = std::exchange(immediateTransitionReady, false);
	const bool wasTransitioning = shadowFader.transitioning;
	const Caster previousTarget = shadowFader.target;
	shadowFader.Update(sky, directions, intensities, settings.ShadowTransitionDuration.Adopted(), fadeAdvance, transitionCompleted || resetTransition);
	// A finished caster fade counts as a completed transition, so cached shadows (terrain) refresh to the new caster.
	// A swap can also start and finish in one update (zero duration), so a changed target counts too.
	const bool casterSettled = (wasTransitioning || shadowFader.target != previousTarget) && !shadowFader.transitioning;

	twilightCap = GetTwilightCap(climate->timing, hour, sunHeight);
	UpdateMoonlightFade(fadeAdvance / SecondsPerGameHour, transitionCompleted);
	// At night follow the light's own direction, so the dim stays continuous while it swings between moons
	currentDim = sunBelowHorizon ? moonlightFade * GetHorizonDim(GetHeightAboveHorizon(shadowFader.dimDir)) : GetHorizonDim(sunHeight);
	ApplyLightColor(sky);

	return transitionCompleted || casterSettled;
}

void SkySync::PublishWorkingLightColors(const std::optional<std::array<RE::NiColor, 3>>& a_colors)
{
	const auto published = workingLightColors.Read();
	if (published ? a_colors == *published : !a_colors)
		return;
	workingLightColors.Publish(a_colors ? std::make_shared<const std::array<RE::NiColor, 3>>(*a_colors) : nullptr);
	GameThread::Queue("Sky Sync: the light colours Physical Sky changed", [this] {
		const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
		if (!active || !sky || !sky->sun)
			return;
		globals::features::linearLighting.ClearSunlightColor(sky->sun->light.get());
		ApplyLightColor(sky);
	});
}

void SkySync::ApplyLightColor(const RE::Sky* sky)
{
	// Without an override the sun light keeps the weather sunlight, already cleared for this frame in Sky_Update
	const auto workingColors = workingLightColors.Read();
	appliedLightColors = workingColors ? std::optional(*workingColors) : std::nullopt;
	if (!workingColors)
		return;

	const auto [source, target] = GetLightBodies();
	auto bodyLight = [&](Caster body) {
		const int idx = static_cast<int>(body);
		// Only a moon's fade alpha: Physical Sky bakes in its phase, and its horizon dim comes through currentDim.
		// A set sun gives none, as currentDim follows the swing to the moon rather than the sun's own elevation.
		const float bodyScale = body == Caster::Sun ? (sunBelowHorizon ? 0.0f : 1.0f) : colors[idx].w;
		return (*workingColors)[idx] * bodyScale;
	};
	const float sourceShare = shadowFader.sourceShare;
	const RE::NiColor color = bodyLight(source) * sourceShare + bodyLight(target) * (1.0f - sourceShare);
	globals::features::linearLighting.SetSunlightColor(sky->sun->light.get(), color * GetLightFactor(settings.DimSunlightUnderHorizon.Adopted()));
}

float SkySync::GetHeightAboveHorizon(const RE::NiPoint3& dir) const
{
	return DirectX::XMScalarASinEst(dir.z) - DirectX::XMConvertToRadians(settings.HorizonElevation.Adopted());
}

float SkySync::GetHorizonDim(float heightAboveHorizon) const
{
	// Elevation-based so every path fades over the same arc, however long it lingers near the horizon
	const float fadeRadians = std::max(DirectX::XMConvertToRadians(settings.HorizonFadeElevation.Adopted()), FLT_EPSILON);
	return std::clamp(heightAboveHorizon / fadeRadians, 0.0f, 1.0f);
}

void SkySync::UpdateMoonlightFade(float advanceHours, bool immediate)
{
	const float target = sunBelowHorizon ? 1.0f : 0.0f;
	const float step = GetMoonlightFadeProgress(advanceHours);
	moonlightFade = std::min(immediate ? target : std::clamp(target, moonlightFade - step, moonlightFade + step), twilightCap);
}

float SkySync::GetTwilightCap(const RE::TESClimate::Timing& timing, float hour, float sunHeight) const
{
	if (sunHeight >= 0.0f)
		return 0.0f;

	// Derived from the clock rather than accumulated, so scrubbing either way gives the same light
	const float sunriseHorizon = GetSunHorizonHours(timing).first;
	const float hoursToSunrise = hour < sunriseHorizon ? sunriseHorizon - hour : sunriseHorizon + HoursPerDay - hour;
	float hoursSinceHandover = hour - GetSunCrossingHour(timing, DirectX::XMConvertToRadians(settings.HorizonElevation.Adopted()), false);
	if (hoursSinceHandover < 0.0f)
		hoursSinceHandover += HoursPerDay;
	if (hoursToSunrise < hoursSinceHandover)
		return GetHorizonDim(-sunHeight);
	return std::min(GetMoonlightFadeProgress(hoursSinceHandover), 1.0f);
}

float SkySync::GetSunCrossingHour(const RE::TESClimate::Timing& timing, float elevation, bool rising) const
{
	// Both paths climb steadily from the middle of the night to midday and sink back after, so bisect within one half
	const auto [sunrise, sunset] = GetSunHorizonHours(timing);
	const float halfNight = (HoursPerDay - (sunset - sunrise)) * 0.5f;
	float above = (sunrise + sunset) * 0.5f;
	float below = rising ? sunrise - halfNight : sunset + halfNight;
	for (int i = 0; i < SunCrossingSearchIterations; ++i) {
		const float middle = (above + below) * 0.5f;
		(DirectX::XMScalarASinEst(GetSunDirectionAtHour(timing, middle).z) >= elevation ? above : below) = middle;
	}
	return below;
}

void SkySync::HoldLowSunDirection(const RE::TESClimate::Timing& timing, float hour, const RE::NiPoint3& sunDir, RE::NiPoint3& shadowDir) const
{
	const float minElevation = DirectX::XMConvertToRadians(settings.MinShadowElevation.Adopted());
	if (DirectX::XMScalarASinEst(sunDir.z) >= minElevation)
		return;

	// Hold where the sun crossed the minimum, so a low sun moves the shadow neither up nor sideways
	const auto [sunrise, sunset] = GetSunHorizonHours(timing);
	const bool rising = hour < (sunrise + sunset) * 0.5f;
	shadowDir = GetSunDirectionAtHour(timing, GetSunCrossingHour(timing, minElevation, rising));
}

RE::NiPoint3 SkySync::GetSunDirectionAtHour(const RE::TESClimate::Timing& timing, float hour) const
{
	const auto [sunrise, sunset] = GetSunHorizonHours(timing);
	return settings.UseAlternateSunPath.Adopted() ? CalculateAlternateSunDirection(hour, sunrise, sunset, GetSunAngle()) : CalculateVanillaSunDirection(hour, sunrise, sunset);
}

RE::NiPoint3 SkySync::CalculateVanillaSunDirection(float hour, float sunrise, float sunset)
{
	const float dayLength = sunset - sunrise;
	const float hoursSinceSunrise = hour >= sunrise ? hour - sunrise : hour + HoursPerDay - sunrise;
	const bool day = hoursSinceSunrise < dayLength;
	const float x = day ? (1.0f - 2.0f * hoursSinceSunrise / dayLength) * SunPeakDistance :
	                      (2.0f * (hoursSinceSunrise - dayLength) / (HoursPerDay - dayLength) - 1.0f) * SunPeakDistance;
	const float z = day ? SunPeakDistance - std::abs(x) : std::abs(x) - SunPeakDistance;
	RE::NiPoint3 dir{ x, VanillaSunOffsetY, z };
	dir.Unitize();
	return dir;
}

float SkySync::GetAlternateSunPhase(float hour, float sunrise, float sunset)
{
	const float dayLength = sunset - sunrise;
	const float hoursSinceSunrise = hour >= sunrise ? hour - sunrise : hour + HoursPerDay - sunrise;
	if (hoursSinceSunrise < dayLength)
		return DirectX::XM_PI * hoursSinceSunrise / dayLength;
	return DirectX::XM_PI * (1.0f + (hoursSinceSunrise - dayLength) / (HoursPerDay - dayLength));
}

RE::NiPoint3 SkySync::CalculateAlternateSunDirection(float hour, float sunrise, float sunset, float sunAngle)
{
	float sinPhi, cosPhi, sinTilt, cosTilt;
	DirectX::XMScalarSinCosEst(&sinPhi, &cosPhi, GetAlternateSunPhase(hour, sunrise, sunset));
	DirectX::XMScalarSinCosEst(&sinTilt, &cosTilt, DirectX::XMConvertToRadians(sunAngle));

	RE::NiPoint3 dir{ cosPhi, -sinPhi * cosTilt, sinPhi * sinTilt };
	dir.Unitize();  // unit by construction, up to the estimates' error
	return dir;
}

float SkySync::GetSunDistance(const RE::Sky* sky) const
{
	if (settings.UseAlternateSunPath.Adopted()) {
		const auto [sunrise, sunset] = GetSunHorizonHours(sky->currentClimate->timing);
		const float sinPhi = DirectX::XMScalarSinEst(GetAlternateSunPhase(sky->currentGameHour, sunrise, sunset));
		return std::lerp(SunHorizonDistance, SunPeakDistance, std::max(sinPhi, 0.0f));
	}

	const float distance = sky->sun->root->local.translate.Length();
	return distance < FLT_EPSILON ? SunPeakDistance : distance;
}

float SkySync::GetSunAngle() const
{
	switch (static_cast<SunPath>(settings.SunPath.Adopted())) {
	case SunPath::Southern:
		return SouthernSunAngle;
	case SunPath::Northern:
		return NorthernSunAngle;
	case SunPath::Vanilla:
		return VanillaSunAngle;
	case SunPath::Custom:
		return 90.0f + settings.CustomAngle.Adopted();
	default:
		return VanillaSunAngle;
	}
}

void SkySync::SetSkyRotation(const RE::Sky* sky, RE::TESObjectCELL* cell)
{
	if (cell != currentCell) {
		// If the interior cell isn't initialised it won't have the north rotation extra data ready, skip for a frame
		if (cell->IsInteriorCell() && cell->cellState == static_cast<RE::TESObjectCELL::CellState>(0))
			return;

		currentCell = cell;
		currentCellInterior = cell->IsInteriorCell();
		currentCellWorldspace = cell->GetRuntimeData().worldSpace;
		cellNorthRotation = cell->GetNorthRotation();
	}
	ApplySkyRotation(sky);
}

void SkySync::ApplySkyRotation(const RE::Sky* sky)
{
	// A north marker's Z angle has the opposite sign to the cell's north rotation.
	const float rotation = settings.OverrideSkyNorth.Adopted() ? -DirectX::XMConvertToRadians(settings.SkyNorthAngle.Adopted()) : cellNorthRotation;
	if (rotation == currentSkyRotation)
		return;

	currentSkyRotation = rotation;
	skyRotationApplied = true;
	sky->root->local.rotate = RE::NiMatrix3{ RE::NiPoint3{ 0.0f, 0.0f, -rotation } };
	RE::NiUpdateData updateData;
	sky->root->Update(updateData);
}

void SkySync::ResetSkyRotation(const RE::Sky* sky)
{
	// Clear the cache so re-enabling reapplies the cell's north rotation
	currentSkyRotation = D3D11_FLOAT32_MAX;
	currentCell = nullptr;
	if (!skyRotationApplied || !sky || !sky->root)
		return;

	sky->root->local.rotate = RE::NiMatrix3{ RE::NiPoint3{ 0.0f, 0.0f, 0.0f } };
	RE::NiUpdateData updateData;
	sky->root->Update(updateData);
	skyRotationApplied = false;
}

std::pair<float, float> SkySync::GetSunHorizonHours(const RE::TESClimate::Timing& timing) const
{
	// Vanilla's sun touches the horizon where its alpha fade ends: the interval midpoint +- half fSunAlphaTransTime
	const float halfTransition = settings.UseAlternateSunPath.Adopted() ? AlternateSunHorizonOffsetHours :
	                                                                      (gSunAlphaTransTime ? gSunAlphaTransTime->GetFloat() : DefaultSunAlphaTransTime) * 0.5f;
	return { Util::Climate::GetMiddleHour(timing.sunrise) - halfTransition, Util::Climate::GetMiddleHour(timing.sunset) + halfTransition };
}

void SkySync::ProcessSun(const RE::Sky* sky, const RE::NiPoint3& sunDir, float sunHeight, RE::NiPoint3 dirs[], float intensities[])
{
	const auto sun = sky->sun;
	// Vanilla's direction is replaced too: Sun::Update mirrors its night arc above the horizon, where a lowered effective horizon would reveal the disc
	dirs[static_cast<int>(Caster::Sun)] = sunDir;
	if (!sun->root || !sun->sunGlareNode || !sun->sunBase)
		return;
	SetSunPosition(sun, sunDir, GetSunDistance(sky));
	FadeSunAtHorizon(sky, sunHeight);

	if (const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(sun->sunBase->GetGeometryRuntimeData().shaderProperty.get()))
		intensities[static_cast<int>(Caster::Sun)] = prop->kBlendColor.alpha;
}

void SkySync::FadeSunAtHorizon(const RE::Sky* sky, float sunHeight)
{
	const float fade = std::clamp((sunHeight - DirectX::XMConvertToRadians(SunDiscFadeStartElevation)) / DirectX::XMConvertToRadians(SunDiscFadeElevation), 0.0f, 1.0f);
	// Rebuilt the way Sun::Update blends it, since its own glare alpha already carries the clock-based fade
	const auto weatherGlare = [](const RE::TESWeather* weather, float weight) {
		return weather ? weather->data.sunGlare * SunGlareScale * weight : 0.0f;
	};
	const float glare = weatherGlare(sky->currentWeather, sky->currentWeatherPct) + weatherGlare(sky->lastWeather, 1.0f - sky->currentWeatherPct);

	const std::pair<RE::BSTriShape*, float> alphas[] = { { sky->sun->sunBase.get(), fade }, { sky->sun->sunGlare.get(), glare * fade } };
	for (const auto& [geometry, alpha] : alphas) {
		if (const auto prop = geometry ? skyrim_cast<RE::BSSkyShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get()) : nullptr)
			prop->kBlendColor.alpha = alpha;
	}
}

void SkySync::ProcessMoon(const RE::Sky* sky, const Caster type, RE::NiPoint3 dirs[], float intensities[])
{
	const int idx = static_cast<int>(type);
	colors[idx] = float4{};

	const auto moon = type == Caster::Masser ? sky->masser : sky->secunda;
	if (!moon || moon->root->GetFlags().any(RE::NiAVObject::Flag::kHidden))
		return;

	dirs[idx] = Util::Moon::GetFacingAxis(moon->root->local.rotate);

	const auto& baseColor = type == Caster::Masser ? Util::Moon::MasserBaseColor : Util::Moon::SecundaBaseColor;
	float4 color = Util::Moon::GetLightColor(moon, baseColor, settings.NewMoonIntensity.Adopted(), settings.CrescentMoonIntensity.Adopted(), settings.FullMoonIntensity.Adopted()).GetColor();
	colors[idx] = color;

	const auto src = static_cast<MoonLightSource>(settings.MoonLightSource.Adopted());
	const bool isValidSource = src == MoonLightSource::Brightest || (src == MoonLightSource::Masser && type == Caster::Masser) || (src == MoonLightSource::Secunda && type == Caster::Secunda);
	if (!isValidSource)
		return;

	// A moon sinking toward the horizon loses out to one that is still up
	intensities[idx] = color.w * GetHorizonDim(GetHeightAboveHorizon(dirs[idx]));
}

RE::NiPoint3 SkySync::GetComputedDirection(const RE::Sky* sky, const Caster caster) const
{
	const auto idx = static_cast<size_t>(caster);
	assert(idx < std::size(rawDirections));
	const auto& dir = rawDirections[idx];
	return sky && sky->root ? sky->root->world.rotate * dir : dir;
}

RE::NiPoint3 SkySync::GetCelestialDirection(const RE::Sky* sky, const Caster caster) const
{
	if (!sky || !sky->root)
		return ZenithDirection;

	RE::NiPoint3 dir = GetComputedDirection(sky, caster);
	if (dir.SqrLength() <= 0.0f) {
		if (caster == Caster::Sun)  // SetSunPosition writes only the local translate, so the world one may be stale
			dir = sky->sun && sky->sun->root ? sky->sun->root->world.translate - sky->root->world.translate : RE::NiPoint3{};
		else
			dir = Util::Moon::GetDirection(caster == Caster::Masser ? sky->masser : sky->secunda);
	}

	if (dir.Unitize() <= FLT_EPSILON)
		return ZenithDirection;
	return dir;
}

SkySync::Caster SkySync::GetMoonLightCaster(const RE::Sky* sky) const
{
	if (!sky)
		return Caster::Zenith;

	auto visibility = [](const RE::Moon* moon) {
		if (!moon || !moon->root || !moon->moonNode || !moon->moonMesh ||
			moon->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || moon->moonNode->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return 0.0f;
		const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(moon->moonMesh->GetGeometryRuntimeData().shaderProperty.get());
		return prop ? prop->kBlendColor.alpha : 0.0f;
	};

	if (active && sunBelowHorizon) {
		const Caster target = shadowFader.target;
		if (target != Caster::Masser && target != Caster::Secunda)
			return Caster::Zenith;
		return visibility(target == Caster::Masser ? sky->masser : sky->secunda) > 0.0f ? target : Caster::Zenith;
	}

	const float masser = visibility(sky->masser);
	const float secunda = visibility(sky->secunda);

	switch (static_cast<MoonLightSource>(settings.MoonLightSource.Adopted())) {
	case MoonLightSource::Masser:
		return masser > 0.0f ? Caster::Masser : Caster::Zenith;
	case MoonLightSource::Secunda:
		return secunda > 0.0f ? Caster::Secunda : Caster::Zenith;
	default:
		if (masser <= 0.0f && secunda <= 0.0f)
			return Caster::Zenith;
		return secunda > masser ? Caster::Secunda : Caster::Masser;
	}
}

SkySync::DirectionalLightBlend SkySync::GetDirectionalLightBlend(const RE::Sky* sky) const
{
	const auto [source, target] = active ? GetLightBodies() : std::pair{ Caster::Sun, Caster::Sun };
	assert(source != Caster::Zenith && target != Caster::Zenith);
	const float targetWeight = active ? 1.0f - shadowFader.sourceShare : 1.0f;
	// A hidden moon has no direction, so the blend leans entirely on the other body
	RE::NiPoint3 direction = GetComputedDirection(sky, source) * (1.0f - targetWeight) + GetComputedDirection(sky, target) * targetWeight;
	direction.Unitize();
	return { source, target, targetWeight, direction, targetWeight < 0.5f ? source : target, std::abs(2.0f * targetWeight - 1.0f) };
}

std::pair<SkySync::Caster, SkySync::Caster> SkySync::GetLightBodies() const
{
	// The zenith has no light of its own: casterFade fades the body at the other end
	const Caster source = shadowFader.source == Caster::Zenith ? shadowFader.target : shadowFader.source;
	if (source == Caster::Zenith)
		return { Caster::Sun, Caster::Sun };
	return { source, shadowFader.target == Caster::Zenith ? source : shadowFader.target };
}

inline void SkySync::SetSunPosition(const RE::Sun* sun, const RE::NiPoint3& dir, const float distance)
{
	const auto position = dir * distance;
	sun->root->local.translate = position;
	sun->sunGlareNode->local.translate = position;
	*gSunPosition = position;
}

void SkySync::ShadowFader::Reset()
{
	target = source = Caster::Sun;
	fadeTimer = 0.0f;
	immediateTransitionRemaining = 0.0f;
	transitioning = false;
	intensityFactor = startIntensityFactor = 1.0f;
	sourceShare = 0.0f;
	casterFade = startCasterFade = 1.0f;
}

void SkySync::ShadowFader::Update(const RE::Sky* sky, RE::NiPoint3 dirs[], float intensities[], float fadeDuration, float fadeAdvance, bool a_immediateTransition)
{
	auto isValidDir = [](const RE::NiPoint3& d) { return d.x != 0.0f || d.y != 0.0f || d.z != 0.0f; };

	if (fadeDuration > 0.0f && a_immediateTransition)
		immediateTransitionRemaining = fadeDuration;
	else
		immediateTransitionRemaining = std::max(immediateTransitionRemaining - fadeAdvance, 0.0f);

	Caster best;

	if (globals::features::skySync.sunBelowHorizon) {
		// A moon that gives no light (wrong source, below the horizon) must not hold off the zenith fallback
		auto isLit = [&](Caster moon) { return isValidDir(dirs[static_cast<int>(moon)]) && intensities[static_cast<int>(moon)] > 0.0f; };
		const bool masserValid = isLit(Caster::Masser);
		const bool secundaValid = isLit(Caster::Secunda);

		if (!masserValid && !secundaValid)
			best = Caster::Zenith;
		else if (!masserValid)
			best = Caster::Secunda;
		else if (!secundaValid || intensities[static_cast<int>(Caster::Secunda)] <= intensities[static_cast<int>(Caster::Masser)])
			best = Caster::Masser;
		else
			best = Caster::Secunda;
	} else {
		best = Caster::Sun;
	}

	auto casterDir = [&](Caster c) {
		return c == Caster::Zenith ? ZenithDirection : dirs[static_cast<int>(c)];
	};

	// If best source changed, begin a new transition
	if (best != target) {
		source = target;
		target = best;
		startDir = currentDir;
		// The zenith casts no light, so there is nothing to fade out while leaving it
		startIntensityFactor = source == Caster::Zenith ? 0.0f : intensityFactor;
		startCasterFade = casterFade;
		fadeTimer = 0.0f;
		transitioning = true;
	}

	const RE::NiPoint3 targetDir = casterDir(target);
	const float targetCasterFade = target == Caster::Zenith ? 0.0f : 1.0f;

	if (!transitioning) {
		currentDir = dimDir = targetDir;
		intensityFactor = 1.0f;
		sourceShare = 0.0f;
		casterFade = targetCasterFade;
		immediateTransitionRemaining = 0.0f;
		SetLighting(sky, currentDir);
		return;
	}

	const float effectiveFadeAdvance = immediateTransitionRemaining > 0.0f ? fadeDuration : fadeAdvance;
	fadeTimer = std::min(fadeTimer + effectiveFadeAdvance, fadeDuration);
	const float t = Progress(fadeDuration);

	currentDir = {
		std::lerp(startDir.x, targetDir.x, t),
		std::lerp(startDir.y, targetDir.y, t),
		std::lerp(startDir.z, targetDir.z, t)
	};
	// Opposite start and target directions cancel at the midpoint; pass through straight up instead
	if (currentDir.Unitize() <= FLT_EPSILON)
		currentDir = ZenithDirection;

	if (t >= 1.0f) {
		currentDir = targetDir;
		transitioning = false;
		immediateTransitionRemaining = 0.0f;
	}

	// The zenith is only a stand-in, so a swing to or from it is dimmed by the real caster's elevation;
	// startDir is only a fallback for a hidden source, as it is mid-swing when a transition was interrupted
	if (target == Caster::Zenith) {
		const RE::NiPoint3 sourceDir = casterDir(source);
		dimDir = isValidDir(sourceDir) ? sourceDir : startDir;
	} else {
		dimDir = source == Caster::Zenith ? targetDir : currentDir;
	}

	// Fade out as the direction leaves the old caster and back in as it reaches the new one
	const float fadeOut = startIntensityFactor * ComputeAlignmentFactor(currentDir, startDir);
	intensityFactor = std::max(fadeOut, ComputeAlignmentFactor(currentDir, targetDir));
	sourceShare = 1.0f - t;
	casterFade = std::lerp(startCasterFade, targetCasterFade, t);
	SetLighting(sky, currentDir);
}

void SkySync::ShadowFader::SetLighting(const RE::Sky* sky, RE::NiPoint3 dir)
{
	ClampDirection(dir);

	RE::NiMatrix3& m = sky->sun->light->local.rotate;
	m.entry[0][0] = -dir.x;
	m.entry[1][0] = -dir.y;
	m.entry[2][0] = -dir.z;

	RE::NiUpdateData updateData;
	sky->sun->light->Update(updateData);
}

inline void SkySync::ShadowFader::SetDirection(RE::NiPoint3& dir, float headingRadians, float elevRadians)
{
	float sinElev, cosElev, sinHeading, cosHeading;
	DirectX::XMScalarSinCosEst(&sinElev, &cosElev, elevRadians);
	DirectX::XMScalarSinCosEst(&sinHeading, &cosHeading, headingRadians);

	dir.x = cosElev * cosHeading;
	dir.y = cosElev * sinHeading;
	dir.z = sinElev;
}

inline void SkySync::ShadowFader::SetElevation(RE::NiPoint3& dir, float elevRadians)
{
	SetDirection(dir, std::atan2(dir.y, dir.x), elevRadians);
}

float SkySync::ShadowFader::ComputeAlignmentFactor(const RE::NiPoint3& current, const RE::NiPoint3& target)
{
	const float dot = std::clamp(current.Dot(target), -1.0f, 1.0f);
	const float angle = DirectX::XMConvertToDegrees(DirectX::XMScalarACosEst(dot));

	return std::clamp((AlignmentFadeEndAngle - angle) / (AlignmentFadeEndAngle - AlignmentFadeStartAngle), 0.0f, 1.0f);
}

inline void SkySync::ShadowFader::ClampDirection(RE::NiPoint3& dir)
{
	const float minDegrees = globals::features::skySync.settings.MinShadowElevation.Adopted();
	const float minElev = DirectX::XMConvertToRadians(minDegrees);
	const float elev = DirectX::XMScalarASinEst(dir.z);
	if (elev >= minElev)
		return;

	SetElevation(dir, minElev);
}

#undef I18N_KEY_PREFIX
