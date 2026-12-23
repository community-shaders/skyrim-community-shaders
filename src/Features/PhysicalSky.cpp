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
#include "Features/PhysicalSky/PhysicalSkyInternal.h"
#include "Features/ViewAtmosphere.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "PhysicalSky/MoonTexture.h"
#include "PostProcessing/ColorSpace.h"
#include "PostProcessingMode.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Native.h"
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

using PhysicalSkyDetail::ClampLightColor;
using PhysicalSkyDetail::GetCurrentWorldspaceEditorID;
using PhysicalSkyDetail::GetWorkingLuminance;
using PhysicalSkyDetail::sceneAerosolPicker;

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

	// Transform a float3 color/coefficient by a 3x3 color space matrix stored in a 4x4 Matrix
	float3 TransformColor(const float3& v, const DirectX::SimpleMath::Matrix& m)
	{
		return {
			v.x * m._11 + v.y * m._12 + v.z * m._13,
			v.x * m._21 + v.y * m._22 + v.z * m._23,
			v.x * m._31 + v.y * m._32 + v.z * m._33
		};
	}

	/** @brief Floor on a moon texture channel's mean, relative to its luminance, so a channel the texture lacks cannot blow up its gain. */
	constexpr float kMinDiscChannelShare = 0.01f;
	/** @brief moonDiscRadiance.w modes, matching Sky.hlsl: radiance per texture colour, weather-glare tinted, or the vanilla disc. */
	constexpr float kDiscModeLight = 0.f;
	constexpr float kDiscModeGlare = 1.f;
	constexpr float kDiscModeVanilla = -1.f;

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
}

namespace PhysicalSkyDetail
{
	std::string GetCurrentWorldspaceEditorID()
	{
		auto* worldspace = GetCurrentWorldspace();
		if (!worldspace)
			return {};

		return worldspace->GetFormEditorID();
	}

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

json PhysicalSky::GetSettingMapEntrySchemas() const
{
	return { { "worldspaceWhitelist", WorldspaceInfo{} } };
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
	// Needs Linear Lighting, which only Post Processing mode runs. Interiors run only when forced on.
	const bool enabled = ORGPhysicalSky::On() ? ORGPhysicalSky::FrameValue(settings.enabled) : settings.enabled.Get();
	if (!loaded || !enabled || PostProcessingMode::Get() != PostProcessingMode::Mode::PostProcessing)
		return false;
	const auto& snapshot = Snapshot::Current();
	return settings.forceEnableAllInteriorCells || !snapshot || !snapshot->interior;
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
		atmosphereLutCache.Invalidate();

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
		REX::W32::AsReal(mainTex.texture)->GetDesc(&texDesc);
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
		atmosphereLutCache.Invalidate();
	}
	shaders.Publish();
	if (shaders.Pending())
		atmosphereLutCache.Invalidate();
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
								   csVolCubeReproject && csVolShadowVolume && csVolShadowResample && csCloudShadowMean && csCloudShadowMeanVolcanic && csVolCubemap && csVolCubemapUpper &&
								   csVolAmbientSH && csCloudAmbientReduce);
	bool volumetricShadersOk = !VolumetricCloudsEnabled() ||
	                           (d3d11Programs && ambientShadersOk && reconstructionShadersOk && texCloudBoundary && cloudBoundaryCB && cloudBoundaryIndices && cloudBoundaryBlend && cloudBoundaryRasterizer && cloudBoundaryDepth &&
								   texCloudHeightBounds && texCloudHeightBoundsTiles && texCloudWeatherBounds && cloudAmbientVolumeCB &&
								   // The graph declares the ambient transport volumes, which it makes at setup (EnsureCloudAmbientTransportResources).
								   (!graphClouds || texCloudAmbientSweep) &&
								   texShadowVolumeHistory && cloudReflectionLower &&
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

void PhysicalSky::ResolveSkyReplacement()
{
	ThreadSide::ExpectGame("Physical Sky's storm replacement lookup");
	auto spec = skyReplacementSpec.Load();
	if (spec == resolvedSpec)
		return;
	resolvedSpec = spec;
	if (!spec) {
		skyReplacement.Publish(nullptr);
		return;
	}
	auto resolved = std::make_shared<CloudStormManager::Replacement>(*spec);
	for (const auto formID : spec->referenceIds)
		if (auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(formID))
			resolved->references.push_back(reference);
	skyReplacement.Publish(std::move(resolved));
}

void PhysicalSky::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::physicalSky.loaded)
		return;
	// The culls after this capture (the shadow casters' in the graph modes) read the replacement Reset published.
	globals::features::physicalSky.ResolveSkyReplacement();
	Block block{};
	block.worldspace = GetCurrentWorldspaceEditorID();
	if (const auto* graphicsState = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)) {
		block.screenWidth = graphicsState->screenWidth;
		block.screenHeight = graphicsState->screenHeight;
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
	// The adopted snapshot is Reset's only game input. Lightning and the cloud wind step by the render's game time, so they move
	// between two game updates as the camera does, and a dropped snapshot loses no time.
	const auto& snapshot = Snapshot::Current();
	const Block* frame = Snapshot::CurrentBlock<Block>();
	frameGameDelta = snapshot ? Snapshot::PresentationClock::StepGameTime(gameClock, *snapshot) : 0.0;
	static const std::string noWorldspace;
	const std::string& worldspaceID = frame ? frame->worldspace : noWorldspace;
	if (cloudAmbientWorldspace != worldspaceID) {
		cloudAmbientValid = false;
		cloudAmbientWorldspace = worldspaceID;
	}
	UpdateCloudWind();
	UpdateCloudStorm(worldspaceID);
	const bool volumetricCloudsWanted = IsActive() && VolumetricCloudsEnabled();
	// The graph modes keep the screen targets' wrappers for the session and let the graph drop their memory instead
	// (WantScreenTargets): the wrappers are re-pointed at every adoption, so they must outlive their registrations.
	if (volumetricCloudsWanted) {
		volumetricIdleFrames = 0;
		ORGVolumetricClouds::WantScreenTargets();
	} else if (!ORGVolumetricClouds::On() && texVolTr && ++volumetricIdleFrames > kVolumetricIdleReleaseFrames)
		ReleaseVolumetricScreenResources();
	const bool volumetricCloudsActive = volumetricCloudsWanted && EnsureVolumetricScreenResources();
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
	// runs on the render thread in native, and a cleared value there lit one snapshot with the weather's sunlight.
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
			sky.skyReplacementSpec.Publish(sky.cbData.enabled ? sky.cloudStormManager.CurrentReplacement() : nullptr);
		}
	} publish{ *this, skySync, lightColors };

	auto& linearLighting = globals::features::linearLighting;

	// Sky Sync's results for this snapshot (its update runs game-side, in Sky::Update).
	const auto* skyFrame = Snapshot::CurrentBlock<SkySync::Block>();
	const SkySync::Block skyBlock = skyFrame ? *skyFrame : SkySync::Block{};
	// World-space directions, as Sky Sync's capture computed them.
	const auto sunDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Sun)];
	// What the sky needs besides its toggle, for Atmosphere and Fog's composite (RendersWhenEnabled). Outside Post Processing mode
	// IsActive is false and the shaders get an all-zero sky, so the shared volume must not run either.
	const bool usable = loaded && PostProcessingMode::Get() == PostProcessingMode::Mode::PostProcessing &&
	                    !globals::features::effects11.OwnsFeature(E11Handoff::Feature::PhysicalSky) && ShadersOK() && skySync.loaded &&
	                    skySync.settings.Enabled;
	bool allGood = IsActive() && usable;

	// check worldspace
	bool worldspaceEnabled = false;
	bool inInterior = false;
	// No sky before the first snapshot, as in the main and loading menus and on a flat world map.
	bool menuArtOpen = !frame || snapshot->menus.main || snapshot->menus.loading || (snapshot->menus.map && globals::state->flatWorldMapLoaded);

	std::map<std::string, WorldspaceInfo>::const_iterator worldspaceIt = settings.worldspaceWhitelist.end();
	float zBottom = settings.fallbackZBottom;
	inInterior = snapshot && snapshot->interior;
	if (!worldspaceID.empty()) {
		worldspaceIt = settings.worldspaceWhitelist.find(worldspaceID);
		worldspaceEnabled = worldspaceIt != settings.worldspaceWhitelist.end();
		if (worldspaceEnabled)
			zBottom = worldspaceIt->second.zBottom;
	}
	const bool here = (inInterior ? static_cast<bool>(settings.forceEnableAllInteriorCells) : worldspaceEnabled || settings.enableAllExteriorCells) && !menuArtOpen;
	allGood &= here;
	// Read by Sky Sync's next update: a vanilla interior has no sun direction until it is asked for.
	skySync.interiorCelestialsRequested.store(allGood && inInterior, std::memory_order_relaxed);
	const bool hasSun = sunDir.SqrLength() != 0.0f;
	rendersWhenEnabled = usable && here && hasSun;

	if (!allGood || !hasSun) {
		lightning.Update(*this, worldspaceID, false);
		// Some shader paths read cloud shadow and lightning fields without checking enabled, so clear them all
		cbData = {};
		volMainHistoryValid = false;
		cloudAmbientValid = false;
		return;
	}

	// texDim is the size of the screen targets the passes address their pixels against, frameDim the render area in them. Native
	// mode's world targets are the render size, so the two are the same there.
	float2 res{ static_cast<float>(frame->screenWidth), static_cast<float>(frame->screenHeight) };
	float2 dynres = Util::RenderSize();
	// Before the first render size is adopted, the whole screen.
	if (!dynres.x || !dynres.y)
		dynres = res;
	if (RenderGraph::Frame::Vars::WorldAtRender())
		res = dynres;

	const auto masserDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Masser)];
	const auto secundaDir = skyBlock.rawDirections[static_cast<int>(SkySync::Caster::Secunda)];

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
	// Moonlight never drops below Sky Sync's New Moon Intensity, as the vanilla moonlight it replaces does.
	// A moon with no direction this frame (hidden) lights nothing.
	const float newMoonIntensity = skySync.settings.NewMoonIntensity.Adopted();
	const float newMoonFloor = std::isfinite(newMoonIntensity) ? std::clamp(newMoonIntensity, 0.f, 1.f) : 0.f;
	const float3 masserLight = sRGBToWorkingGamut(settings.masserColor) * std::max(moonPhotometry[0].phase, newMoonFloor);
	const float3 secundaLight = sRGBToWorkingGamut(settings.secundaColor) * std::max(moonPhotometry[1].phase, newMoonFloor);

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
		.masserColor = masserDir.SqrLength() > 0.f ? masserLight : float3(0.f),
		.apTrMix = settings.apTrMix,
		.secundaDir = { secundaDir.x, secundaDir.y, secundaDir.z },
		.secundaColor = secundaDir.SqrLength() > 0.f ? secundaLight : float3(0.f),
		.enabled = allGood,
		.directionalLightEnabled = skyBlock.active,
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

	if (settings.overrideDirLight && skyBlock.active) {
		const float pbrCompensationMult = linearLighting.IsLinearLightingActive() ? 1.0f : RE::NI_PI;  // Colors should match PBR values when not using linear lighting
		auto LightConvFn = [pbrCompensationMult](float3 color) {
			color /= pbrCompensationMult;
			return RE::NiColor(color.x, color.y, color.z);
		};
		// Sky Sync fades between bodies by their own visibility, so a hidden moon keeps its colour here
		lightColors = std::array{
			LightConvFn(cbData.sunlightColor),
			LightConvFn(masserLight),
			LightConvFn(secundaLight)
		};
	}

	// The drawn eye's altitude: the sky is drawn from it, and late look's third-person orbit moves it off the game camera's.
	cbData.zCameraPlanet = Snapshot::FrameCamera::DrawnEye().z - cbData.zBottom + cbData.rPlanet;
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
	cbData.diskAngularRadius = float4{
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
	cbData.dirLightBodyDir = float3{ blend.direction.x, blend.direction.y, blend.direction.z };
	cbData.dirLightDiskIndex = static_cast<uint>(blend.discBody);
	const auto discDir = skyFrame ? skyBlock.directions[static_cast<std::size_t>(blend.discBody)] : RE::NiPoint3{ 0.f, 0.f, 1.f };
	cbData.dirLightDisc = float4{ discDir.x, discDir.y, discDir.z, blend.discWeight };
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

			// Compared member by member with the last frame's copies: nothing is built or serialized unless a value changed.
			const auto& map = settings.cloudMap;
			cloudWeatherChanged = volCloudSettingsKey.Update(map.type, map.texture, map.procedural, map.localTexelSize,
				settings.cloudNoise.skipShapeNoise, settings.cloudNoise.useVoxelNoise, settings.cloudLayer.low, settings.cloudLayer.middle,
				settings.cloudLayer.cirrus, settings.cloudLayer.lighting, cloudStormManager.Revision(), settings.rayMarchRange,
				settings.marchStepScale, globals::features::viewAtmosphere.IsPrepared(), settings.planetRadius, cbData.zBottom);
			if (cloudWeatherChanged) {
				// A continuous weather blend changes values every frame. Keep the
				// accumulated image and transport solution, but refresh weather bounds.
				cloudHeightBoundsDirty = true;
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
			const Block* worldFrame = Snapshot::CurrentBlock<Block>();
			const std::string_view worldspace = worldFrame ? std::string_view(worldFrame->worldspace) : std::string_view{};
			if (volCloudHistoryKey.Update(map.type, map.texture, map.procedural.noise, ndfTexManager.revision,
					settings.cloudNoise.skipShapeNoise, settings.cloudNoise.useVoxelNoise, settings.cloudAmbientSHOnly,
					settings.cloudHalfResTrace, settings.cloudFastReconstruction, settings.cloudLayer.middle.enabled,
					settings.cloudLayer.middle.detailMode, settings.cloudLayer.cirrus.enabled, cloudStormManager.Revision(),
					globals::features::viewAtmosphere.IsPrepared(), settings.planetRadius, cbData.zBottom, worldspace)) {
				volMainHistoryValid = false;
				cloudAmbientValid = false;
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
			volHistoryFrameDim = float2{};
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
			const auto current = ORGVolumetricClouds::CurrentViews(*this);
			std::array<ID3D11ShaderResourceView*, 3> volSrvs = { current[0], current[1], texShadowVolume ? texShadowVolume->srv.get() : nullptr };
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

		if (atmosphereLutCache.Update(PhysicalSkyLut::MakeAtmosphereLutKey(cbData))) {
			// Cached LUTs never self-heal, so bind the constants instead of relying on an earlier pass.
			ID3D11Buffer* sharedBuffers[2]{ state->sharedDataCB->CB(), state->featureDataCB->CB() };
			context->CSSetConstantBuffers(5, 2, sharedBuffers);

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
		}

		// -> sky-view
		uav = texSvLut->uav.get();
		srvs = { texTrLut->srv.get(), texMsLut->srv.get() };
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
			REX::W32::AsReal(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV),
			globals::deferred->GetDirectionalShadowMap(),
			static_cast<ID3D11ShaderResourceView*>(nullptr),
			terrainShadows.IsShadowMapReady() ? terrainShadows.GetShadowHeightSRV() : nullptr,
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

