#include "Feature.h"

#include "CSEditor/SceneManager/SceneManager.h"
#include "FeatureIssues.h"
#include "FeatureVersions.h"
#include "Features/AtmosphericOptics.h"
#include "Features/CSEditor.h"
#include "Features/CloudShadows.h"
#include "Features/DeveloperTools.h"
#include "Features/GraphicsAPI.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedHorizon.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/GrassCollision.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/HDRDisplay.h"
#include "Features/HairSpecular.h"
#include "Features/CameraLatencyFix.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LODBlending.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PhysicalSky.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RealRain.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Skylighting.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/TreeWind.h"
#include "Features/UnifiedWater.h"
#include "Features/Upscaling.h"
#include "Features/ViewAtmosphere.h"
#include "Features/VolumetricLighting.h"
#include "Features/VolumetricShadows.h"
#include "Features/TextureStreaming.h"
#include "Features/VRAMBudget.h"
#include "Features/WaterEffects.h"
#include "Features/WetnessEffects.h"
#include "Features/WindFeature.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Utils/Format.h"
#include "Vram/Attribution.h"

#include "State.h"
#include "TruePBR.h"

#include <algorithm>
#include <unordered_map>

void Feature::Load(json& o_json)
{
	// Convert string to wstring
	auto ini_filename = std::format("{}.ini", GetShortName());
	std::wstring ini_filename_w;
	std::ranges::copy(ini_filename, std::back_inserter(ini_filename_w));
	auto ini_path = L"Data\\Shaders\\Features\\" + ini_filename_w;

	CSimpleIniA ini;
	ini.SetUnicode();
	SI_Error rc = ini.LoadFile(ini_path.c_str());

	if (rc < 0) {
		if (!FeatureIssues::IsObsoleteFeature(GetShortName()))
			logger::info("{} failed to load, feature disabled", ini_filename);
		loaded = false;
		return;
	}

	bool hasError = false;
	std::string errorVersion;
	FeatureIssues::FeatureIssueInfo::IssueType errorType = FeatureIssues::FeatureIssueInfo::IssueType::UNKNOWN;

	if (FeatureIssues::IsObsoleteFeature(GetShortName())) {
		hasError = true;
		errorVersion = "N/A";
		errorType = FeatureIssues::FeatureIssueInfo::IssueType::OBSOLETE;
		failedLoadedMessage = std::format("{} is an obsolete feature that has been removed", GetShortName());
	} else if (auto value = ini.GetValue("Info", "Version")) {
		try {
			REL::Version featureVersion(std::regex_replace(value, std::regex("-"), "."));

			// Check if feature exists in minimal versions
			REL::Version minimalFeatureVersion;
			if (!Feature::IsFeatureKnown(GetShortName(), &minimalFeatureVersion)) {
				hasError = true;
				errorVersion = value;
				errorType = FeatureIssues::FeatureIssueInfo::IssueType::UNKNOWN;
				failedLoadedMessage = std::format("{} {} is an unknown feature not supported by this CS version. This may be a feature from a development branch.", GetShortName(), value);
			} else {
				// Version compatibility check
				bool oldFeature = featureVersion.compare(minimalFeatureVersion) == std::strong_ordering::less;
				bool majorVersionMismatch = featureVersion.major() < minimalFeatureVersion.major();

				if (!oldFeature && !majorVersionMismatch) {
					loaded = true;
					logger::info("{} {} successfully loaded", ini_filename, value);
				} else {
					hasError = true;
					errorVersion = value;
					errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;

					std::string minimalVersionString = Util::GetFormattedVersion(minimalFeatureVersion);

					if (IsCore()) {
						failedLoadedMessage = std::format("This feature is already included as part of the core Community Shaders installation. Uninstall this feature with your mod manager.");
					} else if (majorVersionMismatch) {
						failedLoadedMessage = std::format("{} {} is too old, major version incompatibility detected. Required: {}", GetShortName(), value, minimalVersionString);
					} else {
						failedLoadedMessage = std::format("{} {} is an old feature version, required: {}", GetShortName(), value, minimalVersionString);
					}
				}
			}

			version = value;
		} catch (const std::exception& e) {
			hasError = true;
			errorVersion = value;
			errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;
			failedLoadedMessage = std::format("{} {} has invalid version format: {}", GetShortName(), value, e.what());
		}
	} else {
		hasError = true;
		errorVersion = "unknown";
		errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;

		// Get the minimum required version to include in the error message
		std::string requiredVersion = Feature::GetFeatureRequiredVersion(GetShortName());

		failedLoadedMessage = std::format("The {} file is missing. This feature is not installed! Version required: {}", ini_filename, requiredVersion);
	}

	if (hasError) {
		loaded = false;
		logger::warn("{}", failedLoadedMessage);

		// Guard against empty shortName to prevent bogus filesystem access
		std::string shortName = GetShortName();
		if (!shortName.empty()) {
			FeatureIssues::FeatureFileInfo fileInfo = FeatureIssues::GetFeatureFileInfo(shortName);

			// For version mismatch, also pass the minimum required version
			std::string minimumVersion;
			if (errorType == FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH) {
				minimumVersion = Feature::GetFeatureRequiredVersion(shortName);
			}

			FeatureIssues::AddFeatureIssue(shortName, errorVersion, failedLoadedMessage, errorType, fileInfo, minimumVersion);

		} else {
			logger::error("Feature has empty short name, cannot add to feature issues list");
		}
	} else {
		if (!UsesMainSettings())
			return;

		// No errors, load settings now
		if (o_json[GetName()].is_structured()) {
			logger::info("Loading {} settings", GetName());
			try {
				LoadSettings(o_json[GetName()]);
			} catch (...) {
				// Plain defaults would be saved back as the user's edits, so the layered base is tried first.
				logger::warn("Invalid settings for {}, using its defaults and Baseline packs.", GetName());
				RestoreDefaultSettings();
				if (const auto* base = globals::state->GetFeatureBase(GetName())) {
					try {
						auto baseSettings = *base;
						LoadSettings(baseSettings);
					} catch (...) {
						logger::warn("Invalid Baseline settings for {}, using default.", GetName());
						RestoreDefaultSettings();
					}
				}
			}
		} else {
			logger::info("Loading default settings for {}", GetName());
			RestoreDefaultSettings();
		}
	}
}

void Feature::Save(json& o_json)
{
	if (UsesMainSettings())
		SaveSettings(o_json[GetName()]);
}

/**
 * @brief Provides access to the registry of all known features.
 * @return A constant reference to the vector of all known feature instances.
 */
const std::vector<Feature*>& Feature::GetFeatureList()
{
	static std::vector<Feature*> features = {
		&globals::features::truePBR,
		&globals::features::volumetricShadows,
		&globals::features::grassLighting,
		&globals::features::grassCollision,
		&globals::features::grassOptimizations,
		&globals::features::screenSpaceShadows,
		&globals::features::extendedMaterials,
		&globals::features::wetnessEffects,
		&globals::features::lightLimitFix,
		&globals::features::drawcallLimitFix,
		&globals::features::dynamicCubemaps,
		&globals::features::cloudShadows,
		&globals::features::waterEffects,
		&globals::features::performanceOverlay,
		&globals::features::subsurfaceScattering,
		&globals::features::terrainShadows,
		&globals::features::screenSpaceGI,
		&globals::features::skylighting,
		&globals::features::skySync,
		&globals::features::terrainBlending,
		&globals::features::terrainHelper,
		&globals::features::volumetricLighting,
		&globals::features::viewAtmosphere,
		&globals::features::lodBlending,
		&globals::features::hairSpecular,
		&globals::features::interiorSun,
		&globals::features::proceduralSun,
		&globals::features::terrainVariation,
		&globals::features::ibl,
		&globals::features::extendedTranslucency,
		&globals::features::upscaling,
		&globals::features::developerTools,
		&globals::features::graphicsAPI,
		&globals::features::csEditor,
		&globals::features::sceneManager,
		&globals::features::screenshotFeature,
		&globals::features::linearLighting,
		&globals::features::effects11,
		&globals::features::realRain,
		&globals::features::unifiedWater,
		&globals::features::extendedHorizon,
		&globals::features::cameraLatencyFix,
		&globals::features::treeWind,
		&globals::features::vramBudget,
		&globals::features::textureStreaming,
		&globals::features::wind,
		&globals::features::exponentialHeightFog,
		&globals::features::hdrDisplay,
		&globals::features::physicalSky,
		&globals::features::skin,
		&globals::features::postProcessing,
		&globals::features::proceduralAurora,
		&globals::features::atmosphericOptics
	};

	return features;
}

namespace
{
	/** @brief The features a hook predicate selects, in feature-list order; built once, since opt-in flags are fixed. */
	template <typename Pred>
	std::vector<Feature*> FilterFeatureList(Pred&& a_pred)
	{
		std::vector<Feature*> filtered;
		for (auto* feature : Feature::GetFeatureList())
			if (a_pred(feature))
				filtered.push_back(feature);
		return filtered;
	}
}

void Feature::ApplyDrawHooks()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsDrawHook(); });
	for (auto* feature : features)
		if (feature->loaded)
			feature->OnDraw();
}

bool Feature::ShouldSkipRenderPassForFeatures(const RE::BSRenderPass* a_pass)
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsRenderPassSkipHook(); });
	for (auto* feature : features)
		if (feature->loaded && feature->ShouldSkipRenderPass(a_pass))
			return true;
	return false;
}

Feature* Feature::FindFeatureByShortName(const std::string& shortName)
{
	// GetShortName() returns by value, so index once rather than allocating per feature per call.
	static const auto featuresByShortName = [] {
		std::unordered_map<std::string, Feature*> index;
		for (auto* feature : GetFeatureList())
			index.emplace(feature->GetShortName(), feature);
		return index;
	}();

	const auto it = featuresByShortName.find(shortName);
	return it != featuresByShortName.end() && it->second->loaded ? it->second : nullptr;
}

Feature* Feature::FindAnyFeatureByShortName(const std::string& shortName)
{
	for (auto* feature : GetFeatureList()) {
		if (feature && feature->GetShortName() == shortName)
			return feature;
	}
	return nullptr;
}

std::vector<std::string> Feature::GetLoadedFeatureNames()
{
	std::vector<std::string> names;
	for (auto* feature : GetFeatureList()) {
		if (feature->loaded && feature->IsInMenu())
			names.push_back(feature->GetShortName());
	}
	std::sort(names.begin(), names.end());
	return names;
}

bool Feature::ToggleAtBootSetting()
{
	if (IsAlwaysEnabled())
		return false;
	auto state = globals::state;
	const std::string featureName = GetShortName();
	auto disabled = state->IsFeatureDisabled(featureName);
	state->SetFeatureDisabled(featureName, !disabled);
	state->CheckCoreSettingsChanged();

	return state->IsFeatureDisabled(featureName);  // Return the new state
}

const std::vector<const char*>& Feature::GetVramOwners()
{
	static const std::vector<const char*> owners = [] {
		std::vector<const char*> list;
		for (auto* feature : GetFeatureList())
			list.push_back(Vram::FeatureOwner(feature->GetShortName()));
		return list;
	}();
	return owners;
}

const char* Feature::GetVramOwner()
{
	// A listed feature's owner from the table made once; others are cached outside the class (a member would change every
	// feature's layout and padding).
	const auto& features = GetFeatureList();
	if (const auto it = std::ranges::find(features, this); it != features.end())
		return GetVramOwners()[static_cast<std::size_t>(it - features.begin())];
	static std::shared_mutex mutex;
	static std::unordered_map<const Feature*, const char*> owners;
	{
		std::shared_lock lock(mutex);
		if (const auto it = owners.find(this); it != owners.end())
			return it->second;
	}
	const char* owner = Vram::FeatureOwner(GetShortName());
	std::unique_lock lock(mutex);
	return owners.emplace(this, owner).first->second;
}

void Feature::DrawUnloadedUI()
{
	// Prioritize detailed failure message if available
	if (!failedLoadedMessage.empty()) {
		// Use error color for all failure messages
		auto& themeSettings = Menu::GetSingleton()->GetTheme();
		ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", failedLoadedMessage.c_str());
		return;
	}

	// Fallback: Always show missing file message when no specific failure message exists
	auto& themeSettings = Menu::GetSingleton()->GetTheme();
	auto ini_filename = std::format("{}.ini", GetShortName());
	// Get the minimum required version to include in the error message
	std::string requiredVersion = Feature::GetFeatureRequiredVersion(GetShortName());

	auto missingFileMessage = std::format("The {} file is missing. This feature is not installed! Version required: {}", ini_filename, requiredVersion);
	ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", missingFileMessage.c_str());

	// Also show feature summary if available
	auto [description, keyFeatures] = GetFeatureSummary();
	if (!description.empty()) {
		ImGui::Spacing();
		ImGui::TextWrapped("%s", description.c_str());
	}

	if (!keyFeatures.empty()) {
		if (description.empty()) {
			ImGui::Spacing();
		}
		ImGui::TextWrapped("%s", T("feature.key_features", "Key features:"));
		for (const auto& feature : keyFeatures) {
			ImGui::BulletText("%s", feature.c_str());
		}
	}
}

std::string Feature::GetFeatureRequiredVersion(const std::string& shortName)
{
	if (shortName.empty()) {
		return "unknown";
	}
	auto iter = FeatureVersions::FEATURE_MINIMAL_VERSIONS.find(shortName);
	if (iter != FeatureVersions::FEATURE_MINIMAL_VERSIONS.end()) {
		return Util::GetFormattedVersion(iter->second);
	}

	return "unknown";
}

std::string Feature::CurrentShortName(const std::string& shortName)
{
	static const auto currentByLegacy = [] {
		std::unordered_map<std::string, std::string> index;
		for (auto* feature : GetFeatureList())
			if (auto legacy = feature->GetLegacyNames(); !legacy.shortName.empty())
				index.emplace(std::move(legacy.shortName), feature->GetShortName());
		return index;
	}();

	const auto it = currentByLegacy.find(shortName);
	return it != currentByLegacy.end() ? it->second : shortName;
}

bool Feature::IsFeatureKnown(const std::string& shortName, REL::Version* outVersion)
{
	if (shortName.empty()) {
		return false;
	}

	auto iter = FeatureVersions::FEATURE_MINIMAL_VERSIONS.find(shortName);
	if (iter != FeatureVersions::FEATURE_MINIMAL_VERSIONS.end()) {
		if (outVersion) {
			*outVersion = iter->second;
		}
		return true;
	}

	return false;
}
