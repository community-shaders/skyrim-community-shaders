#include "PhysicalSky.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <imgui_stdlib.h>
#include <set>

#include "CSEditor/EditorWindow.h"
#include "CSEditor/SceneManager/SceneSettingsContextRules.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "CloudShadows.h"
#include "Deferred.h"
#include "Effects11.h"
#include "Features/PhysicalSky/ORGCloudInputs.h"
#include "Features/PhysicalSky/ORGCloudMaps.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/ViewAtmosphere.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "PhysicalSky/MoonTexture.h"
#include "PostProcessing/ColorSpace.h"
#include "PostProcessingMode.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "SkySync.h"
#if !defined(CS_RELEASE_PROFILE)
#	include "Testing/Testing.h"
#endif
#include "TerrainShadows.h"

#include "I18n/I18n.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.physical_sky."
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/ThreadSide.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PhysicalSky::WorldspaceInfo,
	zBottom)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TexNdfSettings,
	heightPath,
	modelingPath)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NdfNoiseParameters,
	type, seed, frequency, octaves, persistence, lacunarity, contrast, bias, repetitions, responseExponent)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudNoiseBand,
	frequency, octaves, persistence, exponent, contrast, bias, perlinMix)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudNoiseSettings,
	skipShapeNoise, useVoxelNoise, procedural, seed, shape, warp, warpCorrelation)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NdfNoiseInput,
	parameters, texturePath)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NdfNoiseLayer,
	noise, frequency, exponent, offset, range)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NdfGenerationParameters,
	primary, secondary, coverageGain, modeling, modelingGain, heightVariation,
	heightAuxiliaryRange, bottomTypeRange, baseHeight, bottomTypeExponent, heightFromCoverage,
	localBlendMode, localModelingWeight, localHeightWeight, localWindScale, windOffset)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ProceduralNdfSettings,
	parameters, noise, local, localMaskPath)

void to_json(nlohmann::json& j, const NdfSettings& value)
{
	j = { { "version", 3 }, { "type", value.type }, { "texture", value.texture }, { "procedural", value.procedural }, { "localCloud", value.localCloud }, { "localTexelSize", value.localTexelSize } };
}

void from_json(const nlohmann::json& j, NdfSettings& value)
{
	value = {};
	if (j.value("version", 0u) != 2u && j.value("version", 0u) != 3u)
		return;
	value.type = j.value("type", NdfType::Procedural) == NdfType::Texture ? NdfType::Texture : NdfType::Procedural;
	value.texture = j.value("texture", TexNdfSettings{});
	value.procedural = j.value("procedural", ProceduralNdfSettings{});
	value.localCloud = j.value("localCloud", SceneBlend{});
	value.localTexelSize = j.value("localTexelSize", 32.f);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LowCloudSettings,
	ndfAltitudeOffset,
	ndfAltitudeScale,
	curvatureRadius,
	ndfScale,
	bottomSpreadScale,
	bottomSpreadHeight,
	bottomSoftness,
	bottomSoftnessHeight,
	topExpansionScale,
	densityScale)

void to_json(nlohmann::json& j, const CirrusSettings& value)
{
	j = { { "enabled", value.enabled }, { "altitude", value.altitude }, { "uvSize", value.uvSize }, { "densityScale", value.densityScale }, { "weather", value.weather } };
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	MidCloudSettings,
	enabled, altitude, thickness, densityScale, uvSize, edgeSoftness,
	cellFrequency, cellStrength, stratusCellStrength, warpStrength, detailScale, detailMode, heightPower, bands, weather)

void from_json(const nlohmann::json& j, CirrusSettings& value)
{
	value = {};
	value.enabled = j.value("enabled", value.enabled);
	value.altitude = j.value("altitude", value.altitude);
	value.uvSize = j.value("uvSize", value.uvSize);
	value.densityScale = j.value("densityScale", value.densityScale);
	if (j.contains("weather") && SceneBlend::IsValid(j["weather"]))
		value.weather = j["weather"].get<SceneBlend>();
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudLightingSettings,
	brightness,
	sunExtinction,
	viewExtinction,
	dropletDiameter,
	phaseForwardG,
	phaseBackwardG,
	msAlbedo,
	msStrength,
	msBoundaryWidth,
	ambientStrength,
	scatterDensityThreshold,
	scatterDensityPower,
	cirrusLightThickness)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudWindSettings,
	lowVelocity, highVelocity, development, disturbance)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudLayer,
	low,
	middle,
	cirrus,
	lighting,
	wind)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PhysicalSky::Settings::LightningSettings,
	rate, distanceRange, radius, cloudLuminance, channelLuminance, channelRadius,
	strokeCount, strokeDuration, strokeInterval, strokeDecay,
	groundChance, cloudBaseChance, color)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PhysicalSky::Settings,
	enabled,
	enableAllExteriorCells,
	forceEnableAllInteriorCells,
	overrideDirLight,
	lightSkyStatics,
	skyStaticsBrightness,
	halfResApShadow,
	vanillaMix,
	trMix,
	apLumMix,
	apTrMix,
	cloudShadowRemapRange,
	sunlightColor,
	masserColor,
	secundaColor,
	proceduralSun,
	sunDiskRad,
	masserDiskRad,
	secundaDiskRad,
	masserDiscMatchLight,
	secundaDiscMatchLight,

	worldspaceWhitelist,
	groundAlbedo,
	planetRadius,
	atmosphereRadius,
	rayleighFalloff,
	rayleighScatter,
	rayleighScatterAP1,
	aerosolType,
	aerosolLoading,
	aerosolHumidity,
	aerosolFalloff,
	aerosolPhaseG,
	aerosolScatter,
	aerosolAbsorption,
	ozoneAltitude,
	ozoneThickness,
	ozoneAbsorption,
	ozoneAbsorptionAP1,
	fallbackZBottom,
	enableVanillaClouds,
	cloudRelightMix,
	cloudOriginalMix,
	silverLiningMix,
	silverLiningSpread,
	enableVolumetricClouds,
	lightningIntensity,
	lightning,
	rayMarchRange,
	shadowVolumeRange,
	marchStepScale,
	cloudBlurRadius,
	cloudAmbientSHOnly,
	cloudHalfResTrace,
	cloudFastReconstruction,
	cloudCascadeShadows,
	cloudMap,
	cloudLayer,
	cloudNoise,
	voxelClouds,
	supercellStorms)

namespace
{
	// The settings UI's live reads, and the capture's. The frame reads the worldspace from PhysicalSky::Block.
	RE::TESWorldSpace* GetCurrentWorldspace()
	{
		auto* tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
		if (!tes)
			tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
		auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
		auto* cell = player ? player->GetParentCell() : nullptr;

		auto* worldspace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		if (!worldspace && cell)
			worldspace = cell->GetRuntimeData().worldSpace;

		return worldspace;
	}

	bool IsCurrentCellInterior()
	{
		auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
		auto* cell = player ? player->GetParentCell() : nullptr;
		return cell && cell->IsInteriorCell();
	}

	std::string GetCurrentWorldspaceEditorID()
	{
		auto* worldspace = GetCurrentWorldspace();
		if (!worldspace)
			return {};

		return worldspace->GetFormEditorID();
	}

	std::string TrimEditorID(std::string editorID)
	{
		const auto first = std::ranges::find_if_not(editorID, [](unsigned char c) {
			return std::isspace(c);
		});
		const auto last = std::find_if_not(editorID.rbegin(), editorID.rend(), [](unsigned char c) {
			return std::isspace(c);
		}).base();

		if (first >= last)
			return {};

		return { first, last };
	}

	void InfoBox(const char* str)
	{
		if (ImGui::BeginTable("Info", 1, ImGuiTableFlags_BordersOuter | ImGuiTableFlags_SizingStretchSame, { -1, 0 })) {
			ImGui::TableNextColumn();
			ImGui::TextWrapped(str);
			ImGui::EndTable();
		}
	}

	// Transform a float3 color/coefficient by a 3x3 color space matrix stored in a 4x4 Matrix
	float3 TransformColor(const float3& v, const DirectX::SimpleMath::Matrix& m)
	{
		return {
			v.x * m._11 + v.y * m._12 + v.z * m._13,
			v.x * m._21 + v.y * m._22 + v.z * m._23,
			v.x * m._31 + v.y * m._32 + v.z * m._33
		};
	}

	constexpr float kSunIlluminanceSpeed = 0.1f;
	constexpr float kMoonIlluminanceSpeed = 0.001f;
	/** @brief Floor on a moon texture channel's mean, relative to its luminance, so a channel the texture lacks cannot blow up its gain. */
	constexpr float kMinDiscChannelShare = 0.01f;
	/** @brief moonDiscRadiance.w modes, matching Sky.hlsl: radiance per texture colour, weather-glare tinted, or the vanilla disc. */
	constexpr float kDiscModeLight = 0.f;
	constexpr float kDiscModeGlare = 1.f;
	constexpr float kDiscModeVanilla = -1.f;

	/** @brief Zeroes negative or non-finite channels of a light color, since light cannot be negative. */
	void ClampLightColor(float3& color)
	{
		for (float* channel : { &color.x, &color.y, &color.z })
			*channel = std::isfinite(*channel) ? std::max(*channel, 0.f) : 0.f;
	}

	/** @brief Luminance of a linear sRGB color in the active working gamut, matching Color::RGBToLuminance. */
	float GetWorkingLuminance(const float3& color)
	{
		if (globals::features::linearLighting.IsACEScgActive()) {
			static const auto matrix = getWhiteAdaptedRGBMatrix("sRGB", "ACEScg");
			const auto working = TransformColor(color, matrix);
			return working.x * 0.2722287168f + working.y * 0.6740817658f + working.z * 0.0536895174f;
		}
		return color.x * 0.2125f + color.y * 0.7154f + color.z * 0.0721f;
	}

	/** @brief The texture a moon's mesh has bound, and its full-moon texture. Game thread, in the capture. Empty for none. */
	std::pair<std::string, std::string> MoonTextures(const RE::Moon* moon)
	{
		// The bound texture rather than the phase's: the engine only swaps it while the moon is faded out
		auto* property = moon && moon->moonMesh ? skyrim_cast<RE::BSSkyShaderProperty*>(moon->moonMesh->GetGeometryRuntimeData().shaderProperty.get()) : nullptr;
		const auto* bound = property ? property->GetBaseTexture() : nullptr;
		if (!bound)
			return {};
		return { std::string(bound->name.c_str()), std::string(moon->stateTextures[RE::Moon::Phases::Phase::kFull].c_str()) };
	}

	/**
	* @brief Re-measures a moon when its bound texture changes; fullMean stays zero when it or the full-moon texture is unreadable.
	* The textures measure on a job. Until both are ready the moon keeps what it had, or upstream's fallback (phase 1, the vanilla
	* disc) before its first measurement.
	*/
	void UpdateMoonPhotometry(PhysicalSky::MoonPhotometry& photometry, const std::string& boundPath, const std::string& fullPath, bool linearLighting)
	{
		if (boundPath == photometry.texturePath)
			return;
		if (boundPath.empty()) {
			photometry = {};
			return;
		}
		const auto full = MoonTexture::GetMeanColor(fullPath, linearLighting);
		const auto current = MoonTexture::GetMeanColor(boundPath, linearLighting);
		if (!full.ready || !current.ready)
			return;
		photometry = { .texturePath = boundPath };
		const float fullLuminance = full.color ? GetWorkingLuminance(*full.color) : 0.f;
		if (current.color && fullLuminance > 0.f) {
			photometry.phase = GetWorkingLuminance(*current.color) / fullLuminance;
			photometry.fullMean = *full.color;
			photometry.currentMean = *current.color;
		}
	}

	/** @brief Solid angle of a square sky billboard whose half-width subtends the given angle. */
	float GetBillboardSolidAngle(float halfAngle)
	{
		const float halfTan = std::tan(halfAngle);
		const float halfTanSq = halfTan * halfTan;
		return 4.f * std::asin(halfTanSq / (1.f + halfTanSq));
	}

	/** @brief Lux control that scales all channels of a light color together, preserving its chromaticity. */
	void DrawIlluminanceControl(const char* label, float3& color, float speed)
	{
		SceneWidgetInterceptor::InterceptFloat3(label, &color.x, [&](float* rgb) {
			float3 bound{ rgb[0], rgb[1], rgb[2] };
			const float previous = GetWorkingLuminance(bound);
			float illuminance = previous;
			if (!ImGui::DragFloat(label, &illuminance, speed, 0.f, FLT_MAX, "%.3f lux", ImGuiSliderFlags_AlwaysClamp) || !std::isfinite(illuminance))
				return false;
			bound = previous > 0.f ? bound * (illuminance / previous) : float3(illuminance);
			rgb[0] = bound.x;
			rgb[1] = bound.y;
			rgb[2] = bound.z;
			return true;
		});
	}

	////////////////////////////////////////////////////////////////////////////////////////////////
	// Scene-scoped aerosol authoring.
	//
	// The scene layer blends numeric addresses, so a scene can only carry the aerosol appearance as
	// the coefficient triple the shader reads: the mixture, loading and humidity are authoring
	// inputs that derive that triple, and a discrete mixture cannot be interpolated at all. In a
	// scene page the feature therefore draws the picker below, which writes the derived coefficients
	// into the armed context's own entries, and leaves the authoring knobs to the main menu.

	constexpr std::string_view kSceneFeatureShortName = "PhysicalSky";

	/// Session UI state of the scene picker: the mixture a scene page is about to write, and the
	/// context it was seeded for. Not persisted, and deliberately outside `settings`.
	struct SceneAerosolPicker
	{
		Aerosol::Type type = Aerosol::Type::Custom;
		float loading = 1.f;
		float humidity = 50.f;
		SceneSettingsManager::SceneContextId context;
		bool seeded = false;
	};

	SceneAerosolPicker sceneAerosolPicker;

	/// One scene entry behind the aerosol optics the shader reads.
	struct AerosolOpticsAddress
	{
		std::string_view settingPath;  // a vector member carries its own path; the scalar has none
		std::string_view settingKey;
		const float* value;
	};

	/// The seven addresses a mixture resolves to. A vector's components are separate entries, keyed
	/// by component, which is how the catalog describes them.
	std::array<AerosolOpticsAddress, 7> GetAerosolOpticsAddresses(const Aerosol::Optics& a_optics)
	{
		return { { { "aerosolScatter", "x", &a_optics.scatter.x },
			{ "aerosolScatter", "y", &a_optics.scatter.y },
			{ "aerosolScatter", "z", &a_optics.scatter.z },
			{ "aerosolAbsorption", "x", &a_optics.absorption.x },
			{ "aerosolAbsorption", "y", &a_optics.absorption.y },
			{ "aerosolAbsorption", "z", &a_optics.absorption.z },
			{ "", "aerosolPhaseG", &a_optics.phaseG } } };
	}

	std::vector<std::string> GetAerosolOpticsSettingPath(const AerosolOpticsAddress& a_address)
	{
		std::vector<std::string> path;
		if (!a_address.settingPath.empty())
			path.emplace_back(a_address.settingPath);
		return path;
	}

	/// Whether an entry this context owns holds a value, rather than being a tombstone.
	bool IsAuthoredAerosolEntry(std::span<const SceneSettingsManager::SettingEntry> a_entries,
		std::optional<size_t> a_index)
	{
		return a_index && *a_index < a_entries.size() && !a_entries[*a_index].deleted;
	}

	/// Writes the coefficients a mixture resolves to into the armed context's own entries, so a
	/// weather or time-of-day transition interpolates the optics rather than switching the mixture.
	/// @return How many addresses the context now authors.
	size_t WriteSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context,
		const Aerosol::Optics& a_optics)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(a_context);
		const auto featureName = std::string(kSceneFeatureShortName);
		const auto addresses = GetAerosolOpticsAddresses(a_optics);

		// Structure first: clearing a tombstone or adding an entry renumbers the entries behind it,
		// so no index may be carried across this pass (the interceptor's guard resolves the same way).
		for (const auto& address : addresses) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			if (!SceneSettingsManager::IsSettingAllowedForType(rules.sceneType, featureName, path, key,
					rules.requireNumeric))
				continue;
			auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (index && !IsAuthoredAerosolEntry(manager->GetContextEntries(a_context), index)) {
				// A tombstone holds no value, so it goes before the new one lands.
				manager->ClearContextTombstone(a_context, featureName, path, key);
				index = std::nullopt;
			}
			if (!index)
				manager->AddContextSetting(a_context, featureName, path, key, true);
		}

		// Value pass: every address the context can hold now resolves to a live entry.
		std::array<SceneSettingsManager::EntryValueUpdate, 7> updates{};
		size_t count = 0;
		for (const auto& address : addresses) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			const auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (!index)
				continue;
			updates[count++] = { *index, json(*address.value) };
		}
		if (count == 0)
			return 0;

		// One atomic update, saved and reapplied once: the adds above only deferred their own save.
		manager->UpdateContextEntryValues(a_context, std::span(updates.data(), count));
		return count;
	}

	/// How many of the coefficients in a context come from the context's own entries.
	size_t CountSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context)
	{
		const Aerosol::Optics none{};
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto featureName = std::string(kSceneFeatureShortName);
		const auto entries = manager->GetContextEntries(a_context);
		size_t authored = 0;
		for (const auto& address : GetAerosolOpticsAddresses(none)) {
			if (IsAuthoredAerosolEntry(entries,
					manager->FindContextUserEntry(a_context, featureName,
						GetAerosolOpticsSettingPath(address), std::string(address.settingKey))))
				++authored;
		}
		return authored;
	}

	/// Drops every coefficient this context authored, restoring inheritance from the layers below.
	void ClearSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context)
	{
		const Aerosol::Optics none{};
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto featureName = std::string(kSceneFeatureShortName);
		for (const auto& address : GetAerosolOpticsAddresses(none)) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			const auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (index && IsAuthoredAerosolEntry(manager->GetContextEntries(a_context), index))
				manager->RemoveContextSetting(a_context, *index);
		}
	}

	/// The scene page's substitute for the authoring knobs: pick a mixture, and its coefficients
	/// become this context's own. The knobs themselves hold no scene value, which is why the scene
	/// policy bars them.
	void DrawSceneAerosolPicker(const SceneSettingsManager::SceneContextId& a_context,
		const char* const a_typeNames[], int a_typeCount)
	{
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(a_context);
		// Judged on the scalar coefficient, which every context that can hold the aerosol look accepts.
		const bool allowed = SceneSettingsManager::IsSettingAllowedForType(rules.sceneType,
			std::string(kSceneFeatureShortName), {}, "aerosolPhaseG", rules.requireNumeric);

		ImGui::TextWrapped("%s", T(TKEY("aerosol_scene_desc"),
									 "Scenes blend the optical coefficients below, so a mixture is written as the coefficients it resolves to. Particle loading and relative humidity are authoring inputs and are not stored per scene."));

		ImGui::BeginDisabled(!allowed);

		bool changed = false;
		int type = static_cast<int>(sceneAerosolPicker.type);
		if (ImGui::Combo(T(TKEY("aerosol_type"), "Aerosol Type"), &type, a_typeNames, a_typeCount)) {
			sceneAerosolPicker.type = type > 0 && type < static_cast<int>(Aerosol::Type::Count) ?
			                              static_cast<Aerosol::Type>(type) :
			                              Aerosol::Type::Custom;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("aerosol_type_desc"), "OPAC mixtures: continental clean, maritime clean, urban, and desert. Marine particles respond strongly to humidity; urban pollution includes absorbing soot. Dust also contains a water-soluble fraction."));

		if (sceneAerosolPicker.type != Aerosol::Type::Custom) {
			changed |= ImGui::SliderFloat(T(TKEY("aerosol_loading"), "Particle Loading"), &sceneAerosolPicker.loading, 0.f, 10.f, "%.2f x", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_loading_desc"), "Multiplies the selected type's reference dry particle number densities. 1x uses the OPAC reference mixture; 0 removes aerosols. Humidity changes particle size, not this loading. This is not AQI or PM2.5."));
			changed |= ImGui::SliderFloat(T(TKEY("aerosol_humidity"), "Relative Humidity"), &sceneAerosolPicker.humidity, 0.f, 99.f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_humidity_desc"), "Effective relative humidity throughout the aerosol layer. Uses OPAC hygroscopic growth data from 0 to 99% RH. Higher humidity usually increases scattering; absorption and forward scattering follow the selected mixture. Does not simulate condensation or fog droplets."));
		}

		if (changed && sceneAerosolPicker.type != Aerosol::Type::Custom) {
			WriteSceneAerosolOptics(a_context,
				Aerosol::Evaluate(sceneAerosolPicker.type, sceneAerosolPicker.loading, sceneAerosolPicker.humidity));
		}

		const auto authored = CountSceneAerosolOptics(a_context);
		if (authored > 0) {
			ImGui::Text(T(TKEY("aerosol_scene_authored"), "Aerosol coefficients stored for this scene: %zu of 7."), authored);
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("aerosol_scene_clear"), "Clear"))) {
				ClearSceneAerosolOptics(a_context);
				changed = true;
			}
		} else {
			ImGui::TextDisabled("%s", T(TKEY("aerosol_scene_inherited"), "Aerosol coefficients: inherited from the parent settings."));
		}

		ImGui::EndDisabled();

		if (!allowed)
			Util::AddTooltip(T(TKEY("aerosol_scene_unsupported"), "This scene type cannot store aerosol coefficients."), Util::kTooltipWhenDisabled);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////

PhysicalSky::PhysicalSky()
{
	settings.enabled.Bind(CS::SettingRegistry::Declare("PhysicalSky.enabled"));
	settings.enableVolumetricClouds.Bind(CS::SettingRegistry::Declare("PhysicalSky.enableVolumetricClouds"));
	settings.forceEnableAllInteriorCells.Bind(CS::SettingRegistry::Declare("PhysicalSky.forceEnableAllInteriorCells"));
}

void PhysicalSky::DataLoaded()
{
	cloudStormManager.LoadInstances();
	voxelCloudManager.LoadInstances();
#if !defined(CS_RELEASE_PROFILE)
	// For test runs: "call physicalsky.lightning=<seed>" starts a discharge from that seed, as the New Lightning button does.
	::Testing::RegisterFeatureCommand("physicalsky", "lightning", [this](const std::string& a_arg, std::string& a_error) {
		uint32_t seed = 0;
		const auto [end, error] = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), seed);
		if (a_arg.empty() || error != std::errc{} || end != a_arg.data() + a_arg.size()) {
			a_error = fmt::format("lightning takes a seed, not '{}'", a_arg);
			return false;
		}
		lightning.RequestTrigger(seed);
		return true;
	});
#endif
	if (!globals::features::skySync.loaded) {
		failedLoadedMessage = T("feature.physical_sky.sky_sync_required", "Sky Sync is required for Physical Sky to function.");
		loaded = false;
	}
}

void PhysicalSky::RestoreDefaultSettings()
{
	settings = {};
	// The scene picker mirrors the inputs it seeds from, so it goes back with them.
	sceneAerosolPicker = {};
}

void PhysicalSky::LoadSettings(json& o_json)
{
	// The aerosol mixture, loading and humidity are authoring inputs: the value the shader reads and
	// the scene layer blends is the coefficient triple they resolve to. A document that moves one of
	// the three (a config, a preset, a feature override) therefore has to re-derive that triple,
	// while a document carrying only the scene layer's own values leaves the inputs alone - which is
	// what keeps a blend of the inputs from overwriting the blend of the coefficients.
	const auto loadedType = settings.aerosolType;
	const auto loadedLoading = settings.aerosolLoading;
	const auto loadedHumidity = settings.aerosolHumidity;
	settings = o_json;
	settings.cloudBlurRadius = std::clamp(settings.cloudBlurRadius, 0, 2);
	settings.SanitizeLightning();
	for (auto* color : { &settings.sunlightColor, &settings.masserColor, &settings.secundaColor })
		ClampLightColor(*color);
	if (settings.aerosolType != loadedType ||
		settings.aerosolLoading != loadedLoading ||
		settings.aerosolHumidity != loadedHumidity)
		settings.ApplyAerosolOptics();
}

void PhysicalSky::SaveSettings(json& o_json)
{
	o_json = settings;
}

Aerosol::Optics PhysicalSky::Settings::GetAerosolOptics() const
{
	if (aerosolType > Aerosol::Type::Custom && aerosolType < Aerosol::Type::Count)
		return Aerosol::Evaluate(aerosolType, aerosolLoading, aerosolHumidity);
	return { aerosolScatter, aerosolAbsorption, aerosolPhaseG };
}

void PhysicalSky::Settings::ApplyAerosolOptics()
{
	// Custom already answers with the members, so this leaves an authored coefficient set untouched.
	const auto optics = GetAerosolOptics();
	aerosolScatter = optics.scatter;
	aerosolAbsorption = optics.absorption;
	aerosolPhaseG = optics.phaseG;
}

bool PhysicalSky::VolumetricCloudsEnabled() const
{
	// In the graph modes, native too, the clouds are the render graph's (ORGVolumetricClouds), and the toggle is the adopted one.
	const bool clouds = ORGPhysicalSky::On() ? ORGPhysicalSky::FrameValue(settings.enableVolumetricClouds) : settings.enableVolumetricClouds.Get();
	return clouds && !volumetricScreenResourcesFailed;
}

bool PhysicalSky::IsActive() const
{
	// Needs Linear Lighting, which only Post Processing mode runs.
	const bool enabled = ORGPhysicalSky::On() ? ORGPhysicalSky::FrameValue(settings.enabled) : settings.enabled.Get();
	return loaded && enabled && PostProcessingMode::Get() == PostProcessingMode::Mode::PostProcessing;
}

void PhysicalSky::DrawSettings()
{
	const Util::LockedSection modeLock(PostProcessingMode::Get() != PostProcessingMode::Mode::PostProcessing,
		globals::features::effects11.OwnsFeature(E11Handoff::Feature::PhysicalSky) ?
			T("common.settings_managed_by_enb", "This setting is managed by Effects 11.") :
			T(TKEY("requires_post_processing"), "Physical Sky requires Post Processing mode, which runs Linear Lighting. Select Post Processing on the Post Processing page."));

	if (SceneWidgetInterceptor::IsArmed())
		ImGui::TextWrapped("%s", T(TKEY("scene_settings_hint"), "Scene settings control sunlight, atmosphere and the cloud weather: coverage, altitude, shape, motion, lighting and cirrus. Map source, noise and rendering quality stay global and are hidden while editing a scene. Interior settings require Physical Sky to be enabled for interiors."));

	if (ImGui::BeginTabBar("##PHYSSKY")) {
		if (ImGui::BeginTabItem(T(TKEY("general"), "General"))) {
			SettingsGeneral();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("celestials"), "Celestials"))) {
			SettingsCelestials();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("atmosphere"), "Atmosphere"))) {
			SettingsAtmosphere();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("clouds"), "Clouds"))) {
			SettingsClouds();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("weather_effects"), "Weather Effects"))) {
			SettingsWeatherEffects();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
}

void PhysicalSky::SettingsGeneral()
{
	const auto currentWorldspaceName = GetCurrentWorldspaceEditorID();
	const bool inInterior = IsCurrentCellInterior();

	if (ImGui::BeginTable("Info", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchSame, { -1, 0 })) {
		ImGui::TableNextColumn();
		ImGui::Text("%s", T(TKEY("shader_status"), "Shader Status: "));
		ImGui::TableNextColumn();
		if (shaders.Pending())
			ImGui::TextColored(Util::Colors::GetWarning(), "%s", T(TKEY("compiling"), "Compiling"));
		else if (ShadersOK())
			ImGui::TextColored({ 0, 1, 0, 1 }, T("feature.physical_sky.ok", "OK"));
		else
			ImGui::TextColored({ 1, 0, 0, 1 }, T("feature.physical_sky.error", "ERROR"));

		ImGui::TableNextColumn();
		ImGui::Text("%s", T(TKEY("worldspace"), "Worldspace: "));
		ImGui::TableNextColumn();

		if (inInterior) {
			if (settings.forceEnableAllInteriorCells)
				ImGui::Text("%s", T(TKEY("interior_enabled_forced"), "Interior (Enabled, Forced)"));
			else
				ImGui::Text("%s", T(TKEY("interior_disabled"), "Interior (Disabled)"));
		} else if (!currentWorldspaceName.empty()) {
			if (settings.worldspaceWhitelist.contains(currentWorldspaceName)) {
				ImGui::Text(T(TKEY("enabled_whitelist"), "%s (Enabled, Whitelist)"), currentWorldspaceName.c_str());
			} else if (settings.enableAllExteriorCells) {
				ImGui::Text(T(TKEY("enabled_fallback_z_bottom"), "%s (Enabled, Fallback Z Bottom)"), currentWorldspaceName.c_str());
			} else {
				ImGui::Text(T(TKEY("disabled"), "%s (Disabled)"), currentWorldspaceName.c_str());
			}
		} else {
			ImGui::Text("%s", T(TKEY("unknown_worldspace_unavailable"), "Unknown (Worldspace Unavailable)"));
		}

		ImGui::EndTable();
	}

	Util::Checkbox(T(TKEY("enabled"), "Enabled"), settings.enabled);
	ImGui::SameLine();
	ImGui::Checkbox(T(TKEY("enable_all_exterior_cells"), "Enable All Exterior Cells"), &settings.enableAllExteriorCells);
	Util::HoverTip(T(TKEY("enable_all_exterior_cells_tooltip"), "Runs Physical Sky in every exterior worldspace. Worldspaces missing from the whitelist use Fallback Z Bottom as their ground level."));
	ImGui::SameLine();
	Util::Checkbox(T(TKEY("force_enable_all_interior_cells"), "Force Enable All Interior Cells"), settings.forceEnableAllInteriorCells);
	Util::HoverTip(T(TKEY("force_enable_all_interior_cells_tooltip"), "Runs Physical Sky in every interior cell, using Fallback Z Bottom as the ground level. Mainly useful for interiors with a visible sky."));
	if (settings.enableAllExteriorCells || settings.forceEnableAllInteriorCells) {
		ImGui::InputFloat(T(TKEY("fallback_z_bottom"), "Fallback Z Bottom"), &settings.fallbackZBottom, 10.f, 100.f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("used_when_current_worldspace_is_not_in_whitelist"), "Used when the current worldspace is not in the whitelist or its data is unavailable, including forced interiors."));
	}

	if (!SceneWidgetInterceptor::IsArmed()) {
		ImGui::SeparatorText(T(TKEY("worldspace_whitelist"), "Worldspace Whitelist"));
		static std::string newWorldspaceEditorID;
		static float newWorldspaceZBottom = -14500.f;

		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
		ImGui::InputTextWithHint(T(TKEY("editor_id"), "Editor ID"), "Tamriel", &newWorldspaceEditorID);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
		ImGui::InputFloat(T(TKEY("z_bottom"), "Z Bottom"), &newWorldspaceZBottom, 10.f, 100.f, "%.1f");
		Util::HoverTip(T(TKEY("z_bottom_tooltip"), "Height of the worldspace's ground level in game units. Atmosphere and cloud altitudes are measured from it."));

		const auto addOrUpdateWorldspace = [&](std::string editorID, float zBottom) {
			editorID = TrimEditorID(std::move(editorID));
			if (!editorID.empty())
				settings.worldspaceWhitelist[editorID].zBottom = zBottom;
		};

		if (ImGui::Button(T(TKEY("add_update"), "Add / Update"))) {
			addOrUpdateWorldspace(newWorldspaceEditorID, newWorldspaceZBottom);
		}

		if (!currentWorldspaceName.empty()) {
			ImGui::SameLine();
			const auto currentIt = settings.worldspaceWhitelist.find(currentWorldspaceName);
			const bool currentWhitelisted = currentIt != settings.worldspaceWhitelist.end();
			if (ImGui::Button(currentWhitelisted ? T(TKEY("remove_current_worldspace"), "Remove Current Worldspace") : T(TKEY("add_current_worldspace"), "Add Current Worldspace"))) {
				if (currentWhitelisted) {
					settings.worldspaceWhitelist.erase(currentIt);
				} else {
					addOrUpdateWorldspace(currentWorldspaceName, newWorldspaceZBottom);
				}
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", currentWorldspaceName.c_str());
		}

		if (ImGui::BeginTable("WorldspaceWhitelist", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp, { -1, 0 })) {
			ImGui::TableSetupColumn(T(TKEY("editor_id"), "Editor ID"));
			ImGui::TableSetupColumn(T(TKEY("z_bottom"), "Z Bottom"), ImGuiTableColumnFlags_WidthFixed, 160.f);
			ImGui::TableSetupColumn(T(TKEY("action"), "Action"), ImGuiTableColumnFlags_WidthFixed, 90.f);
			ImGui::TableHeadersRow();

			std::string removeEditorID;
			for (auto& [editorID, info] : settings.worldspaceWhitelist) {
				ImGui::PushID(editorID.c_str());
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted(editorID.c_str());

				ImGui::TableSetColumnIndex(1);
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::InputFloat("##ZBottom", &info.zBottom, 10.f, 100.f, "%.1f");

				ImGui::TableSetColumnIndex(2);
				if (ImGui::Button(T(TKEY("remove"), "Remove"), { -1, 0 }))
					removeEditorID = editorID;

				ImGui::PopID();
			}

			if (!removeEditorID.empty())
				settings.worldspaceWhitelist.erase(removeEditorID);

			ImGui::EndTable();
		}
	}

	ImGui::SeparatorText(T(TKEY("post_processing"), "Post Processing"));
	{
		ImGui::SliderFloat(T(TKEY("vanilla_mix"), "Vanilla Mix"), &settings.vanillaMix, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("blend_in_vanilla_sky_color"), "Blend in vanilla sky color."));
	}
}

void PhysicalSky::SettingsCelestials()
{
	InfoBox(T(TKEY("the_sun_and_moons_and_their_lights"), "The sun and moons, and their lights."));

	ImGui::Checkbox(T(TKEY("override_directional_light"), "Override Directional Light"), &settings.overrideDirLight);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("overrides_the_color_of_directional_light_linear_tonemapper"), "Overrides the color of directional light. A 1.0 transmittance mix is recommended."));
	ImGui::SliderFloat(T(TKEY("transmittance_mix"), "Transmittance Mix"), &settings.trMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("apply_additional_atmospheric_tranmisttance_on_the_directional_light"),
							  "Applies additional atmospheric transmittance to the directional light.\n"
							  "Gives natural yellowing at sunset with white sunlight."));

	ImGui::SeparatorText(T(TKEY("sky_statics"), "Sky Statics"));
	{
		ImGui::Checkbox(T(TKEY("light_sky_statics"), "Light Sky Statics"), &settings.lightSkyStatics);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("treat_sky_statics_as_albedo_and_tint_them"), "Treat sky statics as albedo and tint them with directional lighting."));

		ImGui::BeginDisabled(!settings.lightSkyStatics);
		ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.skyStaticsBrightness, 0.f, 4.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("multiplies_directional_lighting_applied_to_sky_statics"), "Multiplies directional lighting applied to sky statics."));
		ImGui::EndDisabled();
	}

	ImGui::SeparatorText(T(TKEY("sun"), "Sun"));
	{
		ImGui::PushID("Sun");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.sunlightColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.sunlightColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("sun_light_color_hint"), "Linear RGB illuminance before atmospheric extinction. The lux control scales all channels together, preserving the color."));
		DrawIlluminanceControl(T(TKEY("sun_illuminance"), "Solar Illuminance"), settings.sunlightColor, kSunIlluminanceSpeed);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("sun_illuminance_hint"), "Illuminance on a surface perpendicular to the sun, before atmospheric extinction: 10 lux supplies 10 linear lighting units. Calibrated for Linear Lighting + PBR with Override Directional Light enabled. Directional Light Multiplier, horizon fading and shadows apply afterward."));
		ImGui::Checkbox(T(TKEY("procedural_sun"), "Procedural Sun"), &settings.proceduralSun);
		Util::HoverTip(T(TKEY("procedural_sun_tooltip"), "Draws the sun as a limb-darkened disc sized by Sun Disk Angular Radius instead of the vanilla sun texture."));
		ImGui::SliderAngle(T(TKEY("sun_disk_angular_radius"), "Sun Disk Angular Radius"), &settings.sunDiskRad, 0.f, 10.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("real_world_sun_disk_angular_radius_is_about"), "The real sun's angular radius is about 0.27 degrees."));
		ImGui::PopID();
	}

	const auto drawMoonIlluminance = [](float3& color) {
		DrawIlluminanceControl(T(TKEY("moon_illuminance"), "Lunar Illuminance"), color, kMoonIlluminanceSpeed);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("moon_illuminance_hint"), "Full-moon illuminance on a surface perpendicular to the moon, before atmospheric extinction. Other phases scale it by how much of the moon texture is lit, and the visible disc is drawn to match. Scales all channels together, preserving the color."));
	};

	const auto moonDiskRadiusTip = [] {
		Util::HoverTip(T(TKEY("moon_disk_angular_radius_tooltip"), "Apparent angular radius of the moon. Scales the drawn moon and the size of the light source used for its lighting."));
	};

	const auto drawDiscMatchLight = [](bool& matchLight) {
		ImGui::Checkbox(T(TKEY("moon_disc_match_light"), "Disc Matches Light Color"), &matchLight);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("moon_disc_match_light_hint"), "Tint the visible moon with its Light Color. Off uses the weather's moon glare color instead. Brightness follows Lunar Illuminance either way."));
	};

	ImGui::SeparatorText(T(TKEY("masser"), "Masser"));
	{
		ImGui::PushID("Masser");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.masserColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.masserColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("light_color_hint"), "Light color before it passes through the atmosphere (extraterrestrial radiance)."));
		drawMoonIlluminance(settings.masserColor);
		ImGui::SliderAngle(T(TKEY("disk_angular_radius"), "Disk Angular Radius"), &settings.masserDiskRad, 0.05f, 30.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		moonDiskRadiusTip();
		drawDiscMatchLight(settings.masserDiscMatchLight);
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("secunda"), "Secunda"));
	{
		ImGui::PushID("Secunda");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.secundaColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.secundaColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("light_color_hint"), "Light color before it passes through the atmosphere (extraterrestrial radiance)."));
		drawMoonIlluminance(settings.secundaColor);
		ImGui::SliderAngle(T(TKEY("disk_angular_radius"), "Disk Angular Radius"), &settings.secundaDiskRad, 0.05f, 30.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		moonDiskRadiusTip();
		drawDiscMatchLight(settings.secundaDiscMatchLight);
		ImGui::PopID();
	}
}

void PhysicalSky::SettingsAtmosphere()
{
	InfoBox(T(TKEY("the_composition_and_physical_properties_of_the_atmosphere"), "The composition and physical properties of the atmosphere."));

	ImGui::TextWrapped("%s", T("feature.view_atmosphere.quality_location", "Grid quality and temporal sampling are configured in Atmosphere and Fog."));

	ImGui::SliderFloat(T(TKEY("ap_luminance_mix"), "AP Luminance Mix"), &settings.apLumMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("add_light_scattered_by_air_aerial_perspective_to"), "Add light scattered by air (Aerial Perspective) to the scene."));
	ImGui::SliderFloat(T(TKEY("ap_transmittance_mix"), "AP Transmittance Mix"), &settings.apTrMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("remove_light_absorbed_by_air_aerial_perspective_from"), "Remove light absorbed by air (Aerial Perspective) from the scene."));

	if (globals::features::viewAtmosphere.settings.enabled)
		ImGui::TextWrapped("%s", T(TKEY("froxel_mix_hint"), "In the shared volume, AP mixes scale air scattering and extinction, including the foreground atmosphere of the sky. Fog density is independent."));

	ImGui::BeginDisabled(globals::features::viewAtmosphere.IsReady());
	ImGui::Checkbox(T(TKEY("half_resolution_cloud_shadow"), "Half Resolution Cloud Shadow"), &settings.halfResApShadow);
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("froxel_shadow_hint"), "The shared atmosphere volume computes shadows per froxel. This option only affects the fallback AP shadow pass."));

	ImGui::SliderFloat2(T(TKEY("cloud_shadow_remap"), "Cloud Shadow Remap"), &settings.cloudShadowRemapRange.x, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("cloud_shadow_remap_tooltip"), "Maps cloud transmittance to the shadow cast into the air. Below the first value the air is fully shadowed; above the second it is fully lit. A narrower range gives sharper light shafts."));

	ImGui::SeparatorText(T(TKEY("air_molecules_rayleigh"), "Air Molecules (Rayleigh)"));
	{
		ImGui::PushID("Rayleigh");
		ImGui::TextWrapped("%s", T(TKEY("particles_much_smaller_than_the_wavelength_of_light"),
									 "Particles much smaller than the wavelength of light, which scatter almost equally forward and backward. "
									 "On Earth, they make the sky blue and, at sunset, red. Usually needs no change."));

		Util::ColorEdit3(T(TKEY("scatter_srgb"), "Scatter (sRGB)"), &settings.rayleighScatter.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		Util::HoverTip(T(TKEY("rayleigh_scatter_tooltip"), "Sea-level scattering per channel, per megametre. Used with an sRGB working gamut; the AP1 values below are used with a wide gamut. Stronger blue scattering deepens the sky's blue and reddens sunsets."));
		Util::ColorEdit3(T(TKEY("scatter_ap1"), "Scatter (AP1)"), &settings.rayleighScatterAP1.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("band_averaged_coefficients_for_acescg_ap1_primaries_computed"), "Band-averaged coefficients for ACEScg (AP1) primaries, computed via CIE 1931 spectral integration."));
		ImGui::SliderFloat(T(TKEY("falloff"), "Falloff"), &settings.rayleighFalloff, 0.f, 2.f, "%.2f km^-1");
		Util::HoverTip(T(TKEY("rayleigh_falloff_tooltip"), "How quickly air thins with altitude: density falls by a factor of e every 1/falloff km. Earth is about 0.115 (an 8.7 km scale height)."));
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("aerosol_mie"), "Aerosol (Mie)"));
	{
		ImGui::PushID("Mie");
		ImGui::TextWrapped("%s", T(TKEY("aerosol_model_desc"), "Suspended particles scatter and absorb light. Choose an aerosol type to control particle loading and relative humidity, or Custom to edit optical coefficients."));
		const char* types[] = {
			T(TKEY("aerosol_custom"), "Custom"),
			T(TKEY("aerosol_continental"), "Continental"),
			T(TKEY("aerosol_maritime"), "Marine"),
			T(TKEY("aerosol_urban"), "Urban pollution"),
			T(TKEY("aerosol_desert"), "Desert dust")
		};
		// The proxy stays a plain cast of the stored enum: the scene settings catalog
		// resolves a combo's backing setting through exactly this shape, and a ternary
		// here would leave the setting out of the catalog.
		int type = static_cast<int>(settings.aerosolType);

		// A scene page authors the coefficients the shader reads, because that is the only part of
		// the aerosol look a transition can interpolate; the main menu authors the mixture those
		// coefficients come from. Both end up at the same three addresses, so the widgets below are
		// drawn once and the mixture never has to be an interpolated value.
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		const bool sceneScoped = scene && !scene->baseline;
		if (sceneScoped) {
			// Seed once per context: a scene page opens on the look the author already sees.
			if (!sceneAerosolPicker.seeded || sceneAerosolPicker.context != scene->contextId) {
				sceneAerosolPicker.type = settings.aerosolType < Aerosol::Type::Count ?
				                              settings.aerosolType :
				                              Aerosol::Type::Custom;
				sceneAerosolPicker.loading = settings.aerosolLoading;
				sceneAerosolPicker.humidity = settings.aerosolHumidity;
				sceneAerosolPicker.context = scene->contextId;
				sceneAerosolPicker.seeded = true;
			}
			DrawSceneAerosolPicker(scene->contextId, types, IM_ARRAYSIZE(types));
		} else {
			if (type < 0 || type >= static_cast<int>(Aerosol::Type::Count))
				type = 0;
			if (ImGui::Combo(T(TKEY("aerosol_type"), "Aerosol Type"), &type, types, IM_ARRAYSIZE(types))) {
				// Selecting a mixture re-derives the coefficients; switching back to Custom keeps
				// them, because a physical mixture had already written them, so the look is
				// continuous either way.
				settings.aerosolType = static_cast<Aerosol::Type>(type);
				settings.ApplyAerosolOptics();
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_type_desc"), "OPAC mixtures: continental clean, maritime clean, urban, and desert. Marine particles respond strongly to humidity; urban pollution includes absorbing soot. Dust also contains a water-soluble fraction."));

			if (type != 0) {
				if (ImGui::SliderFloat(T(TKEY("aerosol_loading"), "Particle Loading"), &settings.aerosolLoading, 0.f, 10.f, "%.2f x", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp))
					settings.ApplyAerosolOptics();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("aerosol_loading_desc"), "Multiplies the selected type's reference dry particle number densities. 1x uses the OPAC reference mixture; 0 removes aerosols. Humidity changes particle size, not this loading. This is not AQI or PM2.5."));
				if (ImGui::SliderFloat(T(TKEY("aerosol_humidity"), "Relative Humidity"), &settings.aerosolHumidity, 0.f, 99.f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp))
					settings.ApplyAerosolOptics();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("aerosol_humidity_desc"), "Effective relative humidity throughout the aerosol layer. Uses OPAC hygroscopic growth data from 0 to 99% RH. Higher humidity usually increases scattering; absorption and forward scattering follow the selected mixture. Does not simulate condensation or fog droplets."));
			}
		}
		// A scene page shows the coefficients whatever mixture they came from: they are what that
		// page stores, and the picker above is only a shortcut for writing them.
		if (sceneScoped || type == 0) {
			ImGui::SliderFloat(T(TKEY("anisotropy"), "Anisotropy"), &settings.aerosolPhaseG, -0.999f, 0.999f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			Util::HoverTip(T(TKEY("aerosol_anisotropy_tooltip"), "Henyey-Greenstein asymmetry of aerosol scattering. Values near 1 gather light into a bright glow around the sun; 0 scatters equally in all directions."));
			Util::ColorEdit3(T(TKEY("scatter"), "Scatter"), &settings.aerosolScatter.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
			Util::HoverTip(T(TKEY("aerosol_scatter_tooltip"), "Ground-level aerosol scattering per channel, per megametre. Higher values give a hazier, whiter horizon and shorter visibility."));
			Util::ColorEdit3(T(TKEY("absorption"), "Absorption"), &settings.aerosolAbsorption.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
			Util::HoverTip(T(TKEY("aerosol_absorption_tooltip"), "Ground-level aerosol absorption per channel, per megametre. Absorbed light is lost rather than scattered, so higher values darken and dirty the haze, as with smoke or soot."));
		}
		if (ImGui::TreeNode(T(TKEY("aerosol_vertical_distribution"), "Vertical Distribution"))) {
			ImGui::SliderFloat(T(TKEY("falloff"), "Falloff"), &settings.aerosolFalloff, 0.f, 2.f, "%.2f km^-1");
			Util::HoverTip(T(TKEY("aerosol_falloff_tooltip"), "How quickly aerosols thin with altitude: density falls by a factor of e every 1/falloff km. Higher values keep the haze closer to the ground."));
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("ozone"), "Ozone"));
	{
		ImGui::PushID("Ozone");
		ImGui::TextWrapped("%s", T(TKEY("the_ozone_layer_high_up_in_the_sky"),
									 "The ozone layer high in the atmosphere. It mainly absorbs certain wavelengths of light, "
									 "which keeps the zenith sky blue, especially at sunrise and sunset."));

		Util::ColorEdit3(T(TKEY("absorption_srgb"), "Absorption (sRGB)"), &settings.ozoneAbsorption.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		Util::HoverTip(T(TKEY("ozone_absorption_tooltip"), "Peak ozone absorption per channel, per megametre. Used with an sRGB working gamut; the AP1 values below are used with a wide gamut. Absorbing red and green keeps twilight skies blue."));
		Util::ColorEdit3(T(TKEY("absorption_ap1"), "Absorption (AP1)"), &settings.ozoneAbsorptionAP1.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("band_averaged_coefficients_for_acescg_ap1_primaries_computed_2"), "Band-averaged coefficients for ACEScg (AP1) primaries, computed via CIE 1931 spectral integration."));
		ImGui::DragFloat(T(TKEY("mean_altitude"), "Mean Altitude"), &settings.ozoneAltitude, .1f, 0.f, 100.f, "%.3f km");
		Util::HoverTip(T(TKEY("ozone_altitude_tooltip"), "Altitude where the ozone layer is densest."));
		ImGui::DragFloat(T(TKEY("layer_thickness"), "Layer Thickness"), &settings.ozoneThickness, .1f, 0.f, 50.f, "%.3f km");
		Util::HoverTip(T(TKEY("ozone_thickness_tooltip"), "Total height of the ozone layer around its mean altitude. Density tapers linearly from the peak to zero at both edges."));
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("planetary_parameters"), "Planetary Parameters"));
	{
		const auto planetRadiusTip = [] {
			Util::HoverTip(T(TKEY("planet_radius_is_the_distance_from_the_planet"),
				"Planet radius is the distance from the planet center to sea level.\n"
				"Atmosphere radius is the distance from the planet center to the top of atmosphere.\n"
				"On Earth, they are about 6360 km and 6420 km respectively."));
		};
		ImGui::InputFloat(T(TKEY("planet_radius"), "Planet Radius"), &settings.planetRadius, 1.f, 100000.f, "%.1f km");
		planetRadiusTip();
		ImGui::InputFloat(T(TKEY("atmosphere_radius"), "Atmosphere Radius"), &settings.atmosphereRadius, 1.f, 100000.f, "%.1f km");
		planetRadiusTip();
	}
}

void PhysicalSky::SettingsClouds()
{
	DrawCloudStatus();
	ImGui::Spacing();

	ImGui::BeginDisabled(!settings.enableVolumetricClouds);
	SettingsVolumetricClouds();
	ImGui::EndDisabled();

	ImGui::Spacing();
	DrawVanillaCloudSection();
}

void PhysicalSky::DrawCloudStatus()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();
	static Util::ConfirmationPopup redesignWarning;

	// Stays off until the warning is accepted; scene replicas bind the checkbox, so they skip it
	if (Util::Checkbox(T(TKEY("enable_volumetric_clouds"), "Enable Volumetric Clouds"), settings.enableVolumetricClouds) && settings.enableVolumetricClouds && !scene) {
		settings.enableVolumetricClouds = false;
		redesignWarning.title = std::format("{}###VolumetricCloudsRedesignWarning", T(TKEY("volumetric_clouds_warning_title"), "Experimental Volumetric Clouds"));
		redesignWarning.message = T(TKEY("volumetric_clouds_warning"),
			"Volumetric clouds are experimental and will be redesigned in upcoming updates. Their settings may be reset or lost after an update.");
		redesignWarning.confirmLabel = T(TKEY("volumetric_clouds_warning_confirm"), "Enable Anyway");
		redesignWarning.Request();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_volumetric_clouds_tooltip"), "Enable ray-marched volumetric clouds with NDF-based cloud shapes."));
	ImGui::SameLine();
	Util::Badge(T("feature.post_processing.experimental_badge", "Experimental"), Util::Colors::GetWarning());
	if (redesignWarning.Draw())
		settings.enableVolumetricClouds = true;

	if (settings.enableVolumetricClouds) {
		const bool ready = VolumetricCloudsEnabled() && ShadersOK();
		ImGui::SameLine();
		Util::Badge(ready ? T(TKEY("cloud_status_ready"), "Ready") : T(TKEY("cloud_status_unavailable"), "Not Ready"),
			ready ? Util::Colors::GetSuccess() : Util::Colors::GetWarning());
		if (ImGui::IsItemHovered())
			Util::AddTooltip(T(TKEY("cloud_status_tooltip"),
				"Ready means the cloud shaders and the generated shape noise are available. Not Ready usually means shaders are still compiling or a required cloud texture is missing."));
		if (volumetricScreenResourcesFailed)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_targets_failed"),
												 "Volumetric clouds are off for this session because their screen targets could not be created, usually from running out of video memory. Restart the game to retry."));
	}

	if (scene) {
		if (!settings.enableVolumetricClouds)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_scene_disabled_global"),
												 "Volumetric clouds are disabled in the global feature settings, so this scene cannot show clouds until they are enabled there."));
		else
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_scene_scope"),
												   "Editing this scene's cloud weather. Map source, noise inputs and rendering quality stay global and are hidden here."));
	}

	DrawCloudLayerProfile();
}

void PhysicalSky::DrawCloudLayerProfile()
{
	const auto& low = settings.cloudLayer.low;
	const auto& cirrus = settings.cloudLayer.cirrus;
	const float2 altitudeKm = low.GetNdfAltitudeRangeKm();
	const float cirrusKm = cirrus.GetAltitudeKm();
	const auto middleAltitude = settings.cloudLayer.middle.GetAltitudeRange();
	const float scale = Util::GetUIScale();
	const float width = ImGui::GetContentRegionAvail().x;
	const float height = 184.0f * scale;
	if (width < 240.0f * scale || height <= 0.0f)
		return;

	const ImVec2 min = ImGui::GetCursorScreenPos();
	const ImVec2 max{ min.x + width, min.y + height };
	auto* drawList = ImGui::GetWindowDrawList();
	const ImVec4 accent = Util::Colors::GetAccent();
	const ImVec4 secondary = Util::Colors::GetSecondary();
	const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 mutedColor = ImGui::ColorConvertFloat4ToU32(secondary);
	const ImVec4 frame = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
	const ImU32 panelColor = ImGui::ColorConvertFloat4ToU32({ frame.x, frame.y, frame.z, 0.35f });
	const ImU32 bandEdge = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.85f });
	const ImU32 gridColor = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.12f });
	const ImVec4 popup = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	const ImU32 chipColor = ImGui::ColorConvertFloat4ToU32({ popup.x, popup.y, popup.z, 0.82f });
	const float rounding = ImGui::GetStyle().FrameRounding;

	drawList->AddRectFilled(min, max, panelColor, rounding);

	const float left = min.x + 14.0f * scale;
	const float right = max.x - 14.0f * scale;
	const float top = min.y + 14.0f * scale;
	const float bottom = max.y - 14.0f * scale;
	const float maxKm = std::max({ altitudeKm.y, cirrus.enabled ? cirrusKm : 0.0f,
							settings.cloudLayer.middle.enabled ? middleAltitude.y * .001f : 0.f, 4.0f }) *
	                    1.12f;
	const auto yFor = [&](float km) {
		const float t = std::clamp(std::log1p(std::max(km, 0.0f) * 2.0f) / std::log1p(maxKm * 2.0f), 0.0f, 1.0f);
		return bottom - t * (bottom - top);
	};
	const auto labelAt = [&](const char* a_label, float centerY, ImU32 a_color, bool a_chip = false) {
		const ImVec2 size = ImGui::CalcTextSize(a_label);
		const float y = std::clamp(centerY - size.y * 0.5f, top, bottom - size.y);
		const ImVec2 pos{ left + 8.0f * scale, y };
		if (a_chip) {
			const ImVec2 pad{ 6.0f * scale, 2.0f * scale };
			drawList->AddRectFilled({ pos.x - pad.x, pos.y - pad.y },
				{ pos.x + size.x + pad.x, pos.y + size.y + pad.y }, chipColor, 3.0f * scale);
		}
		drawList->AddText(pos, a_color, a_label);
	};

	const float baseY = yFor(altitudeKm.x);
	const float topY = yFor(altitudeKm.y);
	const auto* slab = settings.enableVolumetricClouds && texCloudCrossSection && cloudCrossSectionReady ?
	                       texCloudCrossSection->srv.get() :
	                       nullptr;
	const int bandStrips = 12;
	for (int i = 0; i < bandStrips; ++i) {
		const float t0 = static_cast<float>(i) / bandStrips;
		const float t1 = static_cast<float>(i + 1) / bandStrips;
		const float alpha = slab ? std::lerp(0.22f, 0.08f, (t0 + t1) * 0.5f) :
		                           std::lerp(0.36f, 0.15f, (t0 + t1) * 0.5f);
		const ImU32 color = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, alpha });
		drawList->AddRectFilled({ left, topY + (baseY - topY) * t0 }, { right, topY + (baseY - topY) * t1 + 1.0f }, color);
	}
	if (slab) {
		drawList->AddImage(reinterpret_cast<ImTextureID>(slab), { left, topY }, { right, baseY },
			{ 0, 0 }, { 1, 1 }, IM_COL32(255, 255, 255, 238));
	}
	drawList->AddRect({ left, topY }, { right, baseY }, bandEdge, 4.0f * scale, 0, 1.0f * scale);

	// A quiet axis on the left, with ticks where the data actually sits.
	drawList->AddLine({ left - 7.0f * scale, top }, { left - 7.0f * scale, bottom }, gridColor, 1.0f * scale);
	drawList->AddLine({ left - 10.0f * scale, baseY }, { left, baseY }, gridColor, 1.0f * scale);
	drawList->AddLine({ left - 10.0f * scale, topY }, { left, topY }, gridColor, 1.0f * scale);

	const std::string lowLabel = std::format("{}  {:.0f}-{:.0f} m", T(TKEY("cloud_profile_low"), "Low clouds"),
		altitudeKm.x * 1000.0f, altitudeKm.y * 1000.0f);
	labelAt(lowLabel.c_str(), (topY + baseY) * 0.5f, textColor, slab != nullptr);

	if (settings.cloudLayer.middle.enabled) {
		const float middleBottom = yFor(middleAltitude.x * .001f);
		const float middleTop = yFor(middleAltitude.y * .001f);
		drawList->AddRectFilled({ left, middleTop }, { right, middleBottom }, ImGui::GetColorU32({ accent.x, accent.y, accent.z, .18f }));
		drawList->AddRect({ left, middleTop }, { right, middleBottom }, bandEdge);
		const auto label = std::format("{}  {:.0f}-{:.0f} m", T(TKEY("cloud_profile_middle"), "Middle clouds (As / Ac)"), middleAltitude.x, middleAltitude.y);
		labelAt(label.c_str(), (middleTop + middleBottom) * .5f, textColor);
	}
	if (cirrus.enabled) {
		const float cirrusY = yFor(cirrusKm);
		drawList->AddLine({ left, cirrusY }, { right, cirrusY },
			ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.65f }), 1.5f * scale);
		drawList->AddLine({ left - 10.0f * scale, cirrusY }, { left, cirrusY }, gridColor, 1.0f * scale);
		const std::string cirrusLabel = std::format("{}  {:.0f} m", T(TKEY("cloud_profile_cirrus"), "Cirrus"), cirrusKm * 1000.0f);
		labelAt(cirrusLabel.c_str(), cirrusY - ImGui::GetTextLineHeight() * 0.75f, textColor);
	}

	labelAt(T(TKEY("cloud_profile_ground"), "Ground  0 m"), bottom - ImGui::GetTextLineHeight() * 0.5f, mutedColor);
	ImGui::Dummy({ width, height });
}

void PhysicalSky::SettingsWeatherEffects()
{
	if (!settings.enableVolumetricClouds)
		ImGui::TextWrapped("%s", T(TKEY("lightning_cloud_requirement"), "Lightning requires volumetric clouds. Enable them in Clouds to see the effect."));
	if (ImGui::CollapsingHeader(T(TKEY("lightning_section"), "Lightning"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("lightning_intensity"), "Lightning Intensity"), &settings.lightningIntensity, 0.f, 4.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_intensity_desc"), "Controls lightning, its illumination and thunder using Physical Sky weather settings, independently of vanilla weather. A nonzero value replaces vanilla flashes and thunder; zero restores them."));
		ImGui::DragFloat(T(TKEY("lightning_rate"), "Discharge Rate"), &settings.lightning.rate, 0.1f, 0.f, 600.f, "%.1f / min", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_rate_desc"), "Requested average discharge rate from Physical Sky weather settings. Discharges do not overlap, and preparing a new cloud source limits the actual frequency. Zero stops automatic discharges but keeps vanilla lightning suppressed while Lightning Intensity is nonzero."));
		ImGui::DragFloat2(T(TKEY("lightning_distance"), "Discharge Distance Range"), &settings.lightning.distanceRange.x, 0.05f, 0.05f, 50.f, "%.2f km", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_distance_desc"), "Minimum and maximum horizontal distance from the camera. A local storm uses its own footprint within this range."));
		ImGui::DragFloat(T(TKEY("lightning_radius"), "Luminous Cloud Radius"), &settings.lightning.radius, 10.f, 10.f, 5000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_radius_desc"), "Equivalent radius of the luminous cloud patch. A larger radius increases both its visible footprint and the area that illuminates the scene."));
		ImGui::DragFloat(T(TKEY("lightning_cloud_luminance"), "Peak Cloud Luminance"), &settings.lightning.cloudLuminance, 10.f, 0.f, 1.0e9f, "%.0f cd/m^2", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_cloud_luminance_tooltip"), "Peak luminance of the glowing cloud patch during a stroke. Together with Luminous Cloud Radius it sets how much the flash lights the scene."));
		ImGui::DragFloat(T(TKEY("lightning_channel_luminance"), "Peak Channel Luminance"), &settings.lightning.channelLuminance, 10000.f, 0.f, 1.0e9f, "%.0f cd/m^2", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_channel_luminance_tooltip"), "Peak luminance of the visible lightning bolt. Together with Channel Radius it sets the bolt's brightness and its share of the scene lighting."));
		Util::Text::WrappedSecondary("%s", T(TKEY("lightning_photometry_desc"), "Uses the same photometric scale as Solar Illuminance: 1 lux is 1 linear illuminance unit. Luminance and emitting area determine scene illuminance. Calibrated for Linear Lighting and PBR; exposure and lighting multipliers apply afterward. Lightning Intensity multiplies these peak values."));
		ImGui::DragFloat(T(TKEY("lightning_channel_radius"), "Channel Radius"), &settings.lightning.channelRadius, 0.01f, 0.001f, 5.f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_channel_radius_desc"), "Physical radius of the main luminous channel. Its projected area also determines its contribution to scene illumination."));
		ImGui::SliderInt(T(TKEY("lightning_stroke_count"), "Return Strokes"), &settings.lightning.strokeCount, 1, 1024, "%d", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_count_desc"), "Repeated flashes along one channel, not new lightning locations. A long discharge delays the next location even at a high discharge rate. Use New Lightning to interrupt the current discharge."));
		ImGui::DragFloat(T(TKEY("lightning_stroke_duration"), "Stroke Duration"), &settings.lightning.strokeDuration, 1.f, 1.f, 60000.f, "%.0f ms", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_duration_desc"), "Full optical pulse duration: a fast rise followed by a fading tail. Peak luminance stays fixed; the light received by each frame is integrated over its duration."));
		ImGui::DragFloat(T(TKEY("lightning_stroke_interval"), "Stroke Interval"), &settings.lightning.strokeInterval, 1.f, 1.f, 60000.f, "%.0f ms", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_interval_desc"), "Time between stroke starts, at least one stroke duration. Settings apply to the next discharge or replay."));
		ImGui::SliderFloat(T(TKEY("lightning_stroke_decay"), "Return Stroke Strength"), &settings.lightning.strokeDecay, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_decay_desc"), "Brightness retained by each successive stroke. One keeps every stroke at the configured peak."));
		ImGui::SliderFloat(T(TKEY("lightning_ground_chance"), "Ground Strike Chance"), &settings.lightning.groundChance, 0.f, 100.f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_ground_chance_desc"), "Attempts a ground strike against loaded terrain. If no surface is found, the discharge stays near the cloud base."));
		ImGui::SliderFloat(T(TKEY("lightning_base_chance"), "Cloud Base Discharge Chance"), &settings.lightning.cloudBaseChance, 0.f, 100.f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_base_chance_desc"), "Chance of a discharge from the cloud base. Together with Ground Strike Chance it cannot exceed 100%; the remainder is lightning embedded in the cloud."));
		ImGui::ColorEdit3(T(TKEY("lightning_color"), "Lightning Color"), &settings.lightning.color.x, ImGuiColorEditFlags_Float);
		Util::HoverTip(T(TKEY("lightning_color_tooltip"), "Tint of the bolt, the cloud glow and the light they cast."));
		settings.SanitizeLightning();
		ImGui::Text(T(TKEY("lightning_duration"), "Discharge Duration: %.2f s"), ((settings.lightning.strokeCount - 1) * settings.lightning.strokeInterval + settings.lightning.strokeDuration) * 0.001f);
		if (settings.enableVolumetricClouds && settings.lightningIntensity > 0.f && !ORGVolumetricClouds::On() &&
			(!csLightningQuery || !csLightningComposite || !csLightningCubeComposite))
			Util::Text::Error("%s", T(TKEY("lightning_unavailable"), "Lightning rendering is unavailable. Nonzero Lightning Intensity still suppresses vanilla flashes and thunder. See the log for details."));
		if (ImGui::Button(T(TKEY("lightning_trigger"), "New Lightning")))
			lightning.Trigger();
		Util::HoverTip(T(TKEY("lightning_trigger_desc"), "Creates a new source using the current distance, radius and event chances. Requires active Physical Sky lightning and a suitable cloud."));
		ImGui::SameLine();
		if (ImGui::Button(T(TKEY("lightning_replay"), "Replay Lightning")))
			lightning.Replay();
		Util::HoverTip(T(TKEY("lightning_replay_desc"), "Replays the last source and channel geometry with the current brightness and timing. Requires active Physical Sky lightning. If there is no previous source, it searches for one within the configured range."));
	}
}

void PhysicalSky::SettingsVolumetricClouds()
{
	DrawLowCloudSection();

	ImGui::SetNextItemOpen(settings.cloudLayer.middle.enabled, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("middle_clouds"), "Middle Clouds (As / Ac)"), ImGuiTreeNodeFlags_SpanAvailWidth))
		MidCloudMapManager::DrawSettings(settings.cloudLayer.middle, ndfTexManager);
	DrawCirrusSection();
	DrawCloudStormSection();
	if (ImGui::CollapsingHeader(T(TKEY("voxel_section"), "Voxel Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		voxelCloudManager.DrawSettings(settings.voxelClouds, GetCurrentWorldspaceEditorID(),
			{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M, (camera.z - cbData.zBottom) * Util::Units::GAME_UNIT_TO_M });
	}
	DrawCloudMotionSection();
	DrawCloudLightingSection();
	DrawCloudResourcesSection();
	DrawCloudQualitySection();
}

void PhysicalSky::DrawWeatherMapSection()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();

	if (ImGui::TreeNode(T(TKEY("cloud_weather_map"), "Weather Map"))) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_weather_map_desc"),
											   "Low-cloud coverage, cloud types and height distribution. Noise inputs are configured under Shared Noise & Textures."));
		DrawCloudWeatherPreview(false);
		if (!scene) {
			if (ImGui::TreeNode(T(TKEY("cloud_map_source"), "Map Source"))) {
				ndfManager.DrawNdfSource(settings.cloudMap, ndfTexManager);
				ImGui::TreePop();
			}
			Util::Text::Secondary("%s: %s", T(TKEY("cloud_source_label"), "Source"), NdfManager::GetSettingsTypeName(settings.cloudMap));
		}

		ndfManager.DrawNdfShape(settings.cloudMap.procedural.parameters);

		if (ImGui::TreeNode(T(TKEY("ndf_overlay_section"), "Generator Overlay"))) {
			ndfManager.DrawNdfOverlay(settings.cloudMap, ndfTexManager);
			ImGui::TreePop();
		}

		ImGui::TreePop();
	}
}

void PhysicalSky::DrawCloudWeatherPreview(bool middle, bool standalone)
{
	const size_t layer = middle ? 1 : 0;
	ImGui::PushID(middle ? "MiddleWeatherPreview" : "LowWeatherPreview");
	if (!standalone) {
		const float available = ImGui::GetContentRegionAvail().x;
		ImGui::Checkbox(T(TKEY("cloud_preview_show"), "Show live preview"), &showCloudWeatherPreview[layer]);
		auto* editor = EditorWindow::GetSingleton();
		if (editor->open) {
			const auto* label = T(TKEY("cloud_preview_open_window"), "Open in Editor window");
			const auto& style = ImGui::GetStyle();
			if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.f <= available)
				ImGui::SameLine();
			if (Util::Button(label)) {
				editor->showCloudWeatherMaps = true;
				editor->cloudWeatherPreviewTab = static_cast<int>(layer);
			}
		}
	}
	if (standalone || showCloudWeatherPreview[layer]) {
		const auto& live = globals::features::physicalSky;
		if (!loaded || !live.cbData.enabled || !live.settings.enableVolumetricClouds || (middle && !live.settings.cloudLayer.middle.enabled)) {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_inactive"), "Enable this cloud layer in the active scene to generate its live weather map."));
		} else {
			const char* channels[] = {
				T(TKEY("ndf_preview_coverage"), "Coverage"),
				T(TKEY("cloud_preview_type"), "Cloud type"),
				T(TKEY("ndf_preview_bottom_height"), "Bottom height"),
				T(TKEY("ndf_preview_top_height"), "Top height")
			};
			auto& channel = cloudWeatherPreviewChannel[layer];
			ImGui::Combo(T(TKEY("cloud_preview_channel"), "Display"), &channel, channels, IM_ARRAYSIZE(channels));
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_live_hint"), "Live map of the active scene, including weather transitions. It shows the weather field before cloud detail and density scaling."));
			if (channel == 0)
				Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_coverage_legend"), "Black: clear; white: full coverage"));
			else if (channel == 1)
				Util::Text::WrappedSecondary("%s", middle ? T(TKEY("cloud_preview_middle_type_legend"), "Black: altostratus (As); white: altocumulus (Ac)") : T(TKEY("cloud_preview_low_type_legend"), "Black to white: increasing cloud type at the top"));
			else
				Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_height_legend"), "Black: layer base; white: top of the layer's height range"));
			const auto maps = ndfManager.GetNdf(live.settings.cloudMap, ndfTexManager);
			const auto* id = standalone ? (middle ? "middleWeatherWindow" : "lowWeatherWindow") : (middle ? "middleWeatherInline" : "lowWeatherInline");
			ID3D11ShaderResourceView* source = middle ? midCloudMapManager.Weather() : channel >= 2 ? maps.height :
			                                                                                          maps.modeling;
			const uint32_t component = middle ? std::array{ 1u, 4u, 2u, 3u }[channel] : std::array{ 1u, 2u, 1u, 2u }[channel];
			const float width = std::max(1.f, std::min(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * (standalone ? 32.f : 20.f)));
			texturePreview.DrawMap(source, id, component, middle && channel != 0, width);
		}
	}
	ImGui::PopID();
}

void PhysicalSky::DrawCloudResourcesSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	if (ImGui::CollapsingHeader(T(TKEY("cloud_resources"), "Shared Noise & Textures"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_resources_desc"),
											   "Global inputs shared by the cloud layers. Weather noise supplies coverage and type; shape noise adds detail to low and middle clouds."));
		if (ImGui::TreeNode(T(TKEY("cloud_weather_noise"), "Weather Noise"))) {
			ndfManager.DrawNdfNoise(settings.cloudMap, ndfTexManager);
			ImGui::TreePop();
		}
		if (ImGui::TreeNode(T(TKEY("cloud_shape_noise"), "Shape Noise"))) {
			cloudNoiseGenerator.DrawSettings(settings.cloudNoise);
			ImGui::Checkbox(T(TKEY("ndf_use_voxel_noise"), "Use NVDF Noise for NDF Clouds"), &settings.cloudNoise.useVoxelNoise);
			ImGui::TreePop();
		}
		if (ImGui::TreeNode(T(TKEY("ndf_texture_inputs"), "Texture inputs"))) {
			ndfTexManager.DrawUI();
			ImGui::TreePop();
		}
		if (Util::Button(T(TKEY("reload_cloud_textures"), "Reload Cloud Textures"), { -FLT_MIN, 0 })) {
			ndfTexManager.Reload();
			localNdfManager.RefreshAssets();
			LoadCloudTextures();
		}
		ImGui::Text("%s: %s", T(TKEY("cloud_shape_source"), "Shape source"),
			(settings.cloudNoise.procedural || !importedShapeNoiseSrv) ? T(TKEY("cloud_source_generated"), "Generated") : T(TKEY("cloud_source_dds"), "DDS"));
		ImGui::Text("%s: %s", T(TKEY("cloud_profile_source"), "Profile source"), T(TKEY("cloud_source_dds"), "DDS"));
		ImGui::Text("%s: %s", T(TKEY("cloud_adjustment_source"), "Adjustment source"), settings.cloudNoise.procedural ? T(TKEY("cloud_source_generated"), "Generated") : T(TKEY("cloud_source_dds"), "DDS"));
		if (baseShapeNoiseSrv && cloudProfileLutSrv && cloudAdjustmentLutSrv)
			ImGui::TextColored(Util::Colors::GetSuccess(), "%s", T(TKEY("cloud_textures_loaded"), "Cloud Textures: Loaded"));
		else if (!cloudProfileLutSrv || !importedAdjustmentLutSrv)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_luts_missing"), "Cloud Textures: Required Nubis LUTs missing or invalid"));
		else
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_textures_preparing"), "Cloud Textures: Preparing"));
	}
}

void PhysicalSky::DrawLowCloudSection()
{
	auto& low = settings.cloudLayer.low;

	ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("composition"), "Low Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_low_desc"),
											   "The main deck: altitude and scale, silhouette shaping, and opacity."));

		ImGui::SeparatorText(T(TKEY("cloud_density_group"), "Density"));
		ImGui::SliderFloat(T(TKEY("cloud_density_scale"), "Extinction Scale"), &low.densityScale, 0.f, 1.f, "%.3f 1/m");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_density_scale_desc"), "Extinction per meter equals this scale times the reconstructed cloud density. It controls view opacity, sunlight attenuation and cloud shadows. At density 0.1 and scale 0.75, a 40 m path transmits about 5% of light."));

		ImGui::SeparatorText(T(TKEY("cloud_altitude_group"), "Altitude & Scale"));
		ImGui::DragFloat(T(TKEY("ndf_altitude_offset"), "NDF Base Altitude"), &low.ndfAltitudeOffset, 1.f, 0.f, 20000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("ndf_altitude_offset_tooltip"), "Altitude of weather-map height 0 above the worldspace ground level. Raises or lowers the whole low-cloud deck."));
		ImGui::DragFloat(T(TKEY("ndf_altitude_scale"), "NDF Height Span"), &low.ndfAltitudeScale, 1.f, 1.f, 20000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ndf_altitude_encoding"), "Altitude = base altitude + NDF height * height span. Applies to both generated and imported maps."));
		ImGui::SliderFloat2(T(TKEY("ndf_scale"), "NDF Scale"), &low.ndfScale.x, 1.f, 50.f, "%.2f km");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ndf_scale_desc"), "Horizontal size of the weather map. Larger values stretch cloud masses across more of the sky."));
		if (ImGui::SliderFloat(T(TKEY("cloud_curvature_radius"), "Cloud Curvature Radius"), &low.curvatureRadius, 25.f, 10000.f, "%.2f km", ImGuiSliderFlags_Logarithmic))
			volMainHistoryValid = false;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_curvature_radius_desc"), "Controls how far clouds bend below the horizon. Smaller radii curve them more; NDF thickness is unaffected."));

		DrawWeatherMapSection();

		ImGui::SeparatorText(T(TKEY("cloud_shape_group"), "Shape"));
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_weather_shape_desc"), "These weather controls shape both global and local NDF clouds. A local map changes coverage, types and heights; it does not carry a separate density or softness preset."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_spread_scale"), "Bottom Spread"), &low.bottomSpreadScale, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_spread_scale_tooltip"), "Widens cloud bases by boosting thin coverage near the bottom of each cloud. 0 keeps the bases as narrow as the coverage alone gives."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_spread_height"), "Bottom Spread Height"), &low.bottomSpreadHeight, 0.001f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_spread_height_tooltip"), "Fraction of the cloud's height over which Bottom Spread fades out. Small values widen only the very base."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_softness"), "Bottom Softness"), &low.bottomSoftness, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_softness_tooltip"), "How gradually density builds up from the cloud base. Higher values give hazier bases; lower values give firmer, flatter ones."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_softness_height"), "Bottom Softness Height"), &low.bottomSoftnessHeight, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_softness_height_tooltip"), "How far up the cloud the soft base reaches. At 1 the density ramp spans the whole cloud height; small values confine it to the bottom."));
		ImGui::SliderFloat(T(TKEY("cloud_top_expansion"), "Top Expansion"), &low.topExpansionScale, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_top_expansion_tooltip"), "Blends cloud tops toward the expanded profile of the vertical adjustment texture, giving fuller, rounder tops. 0 uses the plain cloud-type profile."));
		if (ImGui::TreeNode(T(TKEY("cloud_local_section"), "Local Cloud"))) {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_local_desc"),
												   "A single authored cloud map placed in the world for hero shapes; it replaces the weather map inside its rectangle."));
			const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
			localNdfManager.DrawSettings(settings.cloudMap, GetCurrentWorldspaceEditorID(),
				{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M });
			ImGui::TreePop();
		}
	}
}

void PhysicalSky::DrawCirrusSection()
{
	auto& cirrus = settings.cloudLayer.cirrus;

	ImGui::SetNextItemOpen(cirrus.enabled, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cirrus"), "Cirrus"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_cirrus_desc"),
											   "The high ice-cloud veil. It is a separate layer with its own weather map and lighting."));
		CirrusMapManager::DrawSettings(cirrus, settings.cloudLayer.lighting, ndfTexManager);
	}
}

void PhysicalSky::DrawCloudMotionSection()
{
	auto& wind = settings.cloudLayer.wind;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_motion"), "Cloud Motion"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_motion_desc"),
											   "How the weather pattern travels and evolves: X/Y velocity for direction and speed, development and disturbance for shape change."));

		const auto windVelocityTip = [] {
			Util::HoverTip(T(TKEY("cloud_wind_velocity_desc"), "Horizontal velocity in world X/Y axes. Scene transitions blend the components, including across direction changes. The resulting travel speed is capped at 80 m/s."));
		};
		ImGui::SliderFloat2(T(TKEY("cloud_low_wind_velocity"), "Low Cloud Velocity (X/Y)"), &wind.lowVelocity.x, -80.f, 80.f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
		windVelocityTip();
		ImGui::SliderFloat2(T(TKEY("cloud_high_wind_velocity"), "Middle / Cirrus Velocity (X/Y)"), &wind.highVelocity.x, -80.f, 80.f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
		windVelocityTip();
		ImGui::SliderFloat(T(TKEY("cloud_development"), "Development Speed"), &wind.development, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_development_desc"), "Controls internal low-cloud evolution. Zero freezes development while wind continues to carry the clouds."));
		ImGui::SliderFloat(T(TKEY("cloud_disturbance"), "Disturbance Strength"), &wind.disturbance, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_disturbance_desc"), "Controls local low-cloud deformation. High and low wind differences also produce a gradual cloud lean."));

		const auto speed = [](const float2& velocity) {
			return std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y);
		};
		Util::Text::Secondary("%s  %.1f m/s     %s  %.1f m/s",
			T(TKEY("cloud_motion_low_speed"), "Low deck"), speed(wind.lowVelocity),
			T(TKEY("cloud_motion_high_speed"), "Middle / Cirrus"), speed(wind.highVelocity));
	}
}

void PhysicalSky::DrawCloudLightingSection()
{
	auto& lighting = settings.cloudLayer.lighting;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_lighting"), "Cloud Lighting"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_lighting_method"), "Low clouds combine single scattering, energy-normalized local multiple scattering and ambient illumination. Albedo controls absorption and droplet size controls angular scattering. Cirrus uses a thin-layer approximation."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_intensity"), "Intensity & Transmission"));
		ImGui::SliderFloat(T(TKEY("cloud_brightness"), "Cloud Brightness"), &lighting.brightness, 0.f, 4.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_brightness_tooltip"), "Artistic multiplier on all light the clouds scatter: sunlight, multiple scattering and ambient. 1 keeps the physically based result; opacity is unchanged."));
		ImGui::SliderFloat(T(TKEY("cloud_sun_extinction"), "Directional Extinction Scale"), &lighting.sunExtinction, 0.f, 4.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_sun_extinction_desc"), "Scales directional-light attenuation for single and multiple scattering, and cloud shadows. A value of one uses the medium extinction. Ambient transport uses the unscaled medium optical depth."));
		ImGui::SliderFloat(T(TKEY("cloud_view_extinction"), "Low Cloud View Extinction Scale"), &lighting.viewExtinction, 0.f, 4.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_view_extinction_desc"), "Scales low-cloud opacity along the viewing ray and the corresponding scattering integral. A value of one uses the medium extinction. Light-path attenuation and cirrus are independent of this control."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_scattering"), "Scattering"));
		ImGui::SliderFloat(T(TKEY("cloud_droplet_diameter"), "Mean Water Droplet Diameter"), &lighting.dropletDiameter, 5.f, 50.f, "%.1f um", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_droplet_diameter_desc"), "Mean water-droplet diameter in micrometers for the normalized HG-Draine Mie approximation. Larger droplets concentrate the forward peak into a narrower angle. The fitted range is 5 to 50 micrometers. The phase determines direct angular scattering and the multiple-scattering transport coefficient."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_strength"), "Multiple Scattering Strength"), &lighting.msStrength, 0.f, 2.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_strength_desc"), "Scales local multiple scattering. One uses the finite-cloud energy calibration. Zero shows single scattering and ambient illumination."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_boundary_width"), "Multiple Scattering Boundary Width"), &lighting.msBoundaryWidth, 1.f, 200.f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_boundary_width_desc"), "Width of the local cloud boundary profile in meters, limited to one quarter of the cloud thickness. Controls density-dependent energy retention and dark edges. Energy calibration accounts for absorption and escape."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_albedo"), "Low Cloud Single Scattering Albedo"), &lighting.msAlbedo, 0.f, 0.9999f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_albedo_desc"), "Fraction of extinction caused by scattering rather than absorption. Applies to low-cloud single scattering, multiple scattering and ambient illumination. Values near one describe weakly absorbing water droplets."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_ambient"), "Sky & Ground Light"));
		ImGui::SliderFloat(T(TKEY("cloud_ambient_strength"), "Ambient Response Strength"), &lighting.ambientStrength, 0.f, 8.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_shared_ambient_desc"), "Sky and ground radiance propagate through a directional cloud volume. Scattering follows droplet size and albedo; cloud density controls occlusion. Ground radiance comes from the reflection cubemap bottom face, with atmospheric transport and a directional ambient fallback. Strength 1 uses the medium response. The light field updates progressively. Cirrus uses its thin-layer response."));

		if (ImGui::TreeNode(T(TKEY("cloud_source_details"), "Low Cloud Source Integration"))) {
			const auto scatterDensityTip = [] {
				Util::HoverTip(T(TKEY("cloud_source_desc"), "Below the threshold, the directional-light scattering step is scaled by (medium extinction / threshold) raised to Power, an artistic suppression of thin edges. View opacity, ambient and diffuse lighting use the full step. The threshold is measured before View Extinction Scale."));
			};
			ImGui::SliderFloat(T(TKEY("cloud_scatter_density_threshold"), "Scattering Density Threshold"), &lighting.scatterDensityThreshold, 0.001f, 1.f, "%.3f 1/m");
			scatterDensityTip();
			ImGui::SliderFloat(T(TKEY("cloud_scatter_density_power"), "Scattering Density Power"), &lighting.scatterDensityPower, 0.01f, 4.f, "%.3f");
			scatterDensityTip();
			ImGui::TreePop();
		}

		if (!SceneWidgetInterceptor::IsArmed()) {
			ImGui::Spacing();
			if (Util::Button(T(TKEY("cloud_lighting_reset"), "Reset Cloud Lighting"), { -FLT_MIN, 0 })) {
				lighting = {};
				volMainHistoryValid = false;
			}
		}
	}
}

void PhysicalSky::DrawCloudQualitySection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_quality"), "Quality & Performance"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_quality_desc"),
											   "Global rendering cost. A shorter ray or shadow range and a larger march step cost less; smaller steps keep more detail at a higher cost."));
		// The section returns early while a Scene Manager replica borrows this panel, since presets write several settings at once.
		if (ImGui::BeginTable("CloudQualityPresets", 3)) {
			const auto drawPresetButton = [this](const char* label, const CloudQualityPreset& preset) {
				ImGui::TableNextColumn();
				if (Util::Button(label, { -1, 0 })) {
					settings.rayMarchRange = preset.rayMarchRange;
					settings.shadowVolumeRange = preset.shadowVolumeRange;
					settings.marchStepScale = preset.marchStepScale;
					settings.cloudBlurRadius = preset.cloudBlurRadius;
					settings.cloudAmbientSHOnly = preset.cloudAmbientSHOnly;
					settings.cloudHalfResTrace = preset.cloudHalfResTrace;
					settings.cloudFastReconstruction = preset.cloudFastReconstruction;
					settings.cloudCascadeShadows = preset.cloudCascadeShadows;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text(T(TKEY("cloud_quality_preset_tooltip"), "Ray March Range: %.1f km\nShadow Volume Range: %.1f km\nCloud March Step Scale: %.2f\nCloud Blur Radius: %d px"),
						preset.rayMarchRange, preset.shadowVolumeRange, preset.marchStepScale, preset.cloudBlurRadius);
			};
			drawPresetButton(T(TKEY("cloud_quality_low"), "Low"), kCloudQualityLow);
			drawPresetButton(T(TKEY("cloud_quality_medium"), "Medium"), kCloudQualityMedium);
			drawPresetButton(T(TKEY("cloud_quality_high"), "High"), kCloudQualityHigh);
			ImGui::EndTable();
		}

		ImGui::Checkbox(T(TKEY("cloud_ambient_sh_only"), "Approximate Ambient Occlusion"), &settings.cloudAmbientSHOnly);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ambient_sh_only_desc"), "Use sky spherical harmonics and a local density estimate for ambient shading. Large clouds lose some interior shadowing and light bounce."));
		ImGui::Checkbox(T(TKEY("cloud_half_res_trace"), "Half-Resolution Cloud Trace"), &settings.cloudHalfResTrace);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_half_res_trace_desc"), "Trace one ray per 8x8 pixel block each frame. Thin cloud edges and silhouettes resolve less precisely."));
		ImGui::Checkbox(T(TKEY("cloud_fast_reconstruction"), "Fast Cloud Reconstruction"), &settings.cloudFastReconstruction);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_fast_reconstruction_desc"), "Simplify temporal reconstruction and use a four-sample filter at a 2 px blur radius. Moving cloud edges may trail or soften."));
		ImGui::Checkbox(T(TKEY("cloud_cascade_shadows"), "Scene Shadows on Clouds"), &settings.cloudCascadeShadows);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_cascade_shadows_desc"), "Sample the directional shadow map so nearby objects shadow low clouds. Terrain shadows still apply when off."));

		ImGui::SliderFloat(T(TKEY("ray_march_range"), "Ray March Range"), &settings.rayMarchRange, 1.f, 64.f, "%.1f km");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ray_march_range_desc"), "Maximum low-cloud distance from the camera, including clear space before and between clouds."));
		ImGui::SliderFloat(T(TKEY("shadow_volume_range"), "Shadow Volume Range"), &settings.shadowVolumeRange, 1.f, 16.f, "%.1f km");
		Util::HoverTip(T(TKEY("shadow_volume_range_tooltip"), "Horizontal reach of the cloud shadow volume around the camera. Its resolution is fixed, so a larger range shadows farther clouds and ground with less detail."));
		ImGui::SliderFloat(T(TKEY("cloud_march_step_scale"), "Cloud March Step Scale"), &settings.marchStepScale, 0.125f, 2.f, "%.3f", ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_march_step_scale_desc"), "Step length multiplier. Larger steps cost less and lose thin detail; smaller steps cost more and resolve thin detail."));
		ImGui::SliderInt(T(TKEY("cloud_blur_radius"), "Cloud Blur Radius"), &settings.cloudBlurRadius, 0, 2, "%d px", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_blur_radius_desc"), "Final blur radius in internal rendering pixels, adjusted by cloud distance. 0 skips the blur pass; 2 gives the widest blur."));
	}
}

void PhysicalSky::DrawVanillaCloudSection()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();

	ImGui::SetNextItemOpen(!settings.enableVolumetricClouds, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_vanilla"), "Vanilla Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_vanilla_desc"),
											   "The original cloud geometry. Its relighting keeps the vanilla silhouette while Physical Sky supplies the light."));
		ImGui::Checkbox(T(TKEY("enable_vanilla_clouds"), "Enable Vanilla Clouds"), &settings.enableVanillaClouds);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("enable_vanilla_clouds_tooltip"), "Enable vanilla cloud geometry rendering with Physical Sky relighting."));

		if (!scene) {
			ImGui::BeginDisabled(!settings.enableVanillaClouds);
			ImGui::SliderFloat(T(TKEY("vanilla_mix"), "Vanilla Mix"), &settings.cloudOriginalMix, 0.f, 2.f, "%.2f");
			Util::HoverTip(T(TKEY("cloud_vanilla_mix_tooltip"), "How much of the vanilla cloud texture's own color is kept underneath the relighting."));
			ImGui::SliderFloat(T(TKEY("relight_mix"), "Relight Mix"), &settings.cloudRelightMix, 0.f, 2.f, "%.2f");
			Util::HoverTip(T(TKEY("cloud_relight_mix_tooltip"), "Strength of the Physical Sky sunlight, silver lining and sky ambient added to vanilla clouds."));
			ImGui::SliderFloat(T(TKEY("silver_lining_accent"), "Silver Lining Accent"), &settings.silverLiningMix, 0.f, 1.f, "%.2f");
			Util::HoverTip(T(TKEY("silver_lining_accent_tooltip"), "Strength of the bright forward-scattered rim on thin cloud edges when a cloud is backlit by the sun or a moon."));
			ImGui::SliderFloat(T(TKEY("silver_lining_spread"), "Silver Lining Spread"), &settings.silverLiningSpread, -0.99f, 0.99f, "%.2f");
			Util::HoverTip(T(TKEY("silver_lining_spread_tooltip"), "Which parts of the cloud get the silver lining. Positive values extend it into thicker cloud; negative values keep it to the thinnest edges."));
			ImGui::EndDisabled();
		} else {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_vanilla_scene_scope"),
												   "Relighting mixes are global. Interior and location pages can switch vanilla clouds; weather and time-of-day pages blend cloud density instead."));
		}
	}
}

void PhysicalSky::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	InfoBox(T(TKEY("beep_boop"), "Beep Boop."));
	ImGui::Checkbox(T(TKEY("skip_cloud_shape_noise"), "Skip Cloud Shape and Detail Noise"), &settings.cloudNoise.skipShapeNoise);

	if (ImGui::Button(T(TKEY("recompile_shaders"), "Recompile Shaders")))
		ClearShaderCache();

	ImGui::SeparatorText(T(TKEY("values"), "Values"));
	{
		ImGui::InputFloat3(T(TKEY("sun_direction"), "Sun Direction"), &cbData.sunDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		ImGui::InputFloat3(T(TKEY("masser_direction"), "Masser Direction"), &cbData.masserDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		ImGui::InputFloat3(T(TKEY("secunda_direction"), "Secunda Direction"), &cbData.secundaDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		const std::array moonNames{ T(TKEY("masser"), "Masser"), T(TKEY("secunda"), "Secunda") };
		for (size_t moon = 0; moon < moonPhotometry.size(); ++moon)
			ImGui::Text(T(TKEY("moon_photometry"), "%s: phase %.3f, full-moon texture luminance %.4f"), moonNames[moon], moonPhotometry[moon].phase, GetWorkingLuminance(moonPhotometry[moon].fullMean));
	}

	ImGui::SeparatorText(T(TKEY("textures"), "Textures"));
	{
		static float debugScale = 0.2f;
		ImGui::SliderFloat(T(TKEY("view_scale"), "View Scale"), &debugScale, 0.1f, 1.f);

		static const char* cubeFaces[] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };
		if (ImGui::SliderInt(T(TKEY("cubemap_face"), "Cubemap Face"), &debugCubeFace, 0, 5, cubeFaces[debugCubeFace]))
			debugCubeFaceSrvs.clear();

		if (ImGui::TreeNode(T(TKEY("sky"), "Sky"))) {
			BUFFER_VIEWER_NODE(texTrLut, debugScale);
			BUFFER_VIEWER_NODE(texMsLut, debugScale);
			BUFFER_VIEWER_NODE(texSvLut, debugScale);
			BUFFER_VIEWER_NODE(texSkyTail, debugScale);
			BUFFER_VIEWER_NODE(texApShadow, debugScale);
			DrawDebugVolume(texApLut ? texApLut->srv.get() : nullptr, "texApLut", debugApSlice, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_shape"), "Cloud Shape"))) {
			ndfManager.DrawPreview();
			localNdfManager.DrawDebug(ndfTexManager, debugScale);
			const auto ndf = ndfManager.GetNdf(settings.cloudMap, ndfTexManager);
			DrawDebugCloudTexture(ndf.height, "ndfHeight", T(TKEY("debug_ndf_height"), "NDF height / shaping start"), debugScale);
			DrawDebugCloudTexture(ndf.modeling, "ndfModeling", T(TKEY("debug_ndf_modeling"), "NDF coverage / types"), debugScale);
			if (ImGui::TreeNode(T(TKEY("debug_weather_noise"), "Shared weather noise inputs"))) {
				const char* labels[] = {
					T(TKEY("debug_weather_noise_0"), "Noise input 0"),
					T(TKEY("debug_weather_noise_1"), "Noise input 1"),
					T(TKEY("debug_weather_noise_2"), "Noise input 2"),
					T(TKEY("debug_weather_noise_3"), "Noise input 3")
				};
				for (uint32_t i = 0; i < 4; ++i) {
					const auto id = std::format("weatherNoise{}", i);
					DrawDebugCloudTexture(ndfManager.GetNoiseInputs()[i], id.c_str(), labels[i], debugScale, true);
				}
				ImGui::TreePop();
			}
			DrawDebugCloudTexture(baseShapeNoiseSrv.get(), "activeShape", T(TKEY("debug_active_shape"), "Active cloud shape noise"), debugScale);
			DrawDebugCloudTexture(cloudProfileLutSrv.get(), "activeProfile", T(TKEY("debug_active_profile"), "Active vertical profile LUT"), debugScale);
			DrawDebugCloudTexture(cloudAdjustmentLutSrv.get(), "activeAdjustment", T(TKEY("debug_active_adjustment"), "Active top expansion / warp LUT"), debugScale);
			const auto cirrus = cirrusMapManager.GetTextures();
			DrawDebugCloudTexture(midCloudMapManager.Weather(), "middleWeather", T(TKEY("debug_middle_weather"), "Middle cloud density / weighted bottom / weighted top"), debugScale);
			DrawDebugCloudTexture(cirrus.weather, "cirrusWeather", T(TKEY("debug_cirrus_weather"), "Active cirrus coverage / type"), debugScale);
			DrawDebugCloudTexture(cirrus.patterns, "cirrusPatterns", T(TKEY("debug_cirrus_patterns"), "Active cirrus patterns"), debugScale);
			for (const auto& endpoint : settings.cloudLayer.cirrus.weather.states) {
				try {
					const auto state = endpoint.at("value").get<CirrusWeatherState>();
					if (!state.localMap.empty()) {
						const auto id = std::format("cirrusLocal{}", state.localMap);
						DrawDebugCloudTexture(ndfTexManager.Query(state.localMap), id.c_str(), T(TKEY("debug_cirrus_local"), "Cirrus local coverage / type / mask"), debugScale);
					}
				} catch (const nlohmann::json::exception&) {
				}
			}
			if (ImGui::TreeNode(T(TKEY("debug_noise_sources"), "Generated and source textures"))) {
				DrawDebugCloudTexture(cloudNoiseGenerator.Shape(), "generatedShape", T(TKEY("debug_generated_shape"), "Generated cloud shape noise"), debugScale);
				DrawDebugCloudTexture(cloudNoiseGenerator.Adjustment(), "generatedAdjustment", T(TKEY("debug_generated_adjustment"), "Generated top expansion / warp LUT"), debugScale);
				DrawDebugCloudTexture(importedShapeNoiseSrv.get(), "importedShape", T(TKEY("debug_imported_shape"), "Cloud shape DDS input"), debugScale);
				DrawDebugCloudTexture(importedAdjustmentLutSrv.get(), "sourceAdjustment", T(TKEY("debug_source_adjustment"), "Adjustment DDS input"), debugScale);
				ImGui::TreePop();
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_trace"), "Cloud Trace"))) {
			BUFFER_VIEWER_NODE(texVolLowTr, debugScale);
			BUFFER_VIEWER_NODE(texVolLowLum, debugScale);
			BUFFER_VIEWER_NODE(texVolLowAux, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_reproject"), "Cloud Reproject"))) {
			BUFFER_VIEWER_NODE(texVolTr, debugScale);
			BUFFER_VIEWER_NODE(texVolLum, debugScale);
			BUFFER_VIEWER_NODE(texVolAux, debugScale);
			BUFFER_VIEWER_NODE(texVolFilteredTr, debugScale);
			BUFFER_VIEWER_NODE(texVolFilteredLum, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_history"), "Cloud History"))) {
			BUFFER_VIEWER_NODE(texVolHistoryTr, debugScale);
			BUFFER_VIEWER_NODE(texVolHistoryLum, debugScale);
			BUFFER_VIEWER_NODE(texVolHistoryAux, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_cubemap"), "Cloud Cubemap"))) {
			DrawDebugCube(texVolCubeTraceTr.get(), "texVolCubeTraceTr", debugScale);
			DrawDebugCube(texVolCubeTraceLum.get(), "texVolCubeTraceLum", debugScale);
			DrawDebugCube(texVolCubeTraceAux.get(), "texVolCubeTraceAux", debugScale);
			DrawDebugCube(texVolCubeTr.get(), "texVolCubeTr", debugScale);
			DrawDebugCube(texVolCubeLum.get(), "texVolCubeLum", debugScale);
			DrawDebugCube(texVolCubeAux.get(), "texVolCubeAux", debugScale);
			DrawDebugCube(texVolCubeHistoryTr.get(), "texVolCubeHistoryTr", debugScale);
			DrawDebugCube(texVolCubeHistoryLum.get(), "texVolCubeHistoryLum", debugScale);
			DrawDebugCube(texVolCubeHistoryAux.get(), "texVolCubeHistoryAux", debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_lighting"), "Cloud Lighting"))) {
			BUFFER_VIEWER_NODE(texVolCloudAmbientSH, 4.f);
			BUFFER_VIEWER_NODE(texCloudAmbientLighting, 1.f);
			DrawDebugCloudTexture(texShadowVolume ? texShadowVolume->srv.get() : nullptr, "cloud_shadow_transport", T(TKEY("cloud_shadow_transport"), "Cloud Shadow Transport"), debugScale);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", T(TKEY("cloud_shadow_transport_desc"), "Red stores sunlight transmittance; green stores optical depth for multiple scattering. Select a channel and display range to inspect thick cloud paths."));
			DrawDebugCloudTexture(texShadowVolumeRaw ? texShadowVolumeRaw->srv.get() : nullptr, "cloud_shadow_integration", T(TKEY("cloud_shadow_integration"), "Cloud Shadow Integration"), debugScale);
			ImGui::TreePop();
		}
	}
}

#undef I18N_KEY_PREFIX

void PhysicalSky::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, sampTr.put()));

		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, sampSv.put()));

		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, sampNoise.put()));
	}

	logger::debug("Creating textures...");
	{
		D3D11_TEXTURE2D_DESC tex2dDesc{
			.Width = kTrLutW,
			.Height = kTrLutH,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = tex2dDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = tex2dDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		// Graph twins in graph mode (ORGPhysicalSky), else D3D11 textures.
		using Lut = ORGPhysicalSky::Lut;
		const auto makeLut2D = [&](eastl::unique_ptr<Texture2D>& a_texture, Lut a_lut) {
			if (auto* twin = ORGPhysicalSky::MakeLut2D(a_lut, tex2dDesc)) {
				a_texture.reset(twin);
				return;
			}
			a_texture = eastl::make_unique<Texture2D>(tex2dDesc);
			a_texture->CreateSRV(srvDesc);
			a_texture->CreateUAV(uavDesc);
		};
		makeLut2D(texTrLut, Lut::Transmittance);

		tex2dDesc.Width = kMsLutW;
		tex2dDesc.Height = kMsLutH;

		makeLut2D(texMsLut, Lut::Multiscatter);

		tex2dDesc.Width = kSvLutW;
		tex2dDesc.Height = kSvLutH;

		makeLut2D(texSvLut, Lut::SkyView);
		if (auto* twin = ORGPhysicalSky::MakeSkyTail(tex2dDesc)) {
			texSkyTail.reset(twin);
		} else {
			texSkyTail = eastl::make_unique<Texture2D>(tex2dDesc, "PhysicalSky::SkyTail");
			texSkyTail->CreateSRV(srvDesc);
			texSkyTail->CreateUAV(uavDesc);
		}

		D3D11_TEXTURE3D_DESC tex3dDesc{
			.Width = kApLutW,
			.Height = kApLutH,
			.Depth = kApLutD,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		srvDesc.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 };
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		uavDesc.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = kApLutD };

		if (auto* twin = ORGPhysicalSky::MakeLut3D(Lut::AerialPerspective, tex3dDesc)) {
			texApLut.reset(twin);
		} else {
			texApLut = eastl::make_unique<Texture3D>(tex3dDesc);
			texApLut->CreateSRV(srvDesc);
			texApLut->CreateUAV(uavDesc);
		}
	}
	{
		D3D11_TEXTURE2D_DESC texDesc;
		auto mainTex = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		mainTex.texture->GetDesc(&texDesc);
		texDesc.Format = DXGI_FORMAT_R8_UNORM;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		texDesc.MipLevels = 1;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = texDesc.MipLevels }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		// A graph twin in graph mode (ORGPhysicalSky), else a D3D11 texture.
		if (auto* twin = ORGPhysicalSky::MakeApShadow(texDesc)) {
			texApShadow.reset(twin);
		} else {
			texApShadow = eastl::make_unique<Texture2D>(texDesc, "PhysicalSky::ApShadow");
			texApShadow->CreateSRV(srvDesc);
			texApShadow->CreateUAV(uavDesc);
		}
	}

	{
		const D3D11_TEXTURE2D_DESC desc{
			.Width = kDiskPhaseLutSize,
			.Height = 3,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
		};
		if (auto* twin = ORGPhysicalSky::MakeLut2D(ORGPhysicalSky::Lut::DiskPhase, desc)) {
			texDiskPhaseLut.reset(twin);
		} else {
			texDiskPhaseLut = eastl::make_unique<Texture2D>(desc, "PhysicalSky::DiskPhaseLut");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
			srv.Texture2D.MipLevels = 1;
			texDiskPhaseLut->CreateSRV(srv);
			const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ .Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };
			texDiskPhaseLut->CreateUAV(uav);
		}
		diskPhaseCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<std::array<float, 12>>(), "PhysicalSky::DiskPhaseConstants");
		diskPhaseValid = false;
	}
	// Volumetric cloud resources
	SetupVolumetricResources();

	UpdateShaders();
	ORGPhysicalSky::Get().Setup(*this);
	// The cloud map generators on the render graph, after the managers made their twins.
	ORGCloudMaps::Get().Setup(*this);
	// The cloud renderer reads the generators' outputs.
	if (ORGVolumetricClouds::On())
		ORGVolumetricClouds::Get().SetInputSource(&ORGCloudInputs::Gather);
}

void PhysicalSky::ClearShaderCache()
{
	texturePreview.ClearShaderCache();
	recompileRequested = true;
}

void PhysicalSky::UpdateShaders()
{
	if (recompileRequested.exchange(false)) {
		shaders.Cancel();
		baseShadersQueued = volumetricShadersQueued = false;
		diskPhaseValid = false;
	}
	shaders.Publish();
	if (!baseShadersQueued) {
		CompileShaders();
		baseShadersQueued = true;
	}
	if (!volumetricShadersQueued && IsActive() && settings.enableVolumetricClouds) {
		CompileVolumetricShaders();
		volumetricShadersQueued = true;
	}
}

void PhysicalSky::CompileShaders()
{
	struct ShaderCompileInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* csPtr;
		std::string_view filename;
		Util::AsyncShaderSet::Defines defines = {};
		std::string_view entry = "main";
	};

	std::vector<ShaderCompileInfo> shaderInfos = {
		{ &csDiskPhaseLutGen, "DiskPhaseLut.cs.hlsl", {} },
		{ &csTrLutGen, "LutGen.cs.hlsl", { { "LUTGEN", "0" } } },
		{ &csMsLutGen, "LutGen.cs.hlsl", { { "LUTGEN", "1" } } },
		{ &csSvLutGen, "LutGen.cs.hlsl", { { "LUTGEN", "2" } } },
		{ &csSkyTailGen, "LutGen.cs.hlsl", { { "LUTGEN", "2" }, { "SKY_TAIL", "" } } },
		{ &csApLutGen, "LutGen.cs.hlsl", { { "LUTGEN", "3" } } },
		{ &csShadowAccum, "ShadowAccum.cs.hlsl", {} },
		{ &csShadowAccumHalfRes, "ShadowAccum.cs.hlsl", { { "HALF_RES", "" } } }
	};

	for (auto& info : shaderInfos)
		shaders.Add(*info.csPtr, (std::filesystem::path(kShaderDir) / info.filename).wstring(), std::move(info.defines), std::string(info.entry));
}

bool PhysicalSky::ShadersOK()
{
	bool baseShadersOk = csDiskPhaseLutGen && texDiskPhaseLut && diskPhaseCb && csTrLutGen && csMsLutGen && csSvLutGen && csApLutGen && csShadowAccum && csShadowAccumHalfRes &&
	                     texTrLut && texSvLut && texApLut && texApShadow;
	// The cloud maps themselves are created lazily by the first generation
	// dispatch, so readiness is a property of the generation shaders. The render
	// path still verifies every texture before binding.
	// The graph modes generate the maps on the render graph, without the D3D11 programs.
	const bool ndfReady = ndfManager.texHeight && ndfManager.texModeling && ((ndfManager.generatorProgram && ndfManager.noiseProgram) || ORGCloudMaps::On());
	const bool cirrusMapsReady = !settings.cloudLayer.cirrus.enabled || cirrusMapManager.ShadersReady(settings.cloudLayer.cirrus);
	// The graph modes render the clouds with the render graph's programs (ORGVolumetricClouds), never the D3D11 ones.
	const bool graphClouds = ORGVolumetricClouds::On();
	const bool ambientShadersOk = graphClouds || settings.cloudAmbientSHOnly ||
	                              (csCloudAmbientLighting && csCloudAmbientDensity && csCloudAmbientBoundary && csCloudAmbientSweep &&
									  csCloudAmbientSweepFar && csCloudAmbientProject && csCloudAmbientLayout && csCloudAmbientView &&
									  (!voxelCloudManager.Count() || csCloudAmbientDensityVoxel));
	const bool reconstructionShadersOk = graphClouds ||
	                                     (csVolFilter && (settings.cloudFastReconstruction ? csVolReprojectFast && csVolFilterWideFast :
																						  csVolReproject && csVolFilterWide));
	const bool d3d11Programs = graphClouds ||
	                           (vsCloudBoundary && psCloudBoundary && csCloudHeightBounds && csCloudHeightBoundsReduce &&
								   csVolMainView && csUpperView && csUpperSunDepth && csVolMainWithoutStorm && csVolMainSingleVolcanic && csStormTiles &&
								   csVolCubeReproject && csVolShadowVolume && csVolShadowResample && csCloudShadowMean && csCloudShadowMeanVolcanic && csVolCubemap &&
								   csVolAmbientSH && csCloudAmbientReduce);
	bool volumetricShadersOk = !VolumetricCloudsEnabled() ||
	                           (d3d11Programs && ambientShadersOk && reconstructionShadersOk && texCloudBoundary && cloudBoundaryCB && cloudBoundaryIndices && cloudBoundaryBlend && cloudBoundaryRasterizer && cloudBoundaryDepth &&
								   texCloudHeightBounds && texCloudHeightBoundsTiles && texCloudWeatherBounds && cloudAmbientVolumeCB &&
								   // The graph declares the ambient transport volumes, which it makes at setup (EnsureCloudAmbientTransportResources).
								   (!graphClouds || texCloudAmbientSweep) &&
								   texShadowVolumeHistory &&
								   texUpperSunDepth && texStormTiles && texShadowVolumeRaw && texCloudShadowMean && texVolCloudAmbientSH && texCloudAmbientPartial &&
								   texVolTr && texVolLum && texVolAux && texVolLowTr && texVolLowLum && texVolLowAux &&
								   texVolFilteredTr && texVolFilteredLum && texVolFilteredAux &&
								   texVolHistoryTr && texVolHistoryLum && texVolHistoryAux && texVolCubeTr && texVolCubeLum &&
								   texVolCubeAux && texVolCubeHistoryTr && texVolCubeHistoryLum && texVolCubeHistoryAux &&
								   texVolCubeTraceTr && texVolCubeTraceLum && texVolCubeTraceAux &&
								   texShadowVolume && baseShapeNoiseSrv && cloudProfileLutSrv && cloudAdjustmentLutSrv && ndfReady && cirrusMapsReady);
	const bool voxelShadersOk = !voxelCloudManager.Count() || (cloudDispatchCb &&
																  (graphClouds || (csVoxelView && csVoxelLighting && csVolCubemapVoxel && csVolShadowVoxel && csCloudShadowMeanVoxel)) &&
																  texVoxelTraceTr && texVoxelTraceLum && texVoxelTraceAux && texVoxelTraceMotion && texVoxelTraceLightning);
	return baseShadersOk && volumetricShadersOk && voxelShadersOk;
}

bool PhysicalSky::SetLocalCloudState(const LocalNdfState& state)
{
	if (state.enabled && (state.worldspace.empty() || LocalNdfManager::AssetPath(state.asset).empty()))
		return false;
	settings.cloudMap.localCloud.states = nlohmann::json::array({ { { "value", state }, { "weight", 1.f } } });
	volMainHistoryValid = false;
	return true;
}

void PhysicalSky::ResolveSkyReplacement()
{
	ThreadSide::ExpectGame("Physical Sky's storm replacement lookup");
	auto spec = skyReplacementSpec.load(std::memory_order_acquire);
	if (spec == resolvedSpec)
		return;
	resolvedSpec = spec;
	if (!spec) {
		skyReplacement.store(nullptr, std::memory_order_release);
		return;
	}
	auto resolved = std::make_shared<CloudStormManager::Replacement>(*spec);
	for (const auto formID : spec->referenceIds)
		if (auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(formID))
			resolved->references.push_back(reference);
	skyReplacement.store(std::move(resolved), std::memory_order_release);
}

void PhysicalSky::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::physicalSky.loaded)
		return;
	// The culls after this capture (the shadow casters' in native, DrawFrame's in guest) read the replacement Reset published.
	globals::features::physicalSky.ResolveSkyReplacement();
	Block block{};
	block.worldspace = GetCurrentWorldspaceEditorID();
	if (const auto* graphicsState = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)) {
		block.screenWidth = graphicsState->screenWidth;
		block.screenHeight = graphicsState->screenHeight;
	}
	if (const auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton()); camera && camera->cameraRoot) {
		block.cameraRoot = true;
		block.cameraPosition = camera->cameraRoot->world.translate;
	}
	if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky); sky && sky->root) {
		const auto& viewer = sky->root->world.translate;
		block.skyRoot = true;
		block.sunTan = sky->sun ? Util::GetBillboardHalfTan(sky->sun->sunBase.get(), viewer, 0.f) : 0.f;
		block.masserTan = sky->masser ? Util::GetBillboardHalfTan(sky->masser->moonMesh.get(), viewer, 0.f) : 0.f;
		block.secundaTan = sky->secunda ? Util::GetBillboardHalfTan(sky->secunda->moonMesh.get(), viewer, 0.f) : 0.f;
	}
	if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky)) {
		std::tie(block.moonBoundTexture[0], block.moonFullTexture[0]) = MoonTextures(sky->masser);
		std::tie(block.moonBoundTexture[1], block.moonFullTexture[1]) = MoonTextures(sky->secunda);
	}
	if (const auto* shaderManager = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState))
		if (auto* shadowSceneNode = shaderManager->shadowSceneNode[0])
			if (const auto& sunLight = shadowSceneNode->GetRuntimeData().sunLight; sunLight && sunLight->light)
				if (auto* dirLight = skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get())) {
					block.sunLight = true;
					block.sunLightDirection = dirLight->GetWorldDirection();
				}
	a_builder.Set(std::move(block));
}

void PhysicalSky::Reset()
{
	ThreadSide::ExpectRender("Physical Sky's frame state");
	UpdateShaders();
	// The adopted snapshot is Reset's only game input. Lightning and the cloud wind step by its game time once, the first time
	// Reset sees it: a repeated snapshot holds them, a dropped one does not lose time.
	const auto& snapshot = Snapshot::Current();
	const Block* frame = Snapshot::CurrentBlock<Block>();
	frameGameDelta = Snapshot::StepOnce(steppedSnapshot);
	static const std::string noWorldspace;
	const std::string& worldspaceID = frame ? frame->worldspace : noWorldspace;
	if (cloudAmbientWorldspace != worldspaceID) {
		cloudAmbientValid = false;
		cloudAmbientWorldspace = worldspaceID;
	}
	UpdateCloudWind();
	UpdateCloudStorm(worldspaceID);
	const bool volumetricCloudsActive = IsActive() && VolumetricCloudsEnabled() && EnsureVolumetricScreenResources();
	voxelCloudManager.Update(settings.voxelClouds, worldspaceID, volumetricCloudsActive);
	if (volumetricCloudsActive)
		localNdfManager.Update(settings.cloudMap, ndfTexManager, worldspaceID);
	const float2 lowAltitudeRange = settings.cloudLayer.low.GetNdfAltitudeRangeKm();
	const auto localAltitude = localNdfManager.GetAltitude();
	float lowCloudBaseKm = localAltitude.y > 0.f ? std::min(lowAltitudeRange.x, localAltitude.x * 0.001f) : lowAltitudeRange.x;
	float lowCloudTopKm = localAltitude.y > 0.f ? std::max(lowAltitudeRange.y, (localAltitude.x + localAltitude.y) * 0.001f) : lowAltitudeRange.y;
	if (cloudStormManager.Count()) {
		const auto stormAltitude = cloudStormManager.Altitude();
		lowCloudBaseKm = std::min(lowCloudBaseKm, stormAltitude.x * 0.001f);
		lowCloudTopKm = std::max(lowCloudTopKm, stormAltitude.y * 0.001f);
	}
	if (voxelCloudManager.Count()) {
		const auto voxelAltitude = voxelCloudManager.Altitude();
		lowCloudBaseKm = std::min(lowCloudBaseKm, voxelAltitude.x * 0.001f);
		lowCloudTopKm = std::max(lowCloudTopKm, voxelAltitude.y * 0.001f);
	}
	if (settings.cloudLayer.middle.enabled) {
		const auto altitude = settings.cloudLayer.middle.GetAltitudeRange();
		lowCloudBaseKm = std::min(lowCloudBaseKm, altitude.x * .001f);
		lowCloudTopKm = std::max(lowCloudTopKm, altitude.y * .001f);
	}
	const float traceBottomKm = settings.cloudLayer.cirrus.enabled ? std::min(lowCloudBaseKm, settings.cloudLayer.cirrus.GetAltitudeKm()) : lowCloudBaseKm;
	const float traceTopKm = settings.cloudLayer.cirrus.enabled ? std::max(lowCloudTopKm, settings.cloudLayer.cirrus.GetAltitudeKm()) : lowCloudTopKm;
	const float shadowBottomKm = settings.cloudLayer.low.GetShadowBottomKm(lowCloudBaseKm, settings.shadowVolumeRange, kShadowVolW);
	const float lowCloudThicknessKm = lowCloudTopKm - shadowBottomKm;
	auto& skySync = globals::features::skySync;
	// The light colours are published once, at the end, never cleared in between: the game side's Sky::Update reads them while this
	// runs on the render thread in native, and a cleared value there lit one snapshot with the weather's sunlight (post-sun.md).
	// The storm replacement the culls read is published at the end the same way.
	std::optional<std::array<RE::NiColor, 3>> lightColors;
	struct Publish
	{
		PhysicalSky& sky;
		SkySync& skySync;
		const std::optional<std::array<RE::NiColor, 3>>& colors;
		~Publish()
		{
			skySync.PublishWorkingLightColors(colors);
			sky.skyReplacementSpec.store(sky.cbData.enabled ? sky.cloudStormManager.CurrentReplacement() : nullptr, std::memory_order_release);
		}
	} publish{ *this, skySync, lightColors };

	auto& linearLighting = globals::features::linearLighting;

	// What the sky needs besides its toggle, for Atmosphere and Fog's composite (RendersWhenEnabled).
	const bool usable = loaded && !globals::features::effects11.OwnsFeature(E11Handoff::Feature::PhysicalSky) && ShadersOK() && skySync.loaded &&
	                    skySync.settings.Enabled;
	bool allGood = IsActive() && usable;

	// check worldspace
	bool worldspaceEnabled = false;
	bool inInterior = false;
	// No sky before the first snapshot, as in the main and loading menus.
	bool inMainLoadingMenu = !frame || snapshot->menus.main || snapshot->menus.loading;

	std::map<std::string, WorldspaceInfo>::const_iterator worldspaceIt = settings.worldspaceWhitelist.end();
	float zBottom = settings.fallbackZBottom;
	inInterior = snapshot && snapshot->interior;
	if (!worldspaceID.empty()) {
		worldspaceIt = settings.worldspaceWhitelist.find(worldspaceID);
		worldspaceEnabled = worldspaceIt != settings.worldspaceWhitelist.end();
		if (worldspaceEnabled)
			zBottom = worldspaceIt->second.zBottom;
	}
	bool allowForcedInterior = inInterior && settings.forceEnableAllInteriorCells;
	const bool here = (worldspaceEnabled || settings.enableAllExteriorCells || allowForcedInterior) && (!inInterior || allowForcedInterior) && !inMainLoadingMenu;
	allGood &= here;
	rendersWhenEnabled = usable && here;

	if (!allGood) {
		lightning.Update(*this, worldspaceID, false);
		// Some shader paths read cloud shadow and lightning fields without checking enabled, so clear them all
		cbData = {};
		volMainHistoryValid = false;
		cloudAmbientValid = false;
		return;
	}

	// resolution
	float2 res{ static_cast<float>(frame->screenWidth), static_cast<float>(frame->screenHeight) };
	float2 dynres = Util::ConvertToDynamic(res);
	dynres = { floor(dynres.x), floor(dynres.y) };

	// Sky Sync's results for this snapshot (its update runs game-side, in Sky::Update).
	const auto* skyFrame = Snapshot::CurrentBlock<SkySync::Block>();
	const SkySync::Block skyBlock = skyFrame ? *skyFrame : SkySync::Block{};
	auto sunDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Sun)];
	auto masserDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Masser)];
	auto secundaDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Secunda)];

	// Wide gamut support: when ACEScg is active, transform color parameters
	// from sRGB gamut to AP1 gamut so that the LUTs are natively generated in AP1 space.
	// Spectral scattering/absorption coefficients use pre-computed AP1 band-averaged
	// values (from CIE 1931 spectral integration) rather than color-space matrix
	// transforms, since they represent wavelength-dependent physical quantities,
	// not tristimulus colors.
	bool wideGamut = linearLighting.IsACEScgActive();
	auto sRGBToWorkingGamut = [wideGamut](float3 v) -> float3 {
		if (!wideGamut)
			return v;
		static auto mat = getWhiteAdaptedRGBMatrix("sRGB", "ACEScg");
		return TransformColor(v, mat);
	};

	const bool linearLightingActive = linearLighting.IsLinearLightingActive();
	// The moons' textures from the snapshot: the capture reads the sky, the measurement runs here.
	for (std::size_t moon = 0; moon < moonPhotometry.size(); ++moon)
		UpdateMoonPhotometry(moonPhotometry[moon], frame ? frame->moonBoundTexture[moon] : std::string{}, frame ? frame->moonFullTexture[moon] : std::string{}, linearLightingActive);

	if (cbData.zBottom != zBottom)
		cloudAmbientValid = false;
	cbData = {
		.texDim = res,
		.rcpTexDim = float2(1.0f) / res,
		.frameDim = dynres,
		.rcpFrameDim = float2(1.0f) / dynres,
		.sunDir = { sunDir.x, sunDir.y, sunDir.z },
		.sunlightColor = sRGBToWorkingGamut(settings.sunlightColor),
		.trMix = settings.trMix,
		.masserDir = { masserDir.x, masserDir.y, masserDir.z },
		.apLumMix = settings.apLumMix,
		.masserColor = sRGBToWorkingGamut(settings.masserColor) * moonPhotometry[0].phase,
		.apTrMix = settings.apTrMix,
		.secundaDir = { secundaDir.x, secundaDir.y, secundaDir.z },
		.secundaColor = sRGBToWorkingGamut(settings.secundaColor) * moonPhotometry[1].phase,
		.enabled = allGood,
		.vanillaMix = settings.vanillaMix,
		.zBottom = zBottom,
		.rPlanet = settings.planetRadius / Util::Units::GAME_UNIT_TO_KM,
		.rAtmosphere = settings.atmosphereRadius / Util::Units::GAME_UNIT_TO_KM,
		.groundAlbedo = sRGBToWorkingGamut(settings.groundAlbedo),
		.cloudShadowRemapRange = settings.cloudShadowRemapRange,
		.aerosolFalloff = settings.aerosolFalloff * Util::Units::GAME_UNIT_TO_KM,
		// The coefficient members are what the scene layer blends: a weather or time-of-day
		// transition interpolates the optics a mixture resolved to, never the discrete mixture.
		.aerosolPhaseG = settings.aerosolPhaseG,
		.aerosolScatter = settings.aerosolScatter * 1e-3f * Util::Units::GAME_UNIT_TO_KM,
		.halfResApShadow = settings.halfResApShadow ? 1u : 0u,
		.aerosolAbsorption = settings.aerosolAbsorption * 1e-3f * Util::Units::GAME_UNIT_TO_KM,
		.rayleighFalloff = settings.rayleighFalloff * Util::Units::GAME_UNIT_TO_KM,
		.rayleighScatter = (wideGamut ? settings.rayleighScatterAP1 : settings.rayleighScatter) * 1e-3f * Util::Units::GAME_UNIT_TO_KM,
		.ozoneAltitude = settings.ozoneAltitude / Util::Units::GAME_UNIT_TO_KM,
		.ozoneThickness = settings.ozoneThickness / Util::Units::GAME_UNIT_TO_KM,
		.ozoneAbsorption = (wideGamut ? settings.ozoneAbsorptionAP1 : settings.ozoneAbsorption) * 1e-3f * Util::Units::GAME_UNIT_TO_KM,
		.enableVanillaClouds = settings.enableVanillaClouds ? 1u : 0u,
		.cloudRelightMix = settings.cloudRelightMix,
		.cloudOriginalMix = settings.cloudOriginalMix,
		.silverLiningMix = settings.silverLiningMix,
		.silverLiningSpread = settings.silverLiningSpread,
		.enableVolumetricClouds = VolumetricCloudsEnabled() ? 1u : 0u,
		.shadowVolumeRange = settings.shadowVolumeRange / Util::Units::GAME_UNIT_TO_KM,
		.lowestCloudAltitude = traceBottomKm / Util::Units::GAME_UNIT_TO_KM,
		.highestCloudAltitude = traceTopKm / Util::Units::GAME_UNIT_TO_KM,
		.volCloudScatter = float3(std::max(settings.cloudLayer.lighting.sunExtinction, 0.f) * Util::Units::GAME_UNIT_TO_M),
		.volCloudUseSun = 0u,
		.volCloudAbsorption = float3(0.f),
		.volCloudLowBottom = shadowBottomKm / Util::Units::GAME_UNIT_TO_KM,
		.volCloudLowThickness = lowCloudThicknessKm / Util::Units::GAME_UNIT_TO_KM,
		.lightSkyStatics = settings.lightSkyStatics ? 1u : 0u,
		.skyStaticsBrightness = settings.skyStaticsBrightness,
	};
	lightning.Update(*this, worldspaceID, allGood && !inInterior && !globals::state->isMapMenuOpen && VolumetricCloudsEnabled() &&
										 (ORGVolumetricClouds::On() || (csLightningQuery && csLightningComposite && csLightningCubeComposite)));
	auto lightningColor = sRGBToWorkingGamut({ cbData.lightningColorIntensity.x, cbData.lightningColorIntensity.y, cbData.lightningColorIntensity.z });
	// Same working-gamut Y and photometric scale as the solar illuminance control.
	const float lightningY = wideGamut ? lightningColor.x * 0.2722287168f + lightningColor.y * 0.6740817658f + lightningColor.z * 0.0536895174f :
	                                     lightningColor.x * 0.2125f + lightningColor.y * 0.7154f + lightningColor.z * 0.0721f;
	lightningColor = lightningY > 1.0e-6f ? lightningColor / lightningY : float3(1.f);
	cbData.lightningColorIntensity.x = lightningColor.x;
	cbData.lightningColorIntensity.y = lightningColor.y;
	cbData.lightningColorIntensity.z = lightningColor.z;

	if (settings.overrideDirLight) {
		const float pbrCompensationMult = linearLighting.IsLinearLightingActive() ? 1.0f : RE::NI_PI;  // Colors should match PBR values when not using linear lighting
		auto LightConvFn = [pbrCompensationMult](float3 color) {
			color /= pbrCompensationMult;
			return RE::NiColor(color.x, color.y, color.z);
		};
		lightColors = std::array{
			LightConvFn(cbData.sunlightColor),
			LightConvFn(cbData.masserColor),
			LightConvFn(cbData.secundaColor)
		};
	}

	RE::NiPoint3 posCam = { 0, 0, 0 };
	if (frame->cameraRoot) {
		posCam = frame->cameraPosition;
		cbData.zCameraPlanet = posCam.z - cbData.zBottom + cbData.rPlanet;
	}
	// Keep the astronomical sun as the cloud source until it is below the
	// horizon everywhere in the traced cloud region, not just at the camera.
	// The remaining night path retains the scene's lunar directional light.
	const float planetRadius = std::max(cbData.rPlanet, 1.0f);
	const float cloudRadius = std::max(planetRadius + cbData.highestCloudAltitude, planetRadius);
	const float horizonDip = std::acos(std::clamp(planetRadius / cloudRadius, 0.0f, 1.0f));
	// March range now starts at each cloud shell, so it cannot bound the visible
	// region's local-up tilt. Use the two planet-tangent horizon angles instead.
	const float observerRadius = std::max(cbData.zCameraPlanet, planetRadius);
	const float observerHorizonDip = std::acos(std::clamp(planetRadius / observerRadius, 0.0f, 1.0f));
	const float localUpRange = observerHorizonDip + horizonDip;
	const auto radius = [](float value, float fallback, float maximum) {
		return std::isfinite(value) ? std::clamp(value, 0.f, maximum) : fallback;
	};
	cbData.diskAngularRadius = {
		radius(settings.sunDiskRad, DirectX::XMConvertToRadians(0.53f), DirectX::XMConvertToRadians(10.f)),
		radius(settings.masserDiskRad, DirectX::XMConvertToRadians(8.f), DirectX::XMConvertToRadians(30.f)),
		radius(settings.secundaDiskRad, DirectX::XMConvertToRadians(4.f), DirectX::XMConvertToRadians(30.f)),
		0.f  // the directional light's, blended below
	};
	cbData.diskBillboardScale = float4(1.f);
	// The drawn phase texture integrates to the phased light, so the disc and the moonlight always match
	const auto discRadiance = [&](const float3& lightColor, float diskRadius, const MoonPhotometry& photometry, bool matchLight) {
		if (GetWorkingLuminance(photometry.fullMean) <= 0.f)
			return float4(0.f, 0.f, 0.f, kDiscModeVanilla);
		const float3 phasedLight = lightColor * photometry.phase;
		const float currentLuminance = GetWorkingLuminance(photometry.currentMean);
		const float lightLuminance = GetWorkingLuminance(phasedLight);
		// A blank phase texture draws nothing to scale, and a dark light leaves nothing to draw
		if (currentLuminance <= 0.f || lightLuminance <= 0.f)
			return float4(0.f, 0.f, 0.f, kDiscModeLight);
		const float solidAngle = GetBillboardSolidAngle(diskRadius);
		const float3 meanWorking = sRGBToWorkingGamut(photometry.currentMean);
		if (matchLight) {
			// Divides out the texture's mean colour, as the light colour already carries the moon's
			const float3 radiance = sRGBToWorkingGamut(phasedLight) / (float3::Max(meanWorking, float3(currentLuminance * kMinDiscChannelShare)) * solidAngle);
			return float4(radiance.x, radiance.y, radiance.z, kDiscModeLight);
		}
		// The glare is only known per vertex, so the shader divides by Y(glare * this) to normalise the tinted texture
		const float3 meanPerLight = meanWorking * (solidAngle / lightLuminance);
		return float4(meanPerLight.x, meanPerLight.y, meanPerLight.z, kDiscModeGlare);
	};
	cbData.moonDiscRadiance[0] = discRadiance(settings.masserColor, cbData.diskAngularRadius.y, moonPhotometry[0], settings.masserDiscMatchLight);
	cbData.moonDiscRadiance[1] = discRadiance(settings.secundaColor, cbData.diskAngularRadius.z, moonPhotometry[1], settings.secundaDiscMatchLight);
	if (frame->skyRoot) {
		const auto sunTan = frame->sunTan;
		const auto masserTan = frame->masserTan;
		const auto secundaTan = frame->secundaTan;
		if (settings.proceduralSun && sunTan > 0.f)
			cbData.diskBillboardScale.x = std::tan(cbData.diskAngularRadius.x) / sunTan;
		if (masserTan > 0.f)
			cbData.diskBillboardScale.y = std::tan(cbData.diskAngularRadius.y) / masserTan;
		if (secundaTan > 0.f)
			cbData.diskBillboardScale.z = std::tan(cbData.diskAngularRadius.z) / secundaTan;
	}
	cbData.sunDiskCos = settings.proceduralSun ? std::cos(cbData.diskAngularRadius.x) : 0.f;
	// Caster order matches the disc slots and phase LUT rows: Sun, Masser, Secunda
	const auto blend = skyBlock.blend;
	const std::array bodyRadii{ cbData.diskAngularRadius.x, cbData.diskAngularRadius.y, cbData.diskAngularRadius.z };
	cbData.diskAngularRadius.w = std::lerp(bodyRadii[static_cast<size_t>(blend.source)], bodyRadii[static_cast<size_t>(blend.target)], blend.targetWeight);
	cbData.dirLightBodyDir = { blend.direction.x, blend.direction.y, blend.direction.z };
	cbData.dirLightDiskIndex = static_cast<uint>(blend.discBody);
	const auto discDir = skyFrame ? skyBlock.directions[static_cast<std::size_t>(blend.discBody)] : RE::NiPoint3{ 0.f, 0.f, 1.f };
	cbData.dirLightDisc = { discDir.x, discDir.y, discDir.z, blend.discWeight };
	const float solarLimit = std::min(horizonDip + localUpRange + cbData.diskAngularRadius.x, RE::NI_PI * 0.5f);
	cbData.volCloudUseSun = sunDir.z > -std::sin(solarLimit) ? 1u : 0u;
}

void PhysicalSky::PostPostLoad()
{
	Hooks::Install();
	Snapshot::RegisterCapture(&PhysicalSky::Capture);
}

void PhysicalSky::EarlyPrepass()
{
	// The adopted revision may have switched the sky or its clouds since Reset.
	ORGPhysicalSky::Get().BeginFrame(*this);
	if (!cbData.enabled)
		return;
	// On the render graph the LUTs run at the EarlyPrepass anchor; D3D11's cloud passes still read the disk phase LUT at t106.
	if (ORGPhysicalSky::Get().GenerateLuts(*this)) {
		auto* srv = texDiskPhaseLut->srv.get();
		globals::d3d::context->CSSetShaderResources(106, 1, &srv);
		return;
	}
	UpdateDiskPhaseLut();
	GenerateLuts();
}

void PhysicalSky::ReflectionsPrepass()
{
	ORGPhysicalSky::Get().BeginFrame(*this);
	if (cbData.enabled) {
		auto* phaseSrv = texDiskPhaseLut->srv.get();
		globals::d3d::context->PSSetShaderResources(106, 1, &phaseSrv);
		auto* lightningReflection = texLightningCubeLum ? texLightningCubeLum->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(109, 1, &lightningReflection);
		std::array srvs = { texTrLut->srv.get(), texSvLut->srv.get(), texApLut->srv.get() };
		globals::d3d::context->PSSetShaderResources(61, (uint)srvs.size(), srvs.data());
		ID3D11ShaderResourceView* shadowSrv = texShadowVolume ? texShadowVolume->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(112, 1, &shadowSrv);
		auto* shadowMeanSrv = texCloudShadowMean ? texCloudShadowMean->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(69, 1, &shadowMeanSrv);
		if (texVolCubeTr && texVolCubeLum) {
			std::array<ID3D11ShaderResourceView*, 2> volCubeSrvs = { texVolCubeTr->srv.get(), texVolCubeLum->srv.get() };
			globals::d3d::context->PSSetShaderResources(114, (uint)volCubeSrvs.size(), volCubeSrvs.data());
			auto* cubeDepth = texVolCubeAux ? texVolCubeAux->srv.get() : nullptr;
			globals::d3d::context->PSSetShaderResources(67, 1, &cubeDepth);
		}
	}
}

void PhysicalSky::ClearVolumetricToNeutral()
{
	// On the render graph the cloud client's next run clears the targets (ORGVolumetricClouds).
	if (ORGVolumetricClouds::On()) {
		ORGVolumetricClouds::Get().RequestNeutral();
		volumetricNeutralCleared = true;
		return;
	}
	auto context = globals::d3d::context;
	for (auto* texture : { texVolTr.get(), texVolLowTr.get(), texVolHistoryTr.get(), texVolFilteredTr.get(), texVolCubeTr.get() }) {
		if (texture)
			context->ClearUnorderedAccessViewFloat(texture->uav.get(), kClearTransmittance);
	}
	for (auto* texture : { texVolLum.get(), texVolAux.get(), texVolLowLum.get(), texVolLowAux.get(), texVolHistoryLum.get(), texVolHistoryAux.get(),
			 texVolFilteredLum.get(), texVolFilteredAux.get(), texVolCubeLum.get(), texLightningMask.get(), texLightningHistory.get(), texLightningChannels.get() }) {
		if (texture)
			context->ClearUnorderedAccessViewFloat(texture->uav.get(), kClearLuminance);
	}
	if (texShadowVolume)
		context->ClearUnorderedAccessViewFloat(texShadowVolume->uav.get(), kClearShadowVolume);
	if (texCloudShadowMean) {
		ID3D11ShaderResourceView* nullShadowMean = nullptr;
		context->PSSetShaderResources(69, 1, &nullShadowMean);
		context->CSSetShaderResources(69, 1, &nullShadowMean);
		context->ClearUnorderedAccessViewFloat(texCloudShadowMean->uav.get(), kClearLuminance);
	}
	volumetricNeutralCleared = true;
}

void PhysicalSky::Prepass()
{
	ORGPhysicalSky::Get().BeginFrame(*this);
	// A camera cut or a load in the snapshots since the last render restarts the cloud history (native).
	if (Snapshot::HistoryBreak())
		volMainHistoryValid = false;
	if (IsActive() && VolumetricCloudsEnabled() && cloudProfileLutSrv && importedAdjustmentLutSrv) {
		const bool generatedShape = settings.cloudNoise.procedural || !importedShapeNoiseSrv;
		const bool generatedAdjustment = settings.cloudNoise.procedural;
		const bool generatedNoise = generatedShape || generatedAdjustment;
		if (generatedNoise && cloudNoiseGenerator.Update(settings.cloudNoise, importedAdjustmentLutSrv.get())) {
			volMainHistoryValid = false;
		}
		auto* shape = generatedShape && cloudNoiseGenerator.Shape() ? cloudNoiseGenerator.Shape() : importedShapeNoiseSrv.get();
		auto* adjustment = generatedAdjustment && cloudNoiseGenerator.Adjustment() ? cloudNoiseGenerator.Adjustment() : importedAdjustmentLutSrv.get();
		if (baseShapeNoiseSrv.get() != shape || cloudAdjustmentLutSrv.get() != adjustment) {
			baseShapeNoiseSrv.copy_from(shape);
			cloudAdjustmentLutSrv.copy_from(adjustment);
			volMainHistoryValid = false;
			cloudAmbientValid = false;
			cloudCrossSectionDirty = true;
		}
	}
	if (cbData.enabled) {
		auto* phaseSrv = texDiskPhaseLut->srv.get();
		globals::d3d::context->PSSetShaderResources(106, 1, &phaseSrv);
		const bool renderVolumetricClouds = VolumetricCloudsEnabled() && ShadersOK();

		if (renderVolumetricClouds) {
			const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
			const float2 cameraMeters{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M };
			const float cameraDx = cameraMeters.x - cloudCrossSectionCamera.x;
			const float cameraDy = cameraMeters.y - cloudCrossSectionCamera.y;
			if (cameraDx * cameraDx + cameraDy * cameraDy > 32.f * 32.f)
				cloudCrossSectionDirty = true;

			auto historyCloudMap = nlohmann::json(settings.cloudMap);
			historyCloudMap.erase("localCloud");
			// The keys are compared as CBOR: no text formatting of every float each frame, and a value's bits decide.
			const auto cloudSettingsKey = nlohmann::json::to_cbor(nlohmann::json{
				{ "map", historyCloudMap },
				{ "skipShapeNoise", settings.cloudNoise.skipShapeNoise },
				{ "useVoxelNoise", settings.cloudNoise.useVoxelNoise },
				{ "low", settings.cloudLayer.low },
				{ "middle", settings.cloudLayer.middle },
				{ "cirrus", settings.cloudLayer.cirrus },
				{ "lighting", settings.cloudLayer.lighting },
				{ "stormRevision", cloudStormManager.Revision() },
				{ "range", settings.rayMarchRange },
				{ "step", settings.marchStepScale },
				{ "froxel", globals::features::viewAtmosphere.IsPrepared() },
				{ "planet", settings.planetRadius },
				{ "bottom", cbData.zBottom }
			});
			cloudWeatherChanged = cloudSettingsKey != volCloudSettingsKey;
			if (cloudWeatherChanged) {
				// A continuous weather blend changes values every frame. Keep the
				// accumulated image and transport solution, but refresh weather bounds.
				cloudHeightBoundsDirty = true;
				volCloudSettingsKey = cloudSettingsKey;
				cloudCrossSectionDirty = true;
			}
			if (ndfManager.UpdateNdf(settings.cloudMap, ndfTexManager)) {
				cloudHeightBoundsDirty = true;
				cloudCrossSectionDirty = true;
			}
			if (settings.cloudLayer.cirrus.enabled)
				cirrusMapManager.Update(settings.cloudLayer.cirrus, ndfTexManager, ndfManager);
			if (settings.cloudLayer.middle.enabled && midCloudMapManager.Update(settings.cloudLayer.middle, ndfTexManager, ndfManager))
				middleBoundsDirty = true;

			// Resource/layer switches and reference-frame changes still invalidate
			// history. Map regeneration and continuous appearance changes do not.
			auto noiseTopology = nlohmann::json::array();
			for (const auto& input : settings.cloudMap.procedural.noise) {
				const auto& noise = input.parameters;
				noiseTopology.push_back({ input.texturePath, noise.type, noise.seed,
					noise.frequency, noise.octaves, noise.lacunarity, noise.repetitions });
			}
			const Block* worldFrame = Snapshot::CurrentBlock<Block>();
			const auto historyKey = nlohmann::json::to_cbor(nlohmann::json{
				{ "ndfSource", { settings.cloudMap.type, settings.cloudMap.texture } },
				{ "noiseTopology", noiseTopology },
				{ "textures", ndfTexManager.revision },
				{ "skipShapeNoise", settings.cloudNoise.skipShapeNoise },
				{ "useVoxelNoise", settings.cloudNoise.useVoxelNoise },
				{ "cloudAmbientSHOnly", settings.cloudAmbientSHOnly },
				{ "cloudHalfResTrace", settings.cloudHalfResTrace },
				{ "cloudFastReconstruction", settings.cloudFastReconstruction },
				{ "middleEnabled", settings.cloudLayer.middle.enabled },
				{ "middleDetailMode", settings.cloudLayer.middle.detailMode },
				{ "cirrusEnabled", settings.cloudLayer.cirrus.enabled },
				{ "stormRevision", cloudStormManager.Revision() },
				{ "froxel", globals::features::viewAtmosphere.IsPrepared() },
				{ "planet", settings.planetRadius },
				{ "bottom", cbData.zBottom },
				{ "worldspace", worldFrame ? worldFrame->worldspace : std::string{} }
			});
			if (historyKey != volCloudHistoryKey) {
				volMainHistoryValid = false;
				cloudAmbientValid = false;
				volCloudHistoryKey = historyKey;
			}
			if (cloudCrossSectionDirty)
				RenderCloudCrossSection();
			if (ORGCloudMaps::On()) {
				// The NDF clouds' voxel noise is a file texture the cloud renderer reads (ORGCloudInputs::Gather).
				if (settings.cloudNoise.useVoxelNoise)
					voxelCloudManager.Noise();
				// The managers' work this frame is queued; a new step registers the cloud maps client again.
				ORGCloudMaps::Get().EndFrame();
			}
			RenderVolumetricClouds(VolumetricCloudPass::kShadowVolume);
		} else if (ORGCloudMaps::On() && VolumetricCloudsEnabled()) {
			// The cloud noise generates before the renderer is ready, and its work waits for the cloud maps client.
			ORGCloudMaps::Get().EndFrame();
		}

		GenerateSkyTail();
		// On the render graph the AP shadow runs at the Prepass anchor, and the AP composite after the graph's deferred composite.
		if (!globals::features::viewAtmosphere.IsPrepared() && !ORGPhysicalSky::Get().AccumShadow(*this))
			AccumShadow();
		ORGPhysicalSky::Get().StageComposite(*this);

		// Volumetric clouds
		if (renderVolumetricClouds && !globals::features::viewAtmosphere.CompositeEnabled()) {
			RenderVolumetricClouds(VolumetricCloudPass::kMainViewAndCubemap);
		} else if (!renderVolumetricClouds) {
			if (!volumetricNeutralCleared)
				ClearVolumetricToNeutral();
			volMainHistoryValid = false;
			volHistoryFrameDim = {};
			cloudAmbientValid = false;
		}

		std::array srvs = { texTrLut->srv.get(), texSvLut->srv.get(), texApLut->srv.get(), texApShadow->srv.get() };
		auto* channels = texLightningChannels ? texLightningChannels->srv.get() : nullptr;
		auto* reflection = texLightningCubeLum ? texLightningCubeLum->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(113, 1, &channels);
		globals::d3d::context->PSSetShaderResources(109, 1, &reflection);
		globals::d3d::context->PSSetShaderResources(61, (uint)srvs.size(), srvs.data());
		auto* skyTailSrv = texSkyTail ? texSkyTail->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(66, 1, &skyTailSrv);
		auto* shadowMeanSrv = texCloudShadowMean ? texCloudShadowMean->srv.get() : nullptr;
		globals::d3d::context->PSSetShaderResources(69, 1, &shadowMeanSrv);

		// Bind volumetric cloud results and shadow volume for pixel shaders. Use t110-t112 to avoid feature texture conflicts.
		// RenderVolumetricClouds already bound the reconstructed/composited result.
		// Do not replace it with the NDF-only trace before the sky is drawn.
		if (texVolTr && texVolLum && (!renderVolumetricClouds || globals::features::viewAtmosphere.CompositeEnabled())) {
			std::array<ID3D11ShaderResourceView*, 3> volSrvs = { texVolTr->srv.get(), texVolLum->srv.get(), texShadowVolume ? texShadowVolume->srv.get() : nullptr };
			globals::d3d::context->PSSetShaderResources(110, (uint)volSrvs.size(), volSrvs.data());
		}
		if (texVolCubeTr && texVolCubeLum) {
			std::array<ID3D11ShaderResourceView*, 2> volCubeSrvs = { texVolCubeTr->srv.get(), texVolCubeLum->srv.get() };
			globals::d3d::context->PSSetShaderResources(114, (uint)volCubeSrvs.size(), volCubeSrvs.data());
			auto* cubeDepth = texVolCubeAux ? texVolCubeAux->srv.get() : nullptr;
			globals::d3d::context->PSSetShaderResources(67, 1, &cubeDepth);
		}
	}
}

void PhysicalSky::GenerateLuts()
{
	auto state = globals::state;
	auto context = globals::d3d::context;

	constexpr auto debugStr = "Physical Sky: LUT Generation";
	state->BeginPerfEvent(debugStr);
	{
		CS_GPU_ZONE(state->tracyCtx, debugStr);

		auto samplers = std::array{ sampTr.get(), sampSv.get(), sampNoise.get() };
		std::array<ID3D11ShaderResourceView*, 2> srvs = {};
		ID3D11UnorderedAccessView* uav = nullptr;

		/* ---- DISPATCH ---- */
		context->CSSetSamplers(0, (int)samplers.size(), samplers.data());

		// -> transmittance
		uav = texTrLut->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(csTrLutGen.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::TransmittanceLut");
		context->Dispatch((kTrLutW + 7) >> 3, (kTrLutH + 7) >> 3, 1);
		globals::profiler->EndPass();

		// -> multiscatter
		uav = texMsLut->uav.get();
		srvs.at(0) = texTrLut->srv.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, (int)srvs.size(), srvs.data());
		context->CSSetShader(csMsLutGen.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::MultiscatterLut");
		// Each group integrates sixteen directions for four LUT texels.
		context->Dispatch((kMsLutW + 1) >> 1, (kMsLutH + 1) >> 1, 1);
		globals::profiler->EndPass();

		// -> sky-view
		uav = texSvLut->uav.get();
		srvs.at(1) = texMsLut->srv.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, (int)srvs.size(), srvs.data());
		context->CSSetShader(csSvLutGen.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::SkyViewLut");
		context->Dispatch((kSvLutW + 7) >> 3, (kSvLutH + 7) >> 3, 1);
		globals::profiler->EndPass();

		// -> aerial perspective
		uav = texApLut->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(csApLutGen.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::AerialPerspectiveLut");
		// Two rays per group; all depth intervals are evaluated in parallel.
		context->Dispatch((kApLutW + 1) >> 1, kApLutH, 1);
		globals::profiler->EndPass();

		/* ---- RESTORE ---- */
		samplers.fill(nullptr);
		srvs.fill(nullptr);
		uav = nullptr;

		context->CSSetSamplers(0, (int)samplers.size(), samplers.data());
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, (int)srvs.size(), srvs.data());
		context->CSSetShader(nullptr, nullptr, 0);
	}
	state->EndPerfEvent();
}

void PhysicalSky::GenerateSkyTail()
{
	if (!globals::features::viewAtmosphere.settings.enabled || !texSkyTail || !csSkyTailGen || !globals::features::viewAtmosphere.CompositeEnabled())
		return;
	// On the render graph the tail runs at the Prepass anchor.
	if (ORGPhysicalSky::Get().GenerateSkyTail(*this))
		return;
	auto* context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->PSSetShaderResources(66, 1, &nullSrv);
	context->CSSetShaderResources(66, 1, &nullSrv);
	auto* cloudShadow = texShadowVolume ? texShadowVolume->srv.get() : nullptr;
	context->CSSetShaderResources(112, 1, &cloudShadow);
	auto* cloudShadowMean = texCloudShadowMean ? texCloudShadowMean->srv.get() : nullptr;
	context->CSSetShaderResources(69, 1, &cloudShadowMean);
	auto* cloudDiffuseTransport = globals::features::viewAtmosphere.CloudDiffuseTransport();
	context->CSSetShaderResources(70, 1, &cloudDiffuseTransport);
	ID3D11ShaderResourceView* srvs[] = { texTrLut->srv.get(), texMsLut->srv.get() };
	context->CSSetShaderResources(0, 2, srvs);
	auto* sampler = sampTr.get();
	context->CSSetSamplers(0, 1, &sampler);
	auto* uav = texSkyTail->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(csSkyTailGen.get(), nullptr, 0);
	globals::profiler->BeginPass("PhysicalSky::SkyTail");
	context->Dispatch((kSvLutW + 7) >> 3, (kSvLutH + 7) >> 3, 1);
	globals::profiler->EndPass();
	uav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	srvs[0] = srvs[1] = nullptr;
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetShaderResources(112, 1, &nullSrv);
	context->CSSetShaderResources(69, 1, &nullSrv);
	context->CSSetShaderResources(70, 1, &nullSrv);
	sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);
	context->CSSetShader(nullptr, nullptr, 0);
}

void PhysicalSky::AccumShadow()
{
	auto state = globals::state;
	auto context = globals::d3d::context;

	if (state->isMapMenuOpen) {
		constexpr FLOAT clearShadow[4] = {};
		context->ClearUnorderedAccessViewFloat(texApShadow->uav.get(), clearShadow);
		return;
	}

	auto& terrainShadows = globals::features::terrainShadows;
	auto& cloudShadows = globals::features::cloudShadows;

	uint resolution[2] = { (uint)cbData.frameDim.x, (uint)cbData.frameDim.y };
	if (settings.halfResApShadow) {
		resolution[0] = (resolution[0] + 1u) / 2u;
		resolution[1] = (resolution[1] + 1u) / 2u;
	}

	constexpr auto debugStr = "Physical Sky: Shadow Accumulation";
	state->BeginPerfEvent(debugStr);
	{
		CS_GPU_ZONE(state->tracyCtx, debugStr);

		auto sampler = sampTr.get();
		ID3D11ShaderResourceView* directionalShadowLights = nullptr;
		if (auto* directionalShadowBuffer = Deferred::GetSingleton()->directionalShadowLights)
			directionalShadowLights = directionalShadowBuffer->srv.get();
		auto srvs = std::array{
			CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV,
			globals::deferred->GetDirectionalShadowMap(),
			static_cast<ID3D11ShaderResourceView*>(nullptr),
			terrainShadows.IsShadowMapReady() ? terrainShadows.texShadowHeight->srv.get() : nullptr,
			cloudShadows.loaded ? cloudShadows.texCloudShadowLayers[CloudShadows::kMaxCloudLayers - 1]->srv.get() : nullptr,
			VolumetricCloudsEnabled() && texShadowVolume ? texShadowVolume->srv.get() : nullptr,
		};
		auto uav = texApShadow->uav.get();

		/* ---- DISPATCH ---- */
		context->CSSetSamplers(0, 1, &sampler);
		context->CSSetShaderResources(0, (int)srvs.size(), srvs.data());
		context->CSSetShaderResources(98, 1, &directionalShadowLights);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(settings.halfResApShadow ? csShadowAccumHalfRes.get() : csShadowAccum.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::AccumShadow");
		context->Dispatch((resolution[0] + 7u) >> 3, (resolution[1] + 7u) >> 3, 1);
		globals::profiler->EndPass();

		/* ---- RESTORE ---- */
		sampler = nullptr;
		srvs.fill(nullptr);
		directionalShadowLights = nullptr;
		uav = nullptr;

		context->CSSetSamplers(0, 1, &sampler);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, (int)srvs.size(), srvs.data());
		context->CSSetShaderResources(98, 1, &directionalShadowLights);
		context->CSSetShader(nullptr, nullptr, 0);
	}
	state->EndPerfEvent();
}

void PhysicalSky::ModifySky()
{
	auto context = globals::d3d::context;
	// Bound even while disabled: the sky VS reads physSkyData.enabled from it to decide whether to reshape the dome
	CS_ENGINE_READ_MARK(BoundState, BoundState);  // VS b6 and the samplers below
	context->VSGetConstantBuffers(6, 1, originalVSSkyFeatureBuffer.put());
	auto* featureBuffer = globals::state->featureDataCB->CB();
	context->VSSetConstantBuffers(6, 1, &featureBuffer);

	if (!cbData.enabled)
		return;
	context->PSGetSamplers(3, 2, originalPSSamplers);
	auto samplers = std::array{ sampTr.get(), sampSv.get() };
	context->PSSetSamplers(3, static_cast<UINT>(samplers.size()), samplers.data());
}

void PhysicalSky::RestoreSamplers()
{
	auto context = globals::d3d::context;
	auto* featureBuffer = originalVSSkyFeatureBuffer.get();
	context->VSSetConstantBuffers(6, 1, &featureBuffer);
	originalVSSkyFeatureBuffer = nullptr;

	if (!cbData.enabled)
		return;
	context->PSSetSamplers(3, 2, originalPSSamplers);
	for (auto*& sampler : originalPSSamplers) {
		if (sampler)
			sampler->Release();  // balances the reference PSGetSamplers added
		sampler = nullptr;
	}
}

void PhysicalSky::ModifyGrass()
{
	// Grass samples s7 only for volumetric cloud shadows.
	grassSamplerModified = cbData.enabled && cbData.enableVolumetricClouds;
	if (!grassSamplerModified)
		return;
	auto context = globals::d3d::context;
	context->PSGetSamplers(7, 1, originalPSGrassSampler.put());

	auto sampler = sampTileable.get();
	context->PSSetSamplers(7, 1, &sampler);
}

void PhysicalSky::RestoreGrassSampler()
{
	if (!std::exchange(grassSamplerModified, false))
		return;
	auto context = globals::d3d::context;
	auto sampler = originalPSGrassSampler.get();
	context->PSSetSamplers(7, 1, &sampler);
	originalPSGrassSampler = nullptr;
}

void PhysicalSky::ModifyWater()
{
	if (waterSamplerModified)
		RestoreWaterSampler();
	waterSamplerModified = cbData.enabled != 0;
	if (!waterSamplerModified)
		return;
	auto context = globals::d3d::context;
	context->PSGetSamplers(13, 1, originalPSWaterSampler.put());
	auto sampler = sampSv.get();
	context->PSSetSamplers(13, 1, &sampler);
}

void PhysicalSky::HoldWaterSampler()
{
	if (!waterSamplerModified)
		return;
	// The renderer re-binds slots marked modified when it flushes before a draw: drop s13's so ours stays for the batch.
	auto& samplerModifiedBits = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData().PSSamplerModifiedBits;
	originalPSWaterSamplerModifiedBits |= samplerModifiedBits & (1u << 13);
	samplerModifiedBits &= ~(1u << 13);
}

void PhysicalSky::RestoreWaterSampler()
{
	if (!std::exchange(waterSamplerModified, false))
		return;
	auto context = globals::d3d::context;
	auto sampler = originalPSWaterSampler.get();
	context->PSSetSamplers(13, 1, &sampler);
	originalPSWaterSampler = nullptr;
	CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState)->GetRuntimeData().PSSamplerModifiedBits |= originalPSWaterSamplerModifiedBits;
	originalPSWaterSamplerModifiedBits = 0;
}

void PhysicalSky::Hooks::BSSkyShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::physicalSky.ModifySky();
	func(This, Pass, RenderFlags);
}

void PhysicalSky::Hooks::BSSkyShader_RestoreGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::physicalSky.RestoreSamplers();
	func(This, Pass, RenderFlags);
}

void PhysicalSky::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	globals::features::physicalSky.ModifyGrass();
}

void PhysicalSky::Hooks::BSGrassShader_RestoreGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	globals::features::physicalSky.RestoreGrassSampler();
}

void PhysicalSky::Hooks::BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	globals::features::physicalSky.HoldWaterSampler();
}

bool PhysicalSky::Hooks::BSWaterShader_SetupTechnique::thunk(RE::BSShader* This, uint32_t Technique)
{
	const bool ok = func(This, Technique);
	if (ok)
		globals::features::physicalSky.ModifyWater();
	return ok;
}

void PhysicalSky::Hooks::BSWaterShader_RestoreTechnique::thunk(RE::BSShader* This, uint32_t Technique)
{
	globals::features::physicalSky.RestoreWaterSampler();
	func(This, Technique);
}

