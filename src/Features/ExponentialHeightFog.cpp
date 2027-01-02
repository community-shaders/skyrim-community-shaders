#include "ExponentialHeightFog.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "Features/ExponentialHeightFog/ExponentialHeightFogPasses.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/Skylighting.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/Frame/Declare.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GpuBlock.h"

#define I18N_KEY_PREFIX "feature.exp_height_fog."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExponentialHeightFog::Settings,
	enabled,
	useDynamicCubemaps,
	startDistance,
	fogHeight,
	fogHeightFalloff,
	fogDensity,
	fogHeight2,
	fogHeightFalloff2,
	fogDensity2,
	directionalInscatteringMultiplier,
	directionalInscatteringAnisotropy,
	useSkyIBL,
	inscatteringTint,
	cubemapMipLevel,
	sunlightAttenuationAmount,
	respectVanillaFogFade,
	disableVanillaFog,
	fogInscatteringColor,
	originalFogColorAmount,
	originalFogColorOverride,
	volumetricFogEnabled,
	volumetricFogStartDistance,
	volumetricFogNearFadeInDistance,
	volumetricFogExtinctionScale,
	volumetricFogScatteringDistribution,
	volumetricFogAlbedo,
	volumetricFogEmissive,
	volumetricDirectionalScatteringIntensity,
	volumetricSkyLightingIntensity,
	volumetricFogNoiseScale,
	volumetricFogNoiseThreshold,
	volumetricFogNoiseVelocity,
	volumetricLocalLightScatteringIntensity)

namespace
{
	float Halton(uint32_t a_index, uint32_t a_base)
	{
		float result = 0.0f;
		float invBase = 1.0f / static_cast<float>(a_base);
		float fraction = invBase;
		while (a_index > 0) {
			result += static_cast<float>(a_index % a_base) * fraction;
			a_index /= a_base;
			fraction *= invBase;
		}
		return result;
	}
}

ExponentialHeightFog::ExponentialHeightFog()
{
	CS_BIND_SETTINGS("ExponentialHeightFog", settings, enabled, volumetricFogEnabled, useSkyIBL, useDynamicCubemaps, fogDensity, fogDensity2,
		volumetricFogExtinctionScale);
}

void ExponentialHeightFog::RestoreDefaultSettings()
{
	settings = {};
	disableInWorldMap = kDefaultDisableInWorldMap;
}

void ExponentialHeightFog::LoadSettings(json& o_json)
{
	settings = o_json;
	disableInWorldMap = o_json.value("disableInWorldMap", kDefaultDisableInWorldMap);
}

void ExponentialHeightFog::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["disableInWorldMap"] = disableInWorldMap;
}

namespace
{
	using FogCpu = ExponentialHeightFog::Settings;
	using FogGpu = ExponentialHeightFog::GpuSettings;

	// Every GPU field comes from the setting of the same name.
	using FogGpuBlock = CS::GpuBlock<FogGpu,
		CS::GpuField<&FogCpu::enabled, &FogGpu::enabled>,
		CS::GpuField<&FogCpu::useDynamicCubemaps, &FogGpu::useDynamicCubemaps>,
		CS::GpuField<&FogCpu::startDistance, &FogGpu::startDistance>,
		CS::GpuField<&FogCpu::fogHeight, &FogGpu::fogHeight>,
		CS::GpuField<&FogCpu::fogHeightFalloff, &FogGpu::fogHeightFalloff>,
		CS::GpuField<&FogCpu::fogDensity, &FogGpu::fogDensity>,
		CS::GpuField<&FogCpu::fogHeight2, &FogGpu::fogHeight2>,
		CS::GpuField<&FogCpu::fogHeightFalloff2, &FogGpu::fogHeightFalloff2>,
		CS::GpuField<&FogCpu::fogDensity2, &FogGpu::fogDensity2>,
		CS::GpuField<&FogCpu::directionalInscatteringMultiplier, &FogGpu::directionalInscatteringMultiplier>,
		CS::GpuField<&FogCpu::directionalInscatteringAnisotropy, &FogGpu::directionalInscatteringAnisotropy>,
		CS::GpuField<&FogCpu::useSkyIBL, &FogGpu::useSkyIBL>,
		CS::GpuColour<&FogCpu::inscatteringTint, &FogGpu::inscatteringTint>,
		CS::GpuField<&FogCpu::cubemapMipLevel, &FogGpu::cubemapMipLevel>,
		CS::GpuField<&FogCpu::sunlightAttenuationAmount, &FogGpu::sunlightAttenuationAmount>,
		CS::GpuField<&FogCpu::respectVanillaFogFade, &FogGpu::respectVanillaFogFade>,
		CS::GpuField<&FogCpu::disableVanillaFog, &FogGpu::disableVanillaFog>,
		CS::GpuColour<&FogCpu::fogInscatteringColor, &FogGpu::fogInscatteringColor>,
		CS::GpuField<&FogCpu::originalFogColorAmount, &FogGpu::originalFogColorAmount>,
		CS::GpuField<&FogCpu::volumetricFogEnabled, &FogGpu::volumetricFogEnabled>,
		CS::GpuField<&FogCpu::volumetricFogStartDistance, &FogGpu::volumetricFogStartDistance>,
		CS::GpuField<&FogCpu::volumetricFogNearFadeInDistance, &FogGpu::volumetricFogNearFadeInDistance>,
		CS::GpuColour<&FogCpu::volumetricFogAlbedo, &FogGpu::volumetricFogAlbedo>,
		CS::GpuColour<&FogCpu::volumetricFogEmissive, &FogGpu::volumetricFogEmissive>,
		CS::GpuField<&FogCpu::volumetricDirectionalScatteringIntensity, &FogGpu::volumetricDirectionalScatteringIntensity>,
		CS::GpuField<&FogCpu::volumetricSkyLightingIntensity, &FogGpu::volumetricSkyLightingIntensity>,
		CS::GpuField<&FogCpu::volumetricFogScatteringDistribution, &FogGpu::volumetricFogScatteringDistribution>,
		CS::GpuField<&FogCpu::volumetricFogExtinctionScale, &FogGpu::volumetricFogExtinctionScale>,
		CS::GpuField<&FogCpu::volumetricLocalLightScatteringIntensity, &FogGpu::volumetricLocalLightScatteringIntensity>,
		CS::GpuField<&FogCpu::volumetricFogNoiseScale, &FogGpu::volumetricFogNoiseScale>,
		CS::GpuField<&FogCpu::volumetricFogNoiseThreshold, &FogGpu::volumetricFogNoiseThreshold>,
		CS::GpuField<&FogCpu::volumetricFogNoiseVelocity, &FogGpu::volumetricFogNoiseVelocity>,
		CS::GpuColour<&FogCpu::originalFogColorOverride, &FogGpu::originalFogColorOverride>>;
	static_assert(FogGpuBlock::kMappedBytes == sizeof(FogGpu) - sizeof(FogGpu::pad3) - sizeof(FogGpu::pad0), "a fog constant has no entry in the map");
}

ExponentialHeightFog::GpuSettings ExponentialHeightFog::GetCommonBufferData() const
{
	GpuSettings data = FogGpuBlock::Fill(settings, [](float* a_colour) { globals::features::linearLighting.SRGBToWorking(a_colour); });
	data.volumetricDirectionalScatteringIntensity *= globals::features::interiorSun.GetVolumetricIntensity();

	// Shaders gate every fog draw on `enabled`; the volumetric prepass is not gated by it
	if (IsSuppressed() || IsHiddenInWorldMap())
		data.enabled = 0;
	// Where IBL is off for the scene, its sky SH still holds the last scene that had it.
	if (globals::features::ibl.IsDisabledForCurrentScene())
		data.useSkyIBL = 0;
	// The shaders read the volumes only once a run wrote the bound versions.
	// While Atmosphere and Fog's shared volume replaces the volumes, the switch stays: that volume scatters the fog
	// volumetrically only with it on.
	const auto& fogPasses = ExponentialHeightFogPasses::Get();
	if (fogPasses.IsActive() && !fogPasses.Readable() && !ViewAtmospherePasses::Get().SharedVolumeActive())
		data.volumetricFogEnabled = 0;
	return data;
}

bool ExponentialHeightFog::IsSuppressed() const
{
	// The flat world map keeps its vanilla fog; the 3D map runs on the scene kept from before it opened
	return globals::features::effects11.OwnsFeature(E11Handoff::Feature::HeightFog) || globals::state->IsFlatWorldMapOpen();
}

bool ExponentialHeightFog::IsHiddenInWorldMap() const
{
	return disableInWorldMap && globals::state->isMapMenuOpen;
}

void ExponentialHeightFog::DrawSettings()
{
	const bool managedByEffects11 = globals::features::effects11.OwnsFeature(E11Handoff::Feature::HeightFog);
	const Util::LockedSection enbLock(managedByEffects11,
		T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
	Util::DefaultsWhileActive<Settings> shownSettings(settings, managedByEffects11);
	auto& settings = shownSettings.Shown();  // hides the member, which the page must not touch while it is managed

	Util::Checkbox(T(TKEY("enable_exp_height_fog"), "Enable Exponential Height Fog"), settings.enabled);
	ImGui::Checkbox(T(TKEY("disable_in_world_map"), "Disable in World Map"), &disableInWorldMap);
	Util::HoverTip(T(TKEY("disable_in_world_map_tooltip"), "Does not draw height fog while the world map is open. The volumetric fog keeps accumulating in the background, so it is already settled when the map closes."));
	ImGui::SliderFloat(T(TKEY("start_distance"), "Start Distance"), &settings.startDistance, 0.0f, 100000.0f, "%.1f");
	Util::HoverTip(T(TKEY("start_distance_tooltip"), "Distance from the camera, in game units, before which no height fog accumulates. Keeps nearby objects clear."));
	ImGui::SliderFloat(T(TKEY("fog_height"), "Fog Height"), &settings.fogHeight, -22000.0f, 22000.0f, "%.1f");
	Util::HoverTip(T(TKEY("fog_height_tooltip"), "World height, in game units, where the fog has its full Fog Density. It thins out above this height and stays at full density below it."));
	ImGui::SliderFloat(T(TKEY("fog_height_falloff"), "Fog Height Falloff"), &settings.fogHeightFalloff, 0.001f, 2.0f, "%.3f");
	Util::HoverTip(T(TKEY("fog_height_falloff_tooltip"), "How quickly the fog thins with height: density halves every 1000 / falloff game units above Fog Height. Higher values give a shallower, ground-hugging layer."));
	ImGui::ColorEdit4(T(TKEY("fog_inscattering_color"), "Fog Inscattering Color"), (float*)&settings.fogInscatteringColor);
	Util::HoverTip(T(TKEY("fog_inscattering_color_tooltip"), "Base color of light scattered toward the camera by the fog. Alpha is its intensity."));
	ImGui::SliderFloat(T(TKEY("original_fog_color_amount"), "Original Fog Color Amount"), &settings.originalFogColorAmount, 0.0f, 1.0f, "%.2f");
	Util::HoverTip(T(TKEY("original_fog_color_amount_tooltip"), "How much of the weather's vanilla fog color is added to the fog color, so the fog follows weather and time of day."));
	ImGui::ColorEdit4(T(TKEY("original_fog_color_override"), "Original Fog Color Override"), (float*)&settings.originalFogColorOverride);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("original_fog_color_override_tooltip"),
							  "Replaces the weather's fog colour used by Original Fog Color Amount.\n"
							  "Alpha blends from the weather colour (0) to this colour (1)."));
	}
	Util::SliderFloat(T(TKEY("fog_density"), "Fog Density"), settings.fogDensity, 0.0f, 1.0f, "%.3f");
	Util::HoverTip(T(TKEY("fog_density_tooltip"), "Thickness of the fog at Fog Height. Higher values hide distant terrain sooner."));
	if (ImGui::TreeNode(T(TKEY("second_fog_layer"), "Second Fog Layer"))) {
		const auto secondLayerTip = [] {
			Util::HoverTip(T(TKEY("second_fog_layer_tooltip"),
				"Adds a second stacked exponential height fog layer with its own base height, density and height falloff.\n"
				"The two line integrals are summed.\n"
				"Use it for high-altitude haze above the ground layer or a distinct low-lying ground fog."));
		};
		ImGui::SliderFloat(T(TKEY("fog_height_2"), "Fog Height 2"), &settings.fogHeight2, -22000.0f, 22000.0f, "%.1f");
		secondLayerTip();
		ImGui::SliderFloat(T(TKEY("fog_height_falloff_2"), "Fog Height Falloff 2"), &settings.fogHeightFalloff2, 0.001f, 2.0f, "%.3f");
		secondLayerTip();
		Util::SliderFloat(T(TKEY("fog_density_2"), "Fog Density 2"), settings.fogDensity2, 0.0f, 1.0f, "%.3f");
		secondLayerTip();
		ImGui::TreePop();
	}
	ImGui::SliderFloat(T(TKEY("dir_inscattering_mul"), "Directional Light Inscattering Multiplier"), &settings.directionalInscatteringMultiplier, 0.0f, 10.0f, "%.2f");
	Util::HoverTip(T(TKEY("dir_inscattering_mul_tooltip"), "Strength of the sun or moon light scattered by the fog, which brightens the fog toward the light. 0 disables it."));
	ImGui::SliderFloat(T(TKEY("sunlight_attenuation"), "Sunlight Attenuation Amount"), &settings.sunlightAttenuationAmount, 0.0f, 1.0f, "%.2f");
	Util::HoverTip(T(TKEY("sunlight_attenuation_tooltip"), "How much the fog dims sunlight reaching surfaces inside it. Low-lying objects in dense fog receive less direct light."));
	ImGui::SliderFloat(T(TKEY("dir_inscattering_anisotropy"), "Directional Light Inscattering Anisotropy"), &settings.directionalInscatteringAnisotropy, -0.99f, 0.99f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("dir_inscattering_anisotropy_tooltip"),
							  "Controls the asymmetry of inscattering via the Henyey-Greenstein phase function.\n"
							  "Positive values produce forward scattering (glow around sun).\n"
							  "Zero is isotropic. Negative values produce back scattering."));
	}
	ImGui::Checkbox(T(TKEY("disable_vanilla_fog"), "Disable Vanilla Fog"), (bool*)&settings.disableVanillaFog);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("disable_vanilla_fog_tooltip"), "Disables the vanilla fog entirely. Only exponential height fog will be applied."));
	}
	ImGui::Checkbox(T(TKEY("apply_vanilla_fade"), "Apply Vanilla Fade"), (bool*)&settings.respectVanillaFogFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("apply_vanilla_fade_tooltip"), "Applies vanilla fade brightness to exponential height fog."));
	}
	Util::Checkbox(T(TKEY("use_sky_ibl"), "Use Sky IBL for Exterior Inscattering"), settings.useSkyIBL);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_sky_ibl_tooltip"), "Adds the sky IBL color to the fog inscattering in exteriors. Requires the Image Based Lighting feature."));
	}
	Util::Checkbox(T(TKEY("use_dynamic_cubemaps"), "Use Dynamic Cubemaps for Interior Inscattering"), settings.useDynamicCubemaps);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_dynamic_cubemaps_tooltip"), "Adds the dynamic environment cubemap color to the fog inscattering in interiors."));
	}
	ImGui::ColorEdit4(T(TKEY("inscattering_cubemap_tint"), "Inscattering Cubemap Tint"), (float*)&settings.inscatteringTint);
	Util::HoverTip(T(TKEY("inscattering_cubemap_tint_tooltip"), "Tint applied to the sky IBL or dynamic cubemap light added to the fog. Alpha is its intensity."));
	ImGui::SliderFloat(T(TKEY("cubemap_mip_level"), "Cubemap Mip Level"), &settings.cubemapMipLevel, 1.0f, 8.0f, "%.1f");
	Util::HoverTip(T(TKEY("cubemap_mip_level_tooltip"), "Leans the color sample toward overhead, straight up at 8. In interiors with dynamic cubemaps it also blurs the color."));

	ImGui::TextWrapped("%s", T("feature.view_atmosphere.quality_location", "Grid quality and temporal sampling are configured in Atmosphere and Fog."));
	ImGui::SeparatorText(T(TKEY("volumetric_fog"), "Volumetric Fog"));
	Util::Checkbox(T(TKEY("enable_volumetric_fog"), "Enable Volumetric Fog"), settings.volumetricFogEnabled);
	Util::HoverTip(T(TKEY("enable_volumetric_fog_tooltip"), "Renders nearby fog in a 3D volume so it is shadowed and lit by the sun, sky and local lights, giving light shafts. Beyond the volume the regular height fog continues."));
	if (settings.volumetricFogEnabled) {
		ImGui::SliderFloat(T(TKEY("volumetric_start_distance"), "Volumetric Start Distance"), &settings.volumetricFogStartDistance, 0.0f, 20000.0f, "%.0f");
		ImGui::SliderFloat(T(TKEY("near_fade_in_distance"), "Near Fade In Distance"), &settings.volumetricFogNearFadeInDistance, 0.0f, 20000.0f, "%.0f");
		Util::HoverTip(T(TKEY("near_fade_in_distance_tooltip"), "Distance over which volumetric fog fades in from where it begins, so it does not start as a hard wall."));
		if (ImGui::TreeNode(T(TKEY("volumetric_noise"), "Volumetric Noise"))) {
			const auto volumetricNoiseTip = [] {
				Util::HoverTip(T(TKEY("volumetric_noise_tooltip"),
					"Modulates the volumetric fog density with a 3D value noise field.\n"
					"Noise Scale: spatial frequency of the fog clumps (0 = disabled).\n"
					"Noise Threshold: soft cutoff that carves clumps out of the noise.\n"
					"Noise Velocity: animation drift of the noise field, scaled by time."));
			};
			ImGui::SliderFloat(T(TKEY("volumetric_noise_scale"), "Noise Scale"), &settings.volumetricFogNoiseScale, 0.0f, 0.01f, "%.6f");
			volumetricNoiseTip();
			ImGui::SliderFloat(T(TKEY("volumetric_noise_threshold"), "Noise Threshold"), &settings.volumetricFogNoiseThreshold, 0.0f, 1.0f, "%.2f");
			volumetricNoiseTip();
			ImGui::SliderFloat3(T(TKEY("volumetric_noise_velocity"), "Noise Velocity"), &settings.volumetricFogNoiseVelocity.x, -1.0f, 1.0f, "%.3f");
			volumetricNoiseTip();
			ImGui::TreePop();
		}
		Util::SliderFloat(T(TKEY("volumetric_extinction_scale"), "Volumetric Extinction Scale"), settings.volumetricFogExtinctionScale, 0.0f, 10.0f, "%.2f");
		Util::HoverTip(T(TKEY("volumetric_extinction_scale_tooltip"), "Multiplies the height fog's density inside the volumetric range. Higher values make nearby fog thicker and its light shafts stronger."));
		ImGui::SliderFloat(T(TKEY("volumetric_scattering_distribution"), "Volumetric Scattering Distribution"), &settings.volumetricFogScatteringDistribution, -0.9f, 0.9f, "%.2f");
		Util::HoverTip(T(TKEY("volumetric_scattering_distribution_tooltip"), "Henyey-Greenstein asymmetry of the volumetric fog. Positive values brighten fog looking toward lights; negative values brighten it looking away; 0 is even."));
		ImGui::ColorEdit4(T(TKEY("volumetric_albedo"), "Volumetric Albedo"), (float*)&settings.volumetricFogAlbedo);
		Util::HoverTip(T(TKEY("volumetric_albedo_tooltip"), "Color and fraction of light the fog scatters rather than absorbs. Alpha scales it; darker values give a dimmer, smokier fog."));
		ImGui::ColorEdit4(T(TKEY("volumetric_emissive"), "Volumetric Emissive"), (float*)&settings.volumetricFogEmissive);
		Util::HoverTip(T(TKEY("volumetric_emissive_tooltip"), "Light the fog emits on its own, independent of any light source. Alpha is its intensity."));
		ImGui::SliderFloat(T(TKEY("directional_scattering_intensity"), "Directional Scattering Intensity"), &settings.volumetricDirectionalScatteringIntensity, 0.0f, 10.0f, "%.2f");
		Util::HoverTip(T(TKEY("directional_scattering_intensity_tooltip"), "Strength of sun and moon light scattered by the volumetric fog, which forms the shadowed light shafts."));
		ImGui::SliderFloat(T(TKEY("sky_lighting_scattering_intensity"), "Sky Lighting Scattering Intensity"), &settings.volumetricSkyLightingIntensity, 0.0f, 10.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("local_light_scattering_intensity"), "Local Light Scattering Intensity"), &settings.volumetricLocalLightScatteringIntensity, 0.0f, 10.0f, "%.2f");
		Util::HoverTip(T(TKEY("local_light_scattering_intensity_tooltip"), "Strength of local light scattered by the volumetric fog, giving halos around torches, lamps and other light sources."));
	}
}

D3D11_SAMPLER_DESC ExponentialHeightFog::ShadowSamplerDesc()
{
	D3D11_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MinLOD = 0;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	return samplerDesc;
}

void ExponentialHeightFog::SetupResources()
{
	ExponentialHeightFogPasses::Get().Setup();
}

ExponentialHeightFog::GridSizes ExponentialHeightFog::GridSizesFor(float2 a_size, uint32_t a_nearPixelSize, uint32_t a_nearSlices, uint32_t a_middlePixelSize,
	uint32_t a_middleSlices)
{
	uint32_t pixelSize = std::clamp(a_nearPixelSize, 4u, 64u);
	const uint32_t gridZ = std::clamp(a_nearSlices, 16u, 160u);
	uint32_t farPixelSize = std::clamp(a_middlePixelSize, 4u, 64u);
	const uint32_t farGridZ = std::clamp(a_middleSlices, 16u, 160u);
	const float2 renderSize = a_size;

	auto getGridSize = [&renderSize](uint32_t a_pixelSize, uint32_t a_gridZ) {
		return DirectX::XMUINT4{
			std::max(1u, static_cast<uint32_t>(std::ceil(renderSize.x / static_cast<float>(a_pixelSize)))),
			std::max(1u, static_cast<uint32_t>(std::ceil(renderSize.y / static_cast<float>(a_pixelSize)))),
			a_gridZ,
			0u
		};
	};
	DirectX::XMUINT4 gridSize = getGridSize(pixelSize, gridZ);

	constexpr uint64_t maxVolumeVoxels = 16ull * 1024ull * 1024ull;
	while (pixelSize < 64u &&
		   static_cast<uint64_t>(gridSize.x) * gridSize.y * gridSize.z > maxVolumeVoxels) {
		pixelSize++;
		gridSize = getGridSize(pixelSize, gridZ);
	}

	// The far volume must be coarser than the near volume.
	farPixelSize = std::max(farPixelSize, pixelSize);
	DirectX::XMUINT4 farGridSize = getGridSize(farPixelSize, farGridZ);
	while (farPixelSize < 64u &&
		   static_cast<uint64_t>(farGridSize.x) * farGridSize.y * farGridSize.z > maxVolumeVoxels / 4ull) {
		farPixelSize++;
		farGridSize = getGridSize(farPixelSize, farGridZ);
	}

	GridSizes sizes;
	sizes.nearSize = gridSize;
	sizes.farSize = farGridSize;
	// From 8-pixel cells up, one thread group per cell reduces the cell's depth footprint in parallel.
	sizes.nearGroupReduce = std::clamp(a_nearPixelSize, 4u, 64u) >= 8;
	sizes.farGroupReduce = sizes.nearGroupReduce || std::clamp(a_middlePixelSize, 4u, 64u) >= 8;
	return sizes;
}

ExponentialHeightFog::LightInputs ExponentialHeightFog::ReadLightInputs(bool a_localLights)
{
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	auto& ibl = globals::features::ibl;
	auto& lights = globals::features::lightLimitFix;
	LightInputs inputs;
	if (Deferred::Sun().map)
		inputs.flags |= kFogDirectionalShadowMap;
	if (ibl.loaded && adopted.Get(ibl.settings.EnableIBL) != 0 && !ibl.IsDisabledForCurrentScene())
		inputs.flags |= kFogIBL;
	if (globals::features::skylighting.loaded)
		inputs.flags |= kFogSkylighting;
	if (!a_localLights || !lights.loaded)
		return inputs;
	inputs.flags |= kFogLocalLights;
	if (lights.IsLocalShadowCacheActive())
		inputs.flags |= kFogLocalShadowCache;
	// Once the engine has made the maps.
	if (adopted.Get(RenderGraph::Frame::Vars::EngineShadowMap()).size.width != 0) {
		inputs.flags |= kFogEngineLocalShadows;
		inputs.engineShadows = lights.DrawnShadowLights();
	}
	return inputs;
}

ExponentialHeightFog::VolumeDepths ExponentialHeightFog::DepthsNow() const
{
	// The near volume spans [start, nearEnd] at full resolution; the far one continues to farEnd at quarter lattice.
	const auto& quality = globals::features::viewAtmosphere.settings;
	const double start = std::max(static_cast<double>(Util::GetCameraData().y), static_cast<double>(std::max(settings.volumetricFogStartDistance, 0.0f)));
	const double farEnd = std::max(start + 1.0, static_cast<double>(std::max(quality.localRange, settings.volumetricFogStartDistance + 1.0f)));
	return { start, std::min(std::max(static_cast<double>(std::max(quality.nearRange, 0.0f)), start + 1.0), farEnd), farEnd };
}

ExponentialHeightFog::VolumetricFogCB ExponentialHeightFog::BuildConstants(const ConstantInputs& a_inputs) const
{
	const auto& quality = globals::features::viewAtmosphere.settings;
	const auto& gridSize = a_inputs.nearSize;
	const auto& farGridSize = a_inputs.farSize;
	const auto depths = DepthsNow();

	auto computeGridZParams = [](double a_nearPlane, double a_farPlane, uint32_t a_gridZ, float a_distributionScale) {
		constexpr double kNearOffset = 0.095 * 100.0;
		// The offset must stay inside the slab: a fog start at or past Near Grid End leaves a 1-unit near slab.
		const double nearWithOffset = a_nearPlane + std::min(kNearOffset, 0.5 * (a_farPlane - a_nearPlane));
		const double depthDistributionScale = std::max(static_cast<double>(a_distributionScale), static_cast<double>(a_gridZ) / 120.0);
		const double farExp = std::exp2(std::min(static_cast<double>(a_gridZ) / depthDistributionScale, 120.0));
		const double gridZOffset = (a_farPlane - nearWithOffset * farExp) / (a_farPlane - nearWithOffset);
		const double gridZScale = (1.0 - gridZOffset) / nearWithOffset;
		return DirectX::XMFLOAT4{
			static_cast<float>(gridZScale),
			static_cast<float>(gridZOffset),
			static_cast<float>(depthDistributionScale),
			0.0f
		};
	};

	const uint32_t sharedFlags = kFogConservativeDepth | a_inputs.lightFlags;

	VolumetricFogCB cb{};
	cb.gridSizeAndFlags = {
		gridSize.x,
		gridSize.y,
		gridSize.z,
		sharedFlags | (a_inputs.historyValid ? kFogPrevConservativeDepth : 0u)
	};
	cb.invGridSizeAndNearFade = float4{
		1.0f / static_cast<float>(gridSize.x),
		1.0f / static_cast<float>(gridSize.y),
		1.0f / static_cast<float>(gridSize.z),
		settings.volumetricFogNearFadeInDistance > 0.0f ? 1.0f / settings.volumetricFogNearFadeInDistance : 100000000.0f
	};
	cb.gridZParams = computeGridZParams(depths.start, depths.nearEnd, gridSize.z, quality.depthDistribution);

	cb.farGridSizeAndFlags = {
		farGridSize.x,
		farGridSize.y,
		farGridSize.z,
		sharedFlags | (a_inputs.historyValidFar ? kFogPrevConservativeDepth : 0u)
	};
	cb.farInvGridSizeAndNearFade = float4{
		1.0f / static_cast<float>(farGridSize.x),
		1.0f / static_cast<float>(farGridSize.y),
		1.0f / static_cast<float>(farGridSize.z),
		settings.volumetricFogNearFadeInDistance > 0.0f ? 1.0f / settings.volumetricFogNearFadeInDistance : 100000000.0f
	};
	cb.farGridZParams = computeGridZParams(depths.nearEnd, depths.farEnd, farGridSize.z, quality.depthDistribution);

	cb.clipToWorld = Snapshot::FrameCamera::Main().GetCameraViewProjUnjittered().Invert();

	for (uint32_t i = 0; i < std::size(cb.frameJitterOffsets); i++) {
		const uint32_t temporalFrame = (globals::state->frameCount - i) & 1023u;
		cb.frameJitterOffsets[i] = float4{
			a_inputs.temporal ? Halton(temporalFrame, 2) : 0.5f,
			a_inputs.temporal ? Halton(temporalFrame, 3) : 0.5f,
			a_inputs.temporal ? Halton(temporalFrame, 5) : 0.5f,
			0.0f
		};
	}
	cb.historyParameters = float4{
		a_inputs.historyValid ? std::clamp(quality.historyWeight, 0.0f, 0.99f) : 0.0f,
		static_cast<float>(std::clamp(quality.historyMissSamples, 1u, 16u)),
		a_inputs.historyValidFar ? std::clamp(quality.historyWeight, 0.0f, 0.99f) : 0.0f,
		0.0f
	};
	cb.jitterParameters = float4{
		a_inputs.temporal ? std::max(quality.sampleJitter, 0.0f) : 0.0f,
		static_cast<float>(globals::state->frameCount % 8u),
		0.0f,
		0.0f
	};
	return cb;
}

#undef I18N_KEY_PREFIX
