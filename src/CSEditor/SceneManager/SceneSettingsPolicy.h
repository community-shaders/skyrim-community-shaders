#pragma once

#include <string_view>
#include <vector>

namespace SceneSettingsPolicy
{
	/// Catalog address prefix: feature short name, then setting path segments, then the key.
	/// A bare feature name covers everything the feature exposes.
	using SettingPolicyPath = std::vector<std::string_view>;

	/// Settings that must never be scene-overridden, matched by catalog address prefix.
	inline const std::vector<SettingPolicyPath> kSettingBlacklist = {
		{ "GrassOptimizations" },
		{ "TerrainVariation" },
		{ "ImageBasedLighting", "DisableInWorldMap" },
		{ "ImageBasedLighting", "DisableInLoadingScreen" },
		// Scene presets tune one interior through the Interior* intensities, which multiply these
		{ "InteriorSun", "GlobalDirectionalIntensity" },
		{ "InteriorSun", "GlobalVolumetricIntensity" },
		{ "LinearLighting", "enableACEScg" },
		{ "PhysicalSky", "enableAllExteriorCells" },
		{ "PhysicalSky", "forceEnableAllInteriorCells" },
		{ "PhysicalSky", "fallbackZBottom" },
		{ "PhysicalSky", "planetRadius" },
		{ "PhysicalSky", "atmosphereRadius" },
		{ "PhysicalSky", "halfResApShadow" },
		{ "PhysicalSky", "aerosolType" },
		{ "PhysicalSky", "aerosolLoading" },
		{ "PhysicalSky", "aerosolHumidity" },
		{ "PhysicalSky", "rayMarchRange" },
		{ "PhysicalSky", "shadowVolumeRange" },
		{ "PhysicalSky", "marchStepScale" },
		{ "PhysicalSky", "cloudAmbientSHOnly" },
		{ "PhysicalSky", "cloudHalfResTrace" },
		{ "PhysicalSky", "cloudFastReconstruction" },
		{ "PhysicalSky", "cloudCascadeShadows" },
		{ "PhysicalSky", "cloudNoise" },
		{ "PhysicalSky", "cloudLayer", "cirrus", "uvSize" },
		{ "PhysicalSky", "cloudRelightMix" },
		{ "PhysicalSky", "cloudOriginalMix" },
		{ "PhysicalSky", "silverLiningMix" },
		{ "PhysicalSky", "silverLiningSpread" },
		{ "PhysicalSky", "cloudShadowRemapRange" },
		{ "PhysicalSky", "cloudMap", "type" },
		{ "PhysicalSky", "cloudMap", "localTexelSize" },
		{ "PhysicalSky", "cloudMap", "texture" },
		{ "PhysicalSky", "cloudMap", "procedural", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "local" },
		{ "PhysicalSky", "cloudMap", "procedural", "localMaskPath" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "heightFromCoverage" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "localBlendMode" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "primary", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "secondary", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "coverageGain", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "coverageGain", "exponent" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modeling", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modelingGain", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modelingGain", "exponent" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "heightVariation", "noise" },
		// Feature switch, never a look
		{ "SkySync", "Enabled" },
		// Debug visualisation, never a look
		{ "LightLimitFix", "EnableLightsVisualisation" },
		{ "LightLimitFix", "LightsVisualisationMode" },
		{ "PostProcessing", "Border" },
		// Auto-enabled each frame from its inputs, so a scene value would never be retained.
		{ "PostProcessing", "Composite" },
		{ "PostProcessing", "Depth of Field", "HighlightShape" },
		{ "PostProcessing", "Color Grading and Tone Mapping", "enabled" },
		{ "PostProcessing", "Color Grading and Tone Mapping", "enableTonemap" },
		{ "PostProcessing", "Color Grading and Tone Mapping", "useOpenDrt" },
		{ "PostProcessing", "Color Grading and Tone Mapping", "currentTonemapper" },
		{ "PostProcessing", "Color Grading and Tone Mapping", "tonemapParams" },
		{ "PostProcessing", "Motion Blur", "VelocityScale" },
		// Shader defines: a change recompiles every SSGI compute shader on the render thread.
		{ "ScreenSpaceGI", "ResolutionMode" },
		{ "ScreenSpaceGI", "EnableGI" },
		{ "ScreenSpaceGI", "EnableTemporalDenoiser" },
		{ "ScreenSpaceGI", "EnableExperimentalSpecularGI" },
		// Debug section: backend log verbosity, read only at startup
		{ "Upscaling", "streamlineLogLevel" },
		{ "VolumetricLighting" },
		{ "ViewAtmosphere" },
	};

	inline const std::vector<SettingPolicyPath> kLocationFeatureWhitelist = {
		{ "ExponentialHeightFog" },
		{ "ExtendedHorizon" },
		{ "ImageBasedLighting" },
		{ "InteriorSun", "WindowShadows" },
		{ "InteriorSun", "DetectOpenings" },
		{ "InteriorSun", "TraceOpeningRims" },
		{ "InteriorSun", "MinimumOpeningWidth" },
		{ "InteriorSun", "MaximumOpeningWidth" },
		{ "InteriorSun", "MinimumDepthDrop" },
		{ "InteriorSun", "MinimumRimCoverage" },
		{ "InteriorSun", "InteriorDirectionalIntensity" },
		{ "InteriorSun", "InteriorVolumetricIntensity" },
		{ "LinearLighting" },
		{ "PhysicalSky" },
		{ "PostProcessing" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		// Sky north everywhere; the rest of Sky Sync is in kInteriorFeatureWhitelist.
		{ "SkySync", "OverrideSkyNorth" },
		{ "SkySync", "SkyNorthAngle" },
		{ "SubsurfaceScattering" },
	};

	/// Interior and location scenes may set these, but a location's value applies only while the player is indoors.
	inline const std::vector<SettingPolicyPath> kInteriorFeatureWhitelist = {
		// Indoors the sun path only steers Interior Sun; outdoors a per-location path would jump the sun.
		{ "SkySync" },
	};

	inline const std::vector<SettingPolicyPath> kTimeOfDayFeatureWhitelist = {
		{ "CloudShadows" },
		{ "ExponentialHeightFog" },
		{ "GrassLighting" },
		{ "ImageBasedLighting" },
		{ "PhysicalSky" },
		{ "PostProcessing" },
		{ "ProceduralAurora" },
		{ "ProceduralSun" },
		// Rain visibility wants more by day than at night, and rain rate and gusts differ by weather
		{ "RealRain" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		{ "Skylighting" },
		{ "SubsurfaceScattering" },
		{ "WetnessEffects" },
	};
}
