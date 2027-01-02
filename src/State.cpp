#include "State.h"
#include "RenderGraph/Frame/Variables.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <cmath>
#include <codecvt>
#include <unordered_set>

#include <pystring/pystring.h>

#include "BaselineManager.h"
#include "CSEditor/SceneManager/SceneManager.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Deferred.h"
#include "Diagnostics/Sections/Sections.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "FeatureIssues.h"
#include "Features/CSEditor.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/HDRDisplay.h"
#include "Features/InteriorSun.h"
#include "Features/LinearLighting.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PostProcessing.h"
#include "Features/PostProcessing/HistogramAutoExposure.h"
#include "Features/RealRain.h"
#include "Features/RemoteControl/DevBenchBridge.h"
#include "Features/RenderDoc.h"
#include "Features/SkySync.h"
#include "Features/Skylighting.h"
#include "Features/TreeWind.h"
#include "Features/Upscaling.h"
#include "Features/ViewAtmosphere.h"
#include "Features/VolumetricShadows.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "PostProcessingMode.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "RenderGraph/Port.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneDepth.h"
#include "ShaderCache.h"
#include "TruePBR.h"
#include "Utils/FileSystem.h"
#include "Utils/SettingsCatalog.h"
#include "Utils/SphericalHarmonics.h"
#include "Utils/Switches.h"
#include "Wind.h"

namespace
{
	/** @brief Whether a_switch (CS_DISABLE_FEATURES or CS_ENABLE_FEATURES, short names) sets this feature at boot, for this run only. */
	bool ListedInSwitch(std::string_view a_switch, const std::string& a_featureName)
	{
		return std::ranges::contains(Switches::List(a_switch), a_featureName);
	}

	/** @brief Precompiling a cold cache would hold the main menu far longer than a test run, so a change of shader defines compiles on demand. */
	void CompileOnDemandForRunFeatureSet(Feature* a_feature, const char* a_switch)
	{
		const bool changesDefines = !a_feature->GetShaderDefineName().empty() || !a_feature->GetCommonShaderDefines().empty();
		if (changesDefines && !globals::shaderCache->backgroundCompilation) {
			globals::shaderCache->backgroundCompilation = true;
			logger::info("{}: shaders compile in the background, on demand (no startup precompile)", a_switch);
		}
	}
}

void State::UpdateSkyShaderPermutation(std::uint32_t a_skyObjectType, const void* a_geometry)
{
	using SkyObject = RE::BSSkyShaderProperty::SkyObject;
	permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);
	permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsMoon);
	permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSecunda);
	permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSkyScattering);

	const auto type = static_cast<SkyObject>(a_skyObjectType);
	if (type == SkyObject::SO_CLOUDS) {
		// Cloud layer 28 is drawn without Effects 11's cloud scattering.
		if (Snapshot::Core().noScatteringCloud.Names(a_geometry))
			permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSkyScattering);
	}
	if (type == SkyObject::SO_SUN || type == SkyObject::SO_SUN_GLARE) {
		permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);
	}
	if (type == SkyObject::SO_MOON || type == SkyObject::SO_MOON_SHADOW) {
		if (type == SkyObject::SO_MOON)
			permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsMoon);
		const auto& core = Snapshot::Core();
		if (core.secundaMoonMesh.Names(a_geometry) || core.secundaShadowMesh.Names(a_geometry))
			permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSecunda);
	}
}

State::TonemapOwner State::GetTonemapOwner()
{
	const auto frame = Snapshot::Render().Tick();
	if (tonemapOwner && tonemapOwnerFrame == frame)
		return *tonemapOwner;
	tonemapOwner = TonemapOwnerFor(IsMainOrLoadingMenuOpen());
	tonemapOwnerFrame = frame;
	globals::features::postProcessing.UpdateVanillaEffects(*tonemapOwner == TonemapOwner::kPostProcessing);
	return *tonemapOwner;
}

State::TonemapOwner State::TonemapOwnerFor(bool a_mainOrLoadingOpen) const
{
	auto& effects11 = globals::features::effects11;
	auto& postProcessing = globals::features::postProcessing;
	// Effects11 does not run over the main menu or loading screen: those composite UI and
	// scene into one buffer, so an ENB preset would grade the menu itself. It must not claim
	// ownership there either, or Post Processing would lose its tonemap to a pass that never
	// renders.
	// Effects11 wins ties: its effects form a complete ENB preset (tonemap, bloom, lens,
	// adaptation) that looks wrong when only partially applied.
	if (effects11.loaded && !a_mainOrLoadingOpen && effects11.WantsTonemapOwnership())
		return TonemapOwner::kEffects11;
	if (postProcessing.loaded && postProcessing.WantsTonemapOwnership(a_mainOrLoadingOpen))
		return TonemapOwner::kPostProcessing;
	return TonemapOwner::kVanilla;
}

void State::PublishTonemapOwner()
{
	lastSharedData.TonemapOwner = static_cast<uint>(GetTonemapOwner());
}

State::TonemapOwner State::PeekTonemapOwner() const
{
	if (tonemapOwner && tonemapOwnerFrame == Snapshot::Render().Tick())
		return *tonemapOwner;
	return TonemapOwnerFor(IsMainOrLoadingMenuOpen());
}

void State::Reset()
{
	globals::profiler->EndFrame();
	globals::features::renderDoc.Poll();
	DevBenchBridge::RunRenderJobs();

	// From the adopted snapshot's context, for the next render's BeginRender.
	if (globals::features::sceneManager.loaded)
		globals::features::sceneManager.Update();
	Diagnostics::Sections::OnPresent();
	globals::shaderCache->ServiceFrameEnd();
	Feature::ForEachLoadedFeature("Reset", [](Feature* feature) { feature->Reset(); });

	frameCount++;
	tonemapOwner.reset();
	// Publish for off-thread readers (e.g. the MCP listener thread).
	frameCountAtomic.store(frameCount, std::memory_order_relaxed);

	activeReflections = false;
}

void State::BeginRender()
{
	Feature::ForEachLoadedFeature("BeginRender", [](Feature* feature) { feature->BeginRender(); });
}

void State::WriteCsEngineState()
{
	// Reflections are applied to water only: the console's ToggleAR is the engine's only writer of ApplyReflections' flag.
	if (auto* manager = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton())) {
		// CommonLib types this field as the effect, but the engine keeps a 16-byte struct there. The effect's own `active` (+0x98)
		// would land in the next heap block.
		struct ApplyReflectionsParams
		{
			RE::ImageSpaceEffect* effect;  // 00
			bool active;                   // 08
		};
		if (auto* const params = reinterpret_cast<ApplyReflectionsParams*>(manager->GetRuntimeData().BSImagespaceShaderApplyReflections.get()))
			params->active = false;
	}
	// The "improved" snow shader is unsupported.
	static RE::Setting* const improvedSnow = CS_ENGINE_READ(Ini, RE::GetINISetting("bEnableImprovedSnow:Display"));
	if (improvedSnow)
		improvedSnow->data.b = false;
}

bool State::ShouldResetHistory() const
{
	return frameCount == historyResetFrame || Snapshot::HistoryBreak() || RenderGraph::Engine::ImageSpace::TaaResetDue();
}

std::uint32_t State::HistoryBreaks()
{
	if (historyBreakFrame != frameCount && ShouldResetHistory()) {
		historyBreakFrame = frameCount;
		++historyBreaks;
	}
	return historyBreaks;
}

float State::Timer() const
{
	const auto& snapshot = Snapshot::Current();
	return snapshot ? static_cast<float>(Snapshot::PresentationClock::GameTime(*snapshot)) : 0.0f;
}

void State::Setup()
{
	globals::features::truePBR.SetupResources();
	SetupResources();

	PublishCommonDefines();
	// Features make their resources through the graph.
	RenderGraphRuntime::Get().Initialize();
	// Effects11's preset decides common defines, which the programs set up from here on compile with.
	if (auto& effects11 = globals::features::effects11; effects11.loaded) {
		effects11.SetupPreset();
		PublishCommonDefines();
	}
	// The engine's targets move to ORG, then the engine subsystems that use them set up, before any feature reads them.
	RenderGraph::Engine::Setup();

	Feature::ForEachLoadedFeature("SetupResources", [](Feature* feature) { feature->SetupResources(); });
	globals::deferred->SetupResources();
	Feature::ForEachLoadedFeature("PostSetupResources", [](Feature* feature) { feature->PostSetupResources(); });
	featuresSetUp = true;
	RenderGraph::Engine::PostSetup();
	PostProcessingMode::ApplyPending();
	tonemapOwner.reset();
}

namespace
{
	using Util::Settings::DiffFromBase;
	using Util::Settings::RemoveSharedSettings;
	using Util::Settings::SharesSettings;

	/** @brief Loads layered settings into a feature, putting current back when a malformed layer throws partway.
	 *  @return Whether the layered settings were applied. */
	bool LoadLayeredSettings(Feature* feature, json& layered, json& current)
	{
		try {
			feature->LoadSettings(layered);
			return true;
		} catch (const std::exception& e) {
			logger::warn("Could not apply Baseline settings to {}, keeping its settings: {}", feature->GetName(), e.what());
			try {
				feature->LoadSettings(current);
			} catch (...) {
			}
			return false;
		}
	}

	/** @brief What one Baseline pack sets for a feature, merged across its files. */
	json GetPackFeatureData(std::string_view packId, const std::string& featureShortName)
	{
		json data = json::object();
		for (const auto* info : BaselineManager::GetSingleton()->GetFeatureFiles(featureShortName))
			if (packId.empty() || info->packId == packId)
				Util::Settings::MergeSettings(data, info->values);
		return data;
	}

}

bool State::Load(bool a_allowReload)
{
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	bool errorDetected = false;

	const auto userConfigFilePath = Util::PathHelpers::GetSettingsUserPath();

	try {
		std::filesystem::create_directories(userConfigFilePath.parent_path());
	} catch (const std::filesystem::filesystem_error& e) {
		logger::warn("Error creating directory during Load ({}) : {}\n", userConfigFilePath.parent_path().string(), e.what());
		errorDetected = true;
	}

	// LOADING ORDER, per feature: the code's defaults → enabled Baseline packs → the user's edits.
	// Sections that are not feature settings (Menu, General, ...) come from the user's config as a whole.

	// Step 1: The code's defaults. Captured on the first load, before any settings are applied, so later
	// loads (Restore Saved Settings, A/B testing) don't take the user's values for defaults.
	if (defaultSettings.is_null()) {
		try {
			SaveToJson(defaultSettings);
		} catch (const std::exception& e) {
			logger::error("Failed to capture default settings: {}", e.what());
			defaultSettings = json::object();
		}
	}
	json settings = defaultSettings;
	// The locale captured at startup is not a saved user preference.
	if (auto general = settings.find("General"); general != settings.end() && general->is_object())
		general->erase("Language");

	// Step 2: Read the user's config
	json userSettings = json::object();
	bool userSettingsRead = false;
	if (auto loaded = Util::FileHelpers::ReadJsonObject(userConfigFilePath, "user config")) {
		userSettingsRead = true;
		userSettings = std::move(*loaded);
		logger::info("Applied user settings from: {}", userConfigFilePath.string());
	} else {
		logger::info("No usable user config at: {}", userConfigFilePath.string());
	}
	// A file that can't be parsed (a stray comma) may hold all of the user's settings. The next save replaces it, so keep a copy, and
	// don't save during this start.
	std::error_code fileError;
	const bool unreadable = userSettings.empty() && std::filesystem::file_size(userConfigFilePath, fileError) > 2 && !fileError;
	if (unreadable) {
		auto copy = std::filesystem::path(userConfigFilePath);
		copy += ".broken";
		std::filesystem::copy_file(userConfigFilePath, copy, std::filesystem::copy_options::overwrite_existing, fileError);
		logger::error("The settings in {} could not be read, so the defaults are used. {}", userConfigFilePath.string(),
			fileError ? "No copy of the file could be made: " + fileError.message() : "Its copy: " + copy.string());
	}

	// Renamed features keep the settings and boot toggle saved under their former names
	for (auto* feature : Feature::GetFeatureList()) {
		const auto legacy = feature->GetLegacyNames();
		if (!legacy.name.empty() && !userSettings.contains(feature->GetName())) {
			if (const auto found = userSettings.find(legacy.name); found != userSettings.end()) {
				logger::info("Moving {} settings to {}", legacy.name, feature->GetName());
				userSettings[feature->GetName()] = std::move(*found);
				userSettings.erase(legacy.name);
			}
		}
		if (const auto boot = userSettings.find("Disable at Boot"); !legacy.shortName.empty() && boot != userSettings.end() && boot->is_object() &&
																	!boot->contains(feature->GetShortName())) {
			if (const auto found = boot->find(legacy.shortName); found != boot->end()) {
				(*boot)[feature->GetShortName()] = *found;
				boot->erase(legacy.shortName);
			}
		}
	}

	// Before the layering below, so a newly applied default pack's Baseline and boot toggles take effect this launch.
	auto packBootToggles = UnifiedPresetCatalog::GetSingleton().ApplyDefaultPackIfNew();
	UnifiedPresetCatalog::GetSingleton().AutoEnableNewBaselines(packBootToggles);

	// Step 3: Layer each feature's settings; the user's edits win over Baseline packs
	BaselineManager::GetSingleton()->DiscoverFiles();
	featureBases.clear();
	InvalidateEditsUnderBaselines();
	userFeatureEdits.clear();
	releasedFeatureEdits.clear();
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->UsesMainSettings())
			continue;
		const auto name = feature->GetName();
		json edits = json::object();
		if (const auto found = userSettings.find(name); found != userSettings.end()) {
			if (found->is_object())
				edits = *found;
			userSettings.erase(found);
		}
		json merged = BuildFeatureBase(feature);
		// A value whose type changed between versions would make LoadSettings throw and lose every edit.
		// Checked against the defaults: a Baseline may hold a boolean where the feature stores a number.
		std::vector<std::string> mismatched;
		if (const auto defaults = defaultSettings.find(name); defaults != defaultSettings.end())
			Util::Settings::EraseMismatchedSettings(edits, *defaults, "", mismatched);
		for (const auto& path : mismatched)
			logger::warn("Dropped {} setting '{}': its saved type no longer matches", name, path);
		featureBases[name] = merged;
		Util::Settings::MergeSettings(merged, edits);
		userFeatureEdits[name] = std::move(edits);
		if (merged.empty())
			settings.erase(name);
		else
			settings[name] = std::move(merged);
	}
	for (const auto& [key, value] : userSettings.items())
		settings[key] = value;

	try {
		// Load core settings (Menu, Advanced, General)
		logger::info("Loading core settings");
		LoadFromJson(settings);
		// Ensure 'Disable at Boot' section exists in the JSON
		if (!settings.contains("Disable at Boot") || !settings["Disable at Boot"].is_object()) {
			// Initialize to an empty object if it doesn't exist
			settings["Disable at Boot"] = json::object();
		}

		json& disabledFeaturesJson = settings["Disable at Boot"];
		if (packBootToggles)
			disabledFeaturesJson.update(*packBootToggles);
		logger::info("Loading 'Disable at Boot' settings");

		// Load runs again on config switches; stale entries would otherwise outlive the config that set them.
		ClearDisabledFeatures();
		for (auto& [featureName, featureStatus] : disabledFeaturesJson.items()) {
			if (featureStatus.is_boolean()) {
				disabledFeatures[Feature::CurrentShortName(featureName)] = featureStatus.get<bool>();
			} else {
				logger::warn("Invalid entry for feature '{}' in 'Disable at Boot', expected boolean.", featureName);
			}
		}
		for (auto* feature : Feature::GetFeatureList()) {
			try {
				const std::string featureName = feature->GetShortName();
				// Resolved here rather than in Feature::Load so features disabled at boot,
				// which never reach Load, still report their install state to the UI.
				std::error_code ec;
				const bool iniExists = std::filesystem::exists(Util::PathHelpers::GetFeatureIniPath(featureName), ec);
				// exists() reports false on error, so treat an unreadable path as installed rather than letting a probe failure hide the feature.
				if (ec)
					logger::warn("Could not determine install state for feature '{}': {}", featureName, ec.message());
				feature->installed = ec || iniExists;
				if (feature->IsAlwaysEnabled()) {
					disabledFeatures.erase(featureName);
				} else if (!disabledFeatures.contains(featureName) && feature->IsDisabledByDefault()) {
					disabledFeatures[featureName] = true;
					logger::info("Feature '{}' is disabled by default", featureName);
				}
				bool isDisabled = !feature->IsAlwaysEnabled() && disabledFeatures.contains(featureName) && disabledFeatures[featureName];
				const bool disabledForRun = ListedInSwitch("CS_DISABLE_FEATURES", featureName);
				if (!isDisabled && !feature->IsAlwaysEnabled() && disabledForRun) {
					isDisabled = true;
					logger::info("Feature '{}' is disabled at boot by CS_DISABLE_FEATURES (this run only)", featureName);
					CompileOnDemandForRunFeatureSet(feature, "CS_DISABLE_FEATURES");
				} else if (isDisabled && feature->installed && !disabledForRun && ListedInSwitch("CS_ENABLE_FEATURES", featureName)) {
					isDisabled = false;
					logger::info("Feature '{}' is enabled at boot by CS_ENABLE_FEATURES (this run only)", featureName);
					CompileOnDemandForRunFeatureSet(feature, "CS_ENABLE_FEATURES");
				}
				if (!isDisabled && featuresSetUp && !feature->loaded) {
					// Loaded now it would run without its resources, and the next save would replace its stored settings with defaults.
					logger::info("Feature '{}' was not loaded at boot, so it needs a restart", featureName);
				} else if (!isDisabled) {
					logger::info("Loading Feature: '{}'", featureName);

					// Settings arrive already layered: defaults, Baseline packs, then the user's edits
					feature->Load(settings);
				} else {
					logger::info("Feature '{}' is disabled at boot.", featureName);
				}
			} catch (const std::exception& e) {
				feature->failedLoadedMessage = feature->failedLoadedMessage.empty() ?
				                                   (feature->GetName() + " failed to load. Check CommunityShaders.log") :
				                                   (feature->failedLoadedMessage + "\n" + feature->GetName() + " failed to load. Check CommunityShaders.log");
				logger::warn("Error loading setting for feature '{}': {}", feature->GetShortName(), e.what());
			}
		}
		// After feature settings, so they cannot overwrite the Linear Lighting a pack's pipeline turns on.
		PostProcessingMode::ApplyReloaded();

		if (settings["Version"].is_string() && settings["Version"].get<std::string>() != Plugin::VERSION.string()) {
			logger::info("Found older config for version {}; upgrading to {}", (std::string)settings["Version"], Plugin::VERSION.string());
			if (!unreadable)
				Save();
		} else if (packBootToggles && !unreadable) {
			// Unsaved, the pack's boot toggles would fall back to the feature defaults next launch.
			Save();
		}

		FeatureIssues::ScanForOrphanedFeatureINIs();

		MarkSettingsSaved();
		logger::info("Loading Settings Complete");
	} catch (const json::exception& e) {
		logger::info("General JSON error accessing settings: {}; recreating config", e.what());
		Save();
		errorDetected = true;
	} catch (const std::exception& e) {
		logger::info("General error accessing settings: {}; recreating config", e.what());
		Save();
		errorDetected = true;
	}
	if (errorDetected && a_allowReload)
		return Load(false);
	return userSettingsRead && !errorDetected;
}

void State::SaveToJson(nlohmann::json& settings)
{
	// Guard outlives the lock so its resolve-on-destruction does not run under m_mutex.
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	std::lock_guard<std::mutex> lock(m_mutex);
	SaveCoreToJson(settings);

	auto& upscaling = globals::features::upscaling;
	auto& upscalingJson = settings[upscaling.GetShortName()];
	upscaling.SaveSettings(upscalingJson);

	for (auto* feature : Feature::GetFeatureList())
		feature->Save(settings);
}

void State::SaveCoreToJson(json& settings)
{
	const auto shaderCache = globals::shaderCache;

	globals::menu->Save(settings["Menu"]);

	json advanced;
	advanced["Dump Shaders"] = shaderCache->IsDump();
	advanced["Log Level"] = logLevel;
	advanced["Developer Mode"] = enableDeveloperMode;
	advanced["Shader Defines"] = GetDefinesString();
	advanced["Use FileWatcher"] = shaderCache->UseFileWatcher();
	advanced["Shader Store Max MB"] = shaderStoreMaxMB.load(std::memory_order_relaxed);
	advanced["Update Rate Cap"] = updateRateCap.load(std::memory_order_relaxed);
	advanced["Simulation Lane"] = { { "Mode", Simulation::Setting() == Simulation::Variant::EngineUpdate ? "Off" : "Decoupled" },
		{ "Rate", Simulation::Lane::GetRate() } };
	advanced["Motion Interpolation"] = Snapshot::PresentationClock::Setting();
	settings["Advanced"] = advanced;

	json general;
	general["Enable Disk Cache"] = shaderCache->IsDiskCache();
	general["Language"] = I18n::GetSingleton()->GetCurrentLocale();
	PostProcessingMode::Save(general);

	settings["General"] = general;

	json disabledFeaturesJson;
	for (const auto& [featureName, isDisabled] : disabledFeatures) {
		disabledFeaturesJson[featureName] = isDisabled;
	}
	settings["Disable at Boot"] = disabledFeaturesJson;
	settings["Favorites"] = favoriteFeatures;

	settings["Version"] = Plugin::VERSION.string();
}

namespace
{
	/** @brief Drops the core settings that save themselves, so the unsaved check never counts them. */
	void EraseSelfSavingSettings(json& core)
	{
		for (const auto path : State::SELF_SAVING_SETTINGS) {
			const json::json_pointer pointer{ std::string(path) };
			if (core.contains(pointer))
				core.at(pointer.parent_pointer()).erase(pointer.back());
		}
	}
}

json State::CaptureCoreSettings()
{
	json core;
	std::lock_guard<std::mutex> lock(m_mutex);
	SaveCoreToJson(core);
	return core;
}

void State::MarkSettingsSaved()
{
	changedFeatures.clear();
	coreSettingsChanged = false;
	savedCore = CaptureCoreSettings();
}

void State::MarkSettingsChanged(Feature* feature)
{
	changedFeatures.insert(feature->GetName());
}

void State::CheckFeatureSettingsChanged(Feature* feature)
{
	InvalidateEditsUnderBaselines(feature);
	if (!feature->loaded || !feature->UsesMainSettings())
		return;
	const auto name = feature->GetName();
	const auto base = featureBases.find(name);
	const auto edits = userFeatureEdits.find(name);
	json saved = base != featureBases.end() ? base->second : json::object();
	if (edits != userFeatureEdits.end())
		Util::Settings::MergeSettings(saved, edits->second);
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	json current;
	feature->SaveSettings(current);
	if (DiffFromBase(current, saved).empty())
		changedFeatures.erase(name);
	else
		changedFeatures.insert(name);
}

void State::CheckCoreSettingsChanged()
{
	auto current = CaptureCoreSettings();
	auto saved = savedCore;
	EraseSelfSavingSettings(current);
	EraseSelfSavingSettings(saved);
	coreSettingsChanged = current != saved;
}

bool State::SaveCoreSettings(std::span<const std::string_view> paths, bool force)
{
	if (savedCore.is_null())
		return false;
	const auto current = CaptureCoreSettings();
	json patch = json::object();
	for (const auto path : paths) {
		const json::json_pointer pointer{ std::string(path) };
		if (!current.contains(pointer))
			continue;
		const auto& value = current.at(pointer);
		if (force || !savedCore.contains(pointer) || savedCore.at(pointer) != value)
			patch[pointer] = value;
	}
	if (patch.empty())
		return true;

	const auto configPath = Util::PathHelpers::GetSettingsUserPath();
	std::error_code ec;
	const bool fileExists = std::filesystem::exists(configPath, ec);
	if (ec)
		return false;
	// Never replace a config that fails to parse with just the patch
	auto settings = fileExists ? Util::FileHelpers::ReadJsonObject(configPath, "user config") : std::optional<json>(json::object());
	if (!settings)
		return false;
	settings->merge_patch(patch);
	if (!Util::FileHelpers::WriteJsonAtomically(configPath, *settings, 1, "config"))
		return false;
	savedCore.merge_patch(patch);
	return true;
}

void State::LoadFromJson(nlohmann::json& settings)
{
	// Guard outlives the lock so its resolve-on-destruction does not run under m_mutex.
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto shaderCache = globals::shaderCache;

	// Load Menu settings
	if (settings.contains("Menu") && settings["Menu"].is_object()) {
		globals::menu->Load(settings["Menu"]);
	}

	if (settings.contains("Advanced") && settings["Advanced"].is_object()) {
		json& advanced = settings["Advanced"];
		if (advanced.contains("Dump Shaders") && advanced["Dump Shaders"].is_boolean())
			shaderCache->SetDump(advanced["Dump Shaders"]);
		if (advanced.contains("Log Level") && advanced["Log Level"].is_number_integer())
			logLevel = magic_enum::enum_cast<spdlog::level::level_enum>(advanced["Log Level"].get<int>()).value_or(spdlog::level::info);
		if (advanced.contains("Developer Mode") && advanced["Developer Mode"].is_boolean())
			enableDeveloperMode = advanced["Developer Mode"];
		if (advanced.contains("Shader Defines") && advanced["Shader Defines"].is_string())
			SetDefines(advanced["Shader Defines"]);
		if (advanced.contains("Use FileWatcher") && advanced["Use FileWatcher"].is_boolean())
			shaderCache->SetFileWatcher(advanced["Use FileWatcher"]);
		if (advanced.contains("Shader Store Max MB") && advanced["Shader Store Max MB"].is_number_unsigned())
			shaderStoreMaxMB.store(static_cast<uint32_t>(std::clamp<uint64_t>(advanced["Shader Store Max MB"].get<uint64_t>(), kShaderStoreMinMB, kShaderStoreMaxMB)), std::memory_order_relaxed);
		if (advanced.contains("Update Rate Cap") && advanced["Update Rate Cap"].is_number_unsigned())
			updateRateCap.store(static_cast<uint32_t>(std::min<uint64_t>(advanced["Update Rate Cap"].get<uint64_t>(), kUpdateRateCapMax)), std::memory_order_relaxed);
		if (advanced.contains("Simulation Lane") && advanced["Simulation Lane"].is_object()) {
			const auto& lane = advanced["Simulation Lane"];
			if (lane.contains("Mode") && lane["Mode"].is_string())
				Simulation::SetSetting(lane["Mode"].get<std::string>() == "Decoupled" ? Simulation::Variant::Lane : Simulation::Variant::EngineUpdate);
			if (lane.contains("Rate") && lane["Rate"].is_number_unsigned())
				Simulation::Lane::SetRate(static_cast<std::uint32_t>(std::min<std::uint64_t>(lane["Rate"].get<std::uint64_t>(), Simulation::Lane::kRateMax)));
		}
		if (advanced.contains("Motion Interpolation") && advanced["Motion Interpolation"].is_boolean())
			Snapshot::PresentationClock::SetSetting(advanced["Motion Interpolation"].get<bool>());
	}

	if (settings.contains("General") && settings["General"].is_object()) {
		json& general = settings["General"];
		if (general.contains("Enable Disk Cache") && general["Enable Disk Cache"].is_boolean())
			shaderCache->SetDiskCache(general["Enable Disk Cache"]);
		PostProcessingMode::Load(general);

		// Load i18n locale preference
		if (general.contains("Language") && general["Language"].is_string()) {
			auto locale = general["Language"].get<std::string>();
			auto* i18n = I18n::GetSingleton();
			if (locale != i18n->GetCurrentLocale()) {
				i18n->SetLocale(locale);
			}
		} else {
			// No saved language preference — auto-detect from system locale on first launch
			auto* i18n = I18n::GetSingleton();
			auto detected = i18n->DetectSystemLocale();
			if (detected != i18n->GetCurrentLocale()) {
				i18n->SetLocale(detected);
				logger::info("[I18n] Auto-detected system locale: '{}'", detected);
			}
		}
	}

	if (settings.contains("Favorites") && settings["Favorites"].is_object()) {
		favoriteFeatures.clear();
		for (auto& [featureName, isFavorite] : settings["Favorites"].items()) {
			if (isFavorite.is_boolean() && isFavorite.get<bool>())
				favoriteFeatures[Feature::CurrentShortName(featureName)] = true;
		}
	}

	// Load feature settings (only for already-loaded features)
	for (auto* feature : Feature::GetFeatureList()) {
		if (feature->loaded) {
			feature->Load(settings);
		}
	}
	InvalidateEditsUnderBaselines();
}

bool State::Save()
{
	const auto configPath = Util::PathHelpers::GetSettingsUserPath().string();

	// Serialize fully before touching the file: a throwing feature must not truncate the config.
	json settings;
	std::unordered_map<std::string, json> savedEdits;
	try {
		SaveToJson(settings);
		savedEdits = KeepOnlyUserEdits(settings);
		// The catalog writes its own section whenever it changes; this keeps it from being dropped here.
		const auto& catalog = UnifiedPresetCatalog::GetSingleton();
		settings[UnifiedPresetCatalog::kUserSettingsKey] = catalog.SerializeActiveState();
	} catch (const std::exception& e) {
		logger::error("Failed to serialize settings, leaving {} untouched. Error: {}", configPath, e.what());
		return false;
	}

	if (!Util::FileHelpers::WriteJsonAtomically(configPath, settings, 1, "config"))
		return false;
	logger::info("Saving settings to {}", configPath);
	userFeatureEdits = std::move(savedEdits);
	releasedFeatureEdits.clear();
	MarkSettingsSaved();
	return true;
}

std::filesystem::path State::DumpFeatureDefaults() const
{
	json dump = json::object();
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->UsesMainSettings())
			continue;
		if (const auto found = defaultSettings.find(feature->GetName()); found != defaultSettings.end())
			dump[feature->GetName()] = *found;
	}
	auto path = Util::PathHelpers::GetCommunityShaderPath() / "FeatureDefaults.json";
	if (!Util::FileHelpers::WriteJsonAtomically(path, dump, 2, "feature defaults"))
		return {};
	logger::info("Dumped feature defaults to {}", path.string());
	return path;
}

json State::BuildFeatureBase(Feature* feature)
{
	const auto found = defaultSettings.find(feature->GetName());
	json base = found != defaultSettings.end() && found->is_object() ? *found : json::object();
	BaselineManager::GetSingleton()->ApplyBaselines(feature->GetShortName(), base);
	return base;
}

bool State::IsSettingChosen(Feature* feature, const std::string& key) const
{
	const auto name = feature->GetName();
	const auto released = releasedFeatureEdits.find(name);
	const bool isReleased = released != releasedFeatureEdits.end() && (released->second.all || released->second.settings.contains(key));
	const auto edits = userFeatureEdits.find(name);
	if (!isReleased && edits != userFeatureEdits.end() && edits->second.contains(key))
		return true;
	return std::ranges::any_of(BaselineManager::GetSingleton()->GetFeatureFiles(feature->GetShortName()), [&](const auto* file) { return file->values.contains(key); });
}

json State::DiffFromFeatureBase(const std::string& featureName, const json& current) const
{
	static const json empty = json::object();
	const auto* base = GetFeatureBase(featureName);
	return DiffFromBase(current, base ? *base : empty);
}

std::unordered_map<std::string, json> State::KeepOnlyUserEdits(json& settings) const
{
	auto edits = userFeatureEdits;
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->UsesMainSettings())
			continue;
		const auto name = feature->GetName();
		// A feature that never loaded holds defaults, not the user's values, so its stored edits carry over.
		if (feature->loaded) {
			const auto current = settings.find(name);
			edits[name] = current == settings.end() ? json::object() : FeatureEditsToSave(name, *current);
		}
		const auto found = edits.find(name);
		if (found == edits.end() || found->second.empty())
			settings.erase(name);
		else
			settings[name] = found->second;
	}
	return edits;
}

json State::FeatureEditsToSave(const std::string& featureName, const json& current) const
{
	static const json empty = json::object();
	const auto* found = GetFeatureBase(featureName);
	const json& base = found ? *found : empty;
	const auto stored = userFeatureEdits.find(featureName);
	const auto released = releasedFeatureEdits.find(featureName);
	return Util::Settings::EditsToSave(current, base, stored != userFeatureEdits.end() ? stored->second : empty,
		released != releasedFeatureEdits.end() ? released->second : Util::Settings::ReleasedEdits{});
}

void State::ReapplySettingsLayers()
{
	// Base values are read and rewritten, so the scene's values must be out of the way.
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	InvalidateEditsUnderBaselines();
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->UsesMainSettings())
			continue;
		// Built for unloaded features too, as this reports the preset settings they skip.
		json newBase = BuildFeatureBase(feature);
		if (!feature->loaded)
			continue;
		auto& base = featureBases[feature->GetName()];
		if (newBase == base)
			continue;

		json current;
		feature->SaveSettings(current);
		json layered = newBase;
		Util::Settings::MergeSettings(layered, FeatureEditsToSave(feature->GetName(), current));
		if (LoadLayeredSettings(feature, layered, current))
			base = std::move(newBase);
	}
}

std::vector<Feature*> State::FindEditsUnderPack(const std::string& packId)
{
	std::vector<Feature*> features;
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->loaded || !feature->UsesMainSettings())
			continue;
		const auto packData = GetPackFeatureData(packId, feature->GetShortName());
		if (packData.empty())
			continue;
		json current;
		feature->SaveSettings(current);
		if (SharesSettings(DiffFromFeatureBase(feature->GetName(), current), packData))
			features.push_back(feature);
	}
	return features;
}

void State::DropEditsUnder(Feature* feature, const json& packData)
{
	// The next save drops these settings from the user's file too.
	auto& released = releasedFeatureEdits[feature->GetName()];
	if (!released.all)
		Util::Settings::MergeSettings(released.settings, packData);
	const auto& base = featureBases[feature->GetName()];
	json current;
	feature->SaveSettings(current);
	auto edits = DiffFromBase(current, base);
	RemoveSharedSettings(edits, packData);
	json layered = base;
	Util::Settings::MergeSettings(layered, edits);
	LoadLayeredSettings(feature, layered, current);
}

void State::ClearEditsUnderPack(const std::string& packId)
{
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	for (auto* feature : FindEditsUnderPack(packId)) {
		DropEditsUnder(feature, GetPackFeatureData(packId, feature->GetShortName()));
		CheckFeatureSettingsChanged(feature);
	}
	InvalidateEditsUnderBaselines();
}

bool State::HasEditsUnderBaselines(Feature* feature)
{
	const auto name = feature->GetName();
	if (const auto found = editsUnderBaselines.find(name); found != editsUnderBaselines.end())
		return found->second;
	bool shared = false;
	if (feature->loaded && feature->UsesMainSettings()) {
		const auto packData = GetPackFeatureData({}, feature->GetShortName());
		if (!packData.empty()) {
			SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
			json current;
			feature->SaveSettings(current);
			shared = SharesSettings(DiffFromFeatureBase(name, current), packData);
		}
	}
	editsUnderBaselines[name] = shared;
	return shared;
}

void State::InvalidateEditsUnderBaselines(Feature* feature)
{
	if (feature) {
		const auto name = feature->GetName();
		editsUnderBaselines.erase(name);
		userEdits.erase(name);
	} else {
		editsUnderBaselines.clear();
		userEdits.clear();
	}
	++userEditsRevision;
}

bool State::HasUserEdits(Feature* feature)
{
	const auto name = feature->GetName();
	if (const auto found = userEdits.find(name); found != userEdits.end())
		return found->second;
	bool edited = false;
	if (feature->loaded && feature->UsesMainSettings()) {
		if (const auto* base = GetFeatureBase(name)) {
			SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
			json current;
			feature->SaveSettings(current);
			edited = !DiffFromBase(current, *base).empty();
		}
	}
	userEdits[name] = edited;
	return edited;
}

json State::GetUserEdits(Feature* feature)
{
	if (!feature->loaded || !feature->UsesMainSettings())
		return json::object();
	const auto* base = GetFeatureBase(feature->GetName());
	if (!base)
		return json::object();
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	json current;
	feature->SaveSettings(current);
	return DiffFromBase(current, *base);
}

void State::PrimeUserEdits()
{
	const auto stale = [this](Feature* feature) {
		return feature->loaded && feature->UsesMainSettings() && !userEdits.contains(feature->GetName());
	};
	if (std::ranges::none_of(Feature::GetFeatureList(), stale))
		return;
	// One suspension for the lot; the guards HasUserEdits takes inside it only nest
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	for (auto* feature : Feature::GetFeatureList()) {
		if (stale(feature))
			HasUserEdits(feature);
	}
}

void State::ClearFeatureEditsUnderBaselines(Feature* feature)
{
	{
		SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
		DropEditsUnder(feature, GetPackFeatureData({}, feature->GetShortName()));
	}
	CheckFeatureSettingsChanged(feature);
}

void State::RestoreFeatureLayers(Feature* feature)
{
	SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
	// The next save drops every edit to this feature from the user's file.
	releasedFeatureEdits[feature->GetName()].all = true;
	// Defaults first, so settings a partial base leaves out still reset.
	feature->RestoreDefaultSettings();
	const auto base = featureBases.find(feature->GetName());
	if (base != featureBases.end() && !base->second.empty()) {
		json values = base->second;
		try {
			feature->LoadSettings(values);
		} catch (const std::exception& e) {
			logger::warn("Could not restore {} to its Baseline values, using defaults: {}", feature->GetName(), e.what());
			feature->RestoreDefaultSettings();
		}
	}
	CheckFeatureSettingsChanged(feature);
}

void State::SetLogLevel(spdlog::level::level_enum a_level)
{
	logLevel = a_level;
	spdlog::set_level(logLevel);
	spdlog::flush_on(logLevel);
	logger::info("Log Level set to {} ({})", magic_enum::enum_name(logLevel), magic_enum::enum_integer(logLevel));
}

spdlog::level::level_enum State::GetLogLevel()
{
	return logLevel;
}

void State::SetDefines(std::string a_defines)
{
	Defines parsedDefines;
	std::string definesString;
	auto defines = pystring::split(a_defines, ";");
	for (const auto& define : defines) {
		auto cleanedDefine = pystring::strip(define);
		auto token = pystring::split(cleanedDefine, "=");
		if (token.empty() || token[0].empty())
			continue;
		if (token.size() > 2) {
			logger::warn("Define string has too many '='; ignoring {}", define);
			continue;
		}
		std::string name = pystring::strip(token[0]);
		std::string definition = token.size() == 2 ? pystring::strip(token[1]) : std::string{};
		definesString += pystring::strip(define) + ";";
		parsedDefines.emplace_back(std::move(name), std::move(definition));
	}
	definesString = definesString.substr(0, definesString.size() - 1);
	logger::debug("Shader Defines set to {}", definesString);
	{
		std::scoped_lock lock(shaderDefinesMutex);
		shaderDefinesString = std::move(definesString);
		userShaderDefines = std::move(parsedDefines);
		PublishShaderDefines();
	}
}

void State::SetFeatureDefine(std::string_view a_name, bool a_enabled)
{
	std::scoped_lock lock(shaderDefinesMutex);
	const auto found = std::ranges::find(featureShaderDefines, a_name);
	if (a_enabled == (found != featureShaderDefines.end()))
		return;
	if (a_enabled)
		featureShaderDefines.emplace_back(a_name);
	else
		featureShaderDefines.erase(found);
	PublishShaderDefines();
}

void State::PublishShaderDefines()
{
	auto defines = userShaderDefines;
	std::string compiled = shaderDefinesString;
	for (const auto& name : featureShaderDefines) {
		if (std::ranges::any_of(defines, [&](const auto& a_define) { return a_define.first == name; }))
			continue;
		defines.emplace_back(name, std::string{});
		compiled += (compiled.empty() ? "" : ";") + name;
	}
	if (defines == *shaderDefines)
		return;
	shaderDefines = std::make_shared<const Defines>(std::move(defines));
	++shaderDefinesRevision;
	logger::info("Shader Defines compiled: {} (revision {})", compiled, shaderDefinesRevision);
	JoinCommonDefines();
}

void State::PublishCommonDefines()
{
	Defines defines;
	Defines imageSpace;
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->loaded)
			continue;
		for (const auto& [name, value] : feature->GetCommonShaderDefines())
			defines.emplace_back(name, value);
		if (!feature->HasShaderDefine(RE::BSShader::Type::ImageSpace))
			continue;
		imageSpace.emplace_back(feature->GetShaderDefineName(), "");
		for (const auto& [name, value] : feature->GetShaderDefineOptions())
			imageSpace.emplace_back(name, value);
	}
	std::scoped_lock lock(shaderDefinesMutex);
	if (imageSpace != *imageSpaceDefines) {
		// First, for the same reason as in JoinCommonDefines.
		commonDefinesRevision.fetch_add(1, std::memory_order_acq_rel);
		imageSpaceDefines = std::make_shared<const Defines>(std::move(imageSpace));
	}
	featureCommonDefines = std::move(defines);
	JoinCommonDefines();
}

void State::JoinCommonDefines()
{
	auto defines = *shaderDefines;
	for (const auto& define : featureCommonDefines)
		if (std::ranges::none_of(defines, [&](const auto& a_define) { return a_define.first == define.first; }))
			defines.push_back(define);
	if (defines == *commonDefines)
		return;
	std::string names;
	for (const auto& [name, value] : defines)
		names += (names.empty() ? "" : ";") + name + (value.empty() ? "" : "=" + value);
	logger::info("Graph programs' common defines: {}", names);
	// First, so a pipeline reload that has a pipeline built with the new list also sees that the list moved.
	commonDefinesRevision.fetch_add(1, std::memory_order_acq_rel);
	commonDefines = std::make_shared<const Defines>(std::move(defines));
}

std::string State::GetDefinesString()
{
	std::scoped_lock lock(shaderDefinesMutex);
	return shaderDefinesString;
}

State::DefinesPtr State::GetDefines()
{
	std::scoped_lock lock(shaderDefinesMutex);
	return shaderDefines;
}

State::DefinesPtr State::GetCommonDefines()
{
	std::scoped_lock lock(shaderDefinesMutex);
	return commonDefines;
}

State::DefinesPtr State::GetImageSpaceDefines()
{
	std::scoped_lock lock(shaderDefinesMutex);
	return imageSpaceDefines;
}

std::uint64_t State::GetDefinesRevision()
{
	std::scoped_lock lock(shaderDefinesMutex);
	return shaderDefinesRevision;
}

bool State::IsDeveloperMode()
{
	return enableDeveloperMode || GetLogLevel() <= spdlog::level::debug;
}

void State::ModifyRenderTarget(RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties& a_properties)
{
	a_properties.supportUnorderedAccess = true;
	logger::debug("Adding UAV access to {}", magic_enum::enum_name(a_target));
}

void State::SetupResources()
{
	featureDataBytes = static_cast<std::uint32_t>(GetFeatureBufferData(false, true).size());
	lastFeatureData.clear();
}

void State::ModifyShaderLookup(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_deferred)
{
	ModifyShaderLookup(a_shader.shaderType.get(), a_vertexDescriptor, a_pixelDescriptor, a_deferred);
}

void State::ModifyShaderLookup(RE::BSShader::Type a_shaderType, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_deferred)
{
	if (a_shaderType != RE::BSShader::Type::Utility && a_shaderType != RE::BSShader::Type::ImageSpace) {
		switch (a_shaderType) {
		case RE::BSShader::Type::Lighting:
			{
				a_vertexDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::AmbientSpecular |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::DoAlphaTest |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::ShadowDir |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::DefShadow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::CharacterLight |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::RimLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::SoftLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::BackLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::Specular |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::AnisoLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::BaseObjectIsSnow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::Snow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::TruePbr |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);

				// LandscapeSeams is a runtime branch in Lighting.hlsl: stripping it here leaves it in the uploaded descriptor.
				a_pixelDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::AmbientSpecular |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::ShadowDir |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::DefShadow |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::CharacterLight |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::BaseObjectIsSnow |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);

				{
					const auto technique = SIE::ShaderCache::GetLightingTechnique(a_pixelDescriptor);
					if (technique != SIE::ShaderCache::LightingShaderTechniques::LODLand &&
						technique != SIE::ShaderCache::LightingShaderTechniques::LODLandNoise &&
						technique != SIE::ShaderCache::LightingShaderTechniques::LODObjects &&
						technique != SIE::ShaderCache::LightingShaderTechniques::LODObjectHD)
						a_pixelDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::Specular |
											   (uint32_t)SIE::ShaderCache::LightingShaderFlags::SoftLighting |
											   (uint32_t)SIE::ShaderCache::LightingShaderFlags::RimLighting |
											   (uint32_t)SIE::ShaderCache::LightingShaderFlags::BackLighting);
				}

				if (a_pixelDescriptor & (uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask) {
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::LightingShaderFlags::DoAlphaTest;
					a_pixelDescriptor &= ~(uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask;
				}

				// Improved snow is unsupported (WriteCsEngineState turns it off), and Lighting.hlsl has no SNOW permutation.
				a_pixelDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::Snow);

				// MTLandLODBlend draws as MTLand. Whether loaded land fades to its LOD diffuse is a define of the whole reload
				// (LOD_LAND_BLEND in Lighting.hlsl), and each vertex has its weight.
				if (SIE::ShaderCache::GetLightingTechnique(a_pixelDescriptor) == SIE::ShaderCache::LightingShaderTechniques::MTLandLODBlend)
					a_pixelDescriptor = (a_pixelDescriptor & ~(0x3Fu << 24)) | ((uint32_t)SIE::ShaderCache::LightingShaderTechniques::MTLand << 24);

				if (a_deferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::LightingShaderFlags::Deferred;

				{
					const auto technique = SIE::ShaderCache::GetLightingTechnique(a_vertexDescriptor);
					if (technique == SIE::ShaderCache::LightingShaderTechniques::Glowmap ||
						technique == SIE::ShaderCache::LightingShaderTechniques::Parallax ||
						technique == SIE::ShaderCache::LightingShaderTechniques::Facegen ||
						technique == SIE::ShaderCache::LightingShaderTechniques::FacegenRGBTint ||
						technique == SIE::ShaderCache::LightingShaderTechniques::LODObjects ||
						technique == SIE::ShaderCache::LightingShaderTechniques::LODObjectHD ||
						technique == SIE::ShaderCache::LightingShaderTechniques::MultiIndexSparkle ||
						technique == SIE::ShaderCache::LightingShaderTechniques::Hair)
						a_vertexDescriptor &= ~(0x3F << 24);
				}

				{
					const auto technique = SIE::ShaderCache::GetLightingTechnique(a_pixelDescriptor);
					if (technique == SIE::ShaderCache::LightingShaderTechniques::Glowmap)
						a_pixelDescriptor &= ~(0x3F << 24);
				}
			}
			break;
		case RE::BSShader::Type::Water:
			{
				auto flags = ~((uint32_t)SIE::ShaderCache::WaterShaderFlags::Reflections |
							   (uint32_t)SIE::ShaderCache::WaterShaderFlags::Cubemap |
							   (uint32_t)SIE::ShaderCache::WaterShaderFlags::Interior);
				a_vertexDescriptor &= flags;
				a_pixelDescriptor &= flags;
			}
			break;
		case RE::BSShader::Type::Effect:
			{
				auto flags = ~((uint32_t)SIE::ShaderCache::EffectShaderFlags::GrayscaleToColor |
							   (uint32_t)SIE::ShaderCache::EffectShaderFlags::GrayscaleToAlpha |
							   (uint32_t)SIE::ShaderCache::EffectShaderFlags::IgnoreTexAlpha);
				a_vertexDescriptor &= flags;
				a_pixelDescriptor &= flags;

				if (a_deferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::EffectShaderFlags::Deferred;
			}
			break;
		case RE::BSShader::Type::DistantTree:
			{
				if (a_deferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::DistantTreeShaderFlags::Deferred;
			}
			break;
		case RE::BSShader::Type::Sky:
			{
				if (a_deferred)
					a_pixelDescriptor |= 256;
			}
			break;
		}
	} else if (a_shaderType == RE::BSShader::Type::Utility) {
		a_vertexDescriptor &= ~(uint32_t)SIE::ShaderCache::UtilityShaderFlags::TruePbr;
	}
}

uint32_t State::GetRuntimePixelBits(const RE::BSShader& a_shader)
{
	// Water's pixel stage branches on Wading at runtime; losing the bit skips the wading displacement without any error.
	return a_shader.shaderType.get() == RE::BSShader::Type::Water ? static_cast<uint32_t>(SIE::ShaderCache::WaterShaderFlags::Wading) : 0u;
}

void State::SetAdapterDescription(const std::wstring& description)
{
	std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
	adapterDescription = converter.to_bytes(description);
}

float4 State::SharedBufferDim()
{
	auto size = Util::DisplaySize();
	// The world draws into render-sized targets: its passes see the render size until the upscale.
	if (!Snapshot::FrameCamera::PastUpscale()) {
		size = Util::RenderSize();
	}
	return { size.x, size.y, 1.0f / size.x, 1.0f / size.y };
}

void State::RefreshBufferDim()
{
	lastSharedData.BufferDim = SharedBufferDim();
}

void State::MakeSharedData()
{
	if (preExposureFrame != frameCount) {
		preExposureFrame = frameCount;
		previousPreExposure = preExposure;
		preExposure = 1.0f;
		if (globals::features::linearLighting.IsLinearLightingActive() && !IsMainOrLoadingMenuOpen()) {
			auto& post = globals::features::postProcessing;
			if (auto* exposure = post.GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure); exposure && post.IsPipelineRunning())
				preExposure = exposure->GetPreExposure();
			if (!std::isfinite(preExposure) || preExposure <= 0.0f)
				preExposure = 1.0f;
			// Follow the exposed scene range. An unattenuated/off-screen sun must
			// not force dark scene color into FP16 subnormals before exposure.
			preExposure = std::clamp(preExposure, 1e-20f, 65504.0f);
		}
	}
	auto& data = lastSharedData;
	data = {};
	data.PreExposure = preExposure;
	data.RcpPreExposure = 1.0f / preExposure;
	data.PreviousPreExposure = previousPreExposure;
	data.PreExposureHistoryRatio = preExposure / previousPreExposure;
	// Game data comes from the adopted snapshot's core block (Snapshot::CoreFrame), captured once per game update.
	const auto& core = Snapshot::Core();
	SharedLighting lighting{};
	lighting.directionalOverridden = core.dirLightOverridden;
	lighting.directional.color = core.dirLightColor;
	lighting.directional.intensity = core.dirLightFade * core.sunlightScale;
	lighting.directional.alpha = lighting.directional.intensity;

	// Menu frames reach this while a load has the sun light torn down; a zero direction would normalize to NaN in shaders.
	if (core.dirLightDirection.SqrLength() == 0.0f)
		data.DirLightDirection = float4{ 0.0f, 0.0f, 1.0f, 0.0f };
	else
		data.DirLightDirection = float4{ -core.dirLightDirection.x, -core.dirLightDirection.y, -core.dirLightDirection.z, 0.0f };
	data.DirLightDirection.Normalize();

	data.CameraData = Util::GetCameraData();
	data.Timer = Timer();

	data.FrameCountAlwaysActive = frameCount;
	data.ResetHistory = ShouldResetHistory();
	// Every world render comes here, so no break goes uncounted while the histories' producers are off.
	(void)HistoryBreaks();

	data.InInterior = core.noSky;
	data.HasDirectionalShadows = HasDirectionalShadows();
	data.HideSky = core.hideSky;
	data.InMapMenu = isMapMenuOpen;

	data.SunDirection = core.sunDirection;
	data.MasserDirection = core.masserDirection;
	data.SecundaDirection = core.secundaDirection;
	lighting.sun = core.sun;
	lighting.masser = core.masser;
	lighting.secunda = core.secunda;

	// DALC to SH
	const auto& dalc = core.dalc;
	const auto m = [&](int a_row, int a_column) { return dalc[a_row * 3 + a_column]; };
	const float3 t{ dalc[9], dalc[10], dalc[11] };
	float3 dalcColors[6];
	dalcColors[0] = float3{ m(0, 0) + t.x, m(1, 0) + t.y, m(2, 0) + t.z };     // +X
	dalcColors[1] = float3{ -m(0, 0) + t.x, -m(1, 0) + t.y, -m(2, 0) + t.z };  // -X
	dalcColors[2] = float3{ m(0, 1) + t.x, m(1, 1) + t.y, m(2, 1) + t.z };     // +Y
	dalcColors[3] = float3{ -m(0, 1) + t.x, -m(1, 1) + t.y, -m(2, 1) + t.z };  // -Y
	dalcColors[4] = float3{ m(0, 2) + t.x, m(1, 2) + t.y, m(2, 2) + t.z };     // +Z
	dalcColors[5] = float3{ -m(0, 2) + t.x, -m(1, 2) + t.y, -m(2, 2) + t.z };  // -Z

	SphericalHarmonics::SH2Color dalcSH = SphericalHarmonics::DALCToSH(dalcColors);
	data.AmbientSHR = float4{ dalcSH.r.c0, dalcSH.r.c1[0], dalcSH.r.c1[1], dalcSH.r.c1[2] };
	data.AmbientSHG = float4{ dalcSH.g.c0, dalcSH.g.c1[0], dalcSH.g.c1[1], dalcSH.g.c1[2] };
	data.AmbientSHB = float4{ dalcSH.b.c0, dalcSH.b.c1[0], dalcSH.b.c1[1], dalcSH.b.c1[2] };

	data.HDRData = globals::features::hdrDisplay.GetSharedDataHDR();

	Wind::Update();

	for (auto* feature : Feature::GetFeatureList())
		if (feature->loaded)
			feature->ModifySharedLighting(lighting);
	data.DirLightColor = lighting.directional.GetColor();
	data.SunColor = lighting.sun.GetColor();
	data.MasserColor = lighting.masser.GetColor();
	data.SecundaColor = lighting.secunda.GetColor();
	data.TonemapOwner = static_cast<uint>(GetTonemapOwner());
}

void State::UpdateLateSharedData(bool a_inWorld)
{
	auto& data = lastSharedData;
	data.BufferDim = SharedBufferDim();
	const auto temporal = Util::GetTemporal();
	data.FrameCount = frameCount * temporal;

	std::ranges::fill(data.WaterData, float4{});
	if (a_inWorld) {
		const auto& core = Snapshot::Core();
		// The shaders count WaterData's cells from the drawn eye's (SharedData::GetWaterData) and compare its heights with positions
		// relative to that eye. Late look draws from an eye the snapshot never had, which can stand a cell away from the snapshot's,
		// so the 5x5 is taken here around the drawn eye's cell and its heights made relative to it.
		const auto eye = Util::GetEyePosition();
		const int shiftX = static_cast<int>(std::floor(eye.x / 4096.0f)) - core.waterCell[0];
		const int shiftY = static_cast<int>(std::floor(eye.y / 4096.0f)) - core.waterCell[1];
		constexpr int reach = Snapshot::kWaterCells / 2;
		for (int k = -2; k <= 2; ++k)
			for (int i = -2; i <= 2; ++i) {
				const int x = i + shiftX, y = k + shiftY;
				float4 cell(1.0f, 1.0f, 1.0f, -FLT_MAX);
				if (std::abs(x) <= reach && std::abs(y) <= reach) {
					cell = core.water[(x + reach) + (y + reach) * Snapshot::kWaterCells];
					cell.w -= eye.z;
				}
				data.WaterData[(i + 2) + (k + 2) * 5] = cell;
			}
	}

	data.PostWaterComposite = a_inWorld ? globals::features::viewAtmosphere.CompositeState() : 0u;

	auto& upscaling = globals::features::upscaling;

	if (upscaling.loaded) {
		auto upscaleMethod = upscaling.FrameUpscaleMethod();
		const auto display = Util::DisplaySize();
		if (temporal && upscaleMethod != Upscaling::UpscaleMethod::kTAA) {
			// Only a frame that draws the world renders below the display size.
			const auto renderSize = Upscaling::FrameRendersWorld() ? Util::RenderSize() : display;
			data.MipBias = std::log2f(renderSize.x / display.x);
			// DLSS keeps detail a mip sharper.
			if (upscaleMethod == Upscaling::UpscaleMethod::kDLSS)
				data.MipBias -= 1.0f;
		} else {
			data.MipBias = 0;
		}
	} else {
		data.MipBias = 0;
	}
	data.TerrainMipBias = std::min(data.MipBias + terrainBiasEase, 0.0f);
}

void State::UpdateSharedData(bool a_inWorld)
{
	ZoneScopedN("CS.State.UpdateSharedData");
	const auto render = RenderGraph::FrameClock::BeginFrame();
	const bool newRender = std::exchange(sharedDataRender, render) != render;
	if (newRender) {
		// Once a render, since its depth and colour draws need the same mips.
		terrainBiasEase = globals::features::extendedMaterials.TerrainBiasEase();
		MakeSharedData();
	}
	UpdateLateSharedData(a_inWorld);

	{
		ZoneScopedN("CS.State.SharedData.FeatureData");
		const auto data = GetFeatureBufferData(a_inWorld, newRender);
		lastFeatureData.assign(data.begin(), data.end());
	}

	SceneDepth::Note();
}

void State::ClearDisabledFeatures()
{
	disabledFeatures.clear();
}

/** @brief Whether a feature can never be disabled at boot. GetShortName() allocates, so the set is built once. */
static bool IsAlwaysEnabledFeature(const std::string& featureName)
{
	static const auto alwaysEnabled = [] {
		std::unordered_set<std::string> names;
		for (auto* feature : Feature::GetFeatureList())
			if (feature->IsAlwaysEnabled())
				names.insert(feature->GetShortName());
		return names;
	}();
	return alwaysEnabled.contains(featureName);
}

bool State::SetFeatureDisabled(const std::string& featureName, bool isDisabled)
{
	if (IsAlwaysEnabledFeature(featureName)) {
		disabledFeatures.erase(featureName);
		return false;
	}
	bool wasPreviouslyDisabled = disabledFeatures.count(featureName) > 0 ? disabledFeatures[featureName] : false;  // Properly check if it exists
	disabledFeatures[featureName] = isDisabled;

	// Log the change
	if (wasPreviouslyDisabled != isDisabled) {
		logger::info("Set feature '{}' to: {}", featureName, isDisabled ? "Disabled" : "Enabled");
	} else {
		logger::info("Feature '{}' state remains: {}", featureName, isDisabled ? "Disabled" : "Enabled");
	}

	return disabledFeatures[featureName];  // Return the current state instead of the input parameter
}

bool State::IsFeatureDisabled(const std::string& featureName)
{
	if (IsAlwaysEnabledFeature(featureName))
		return false;
	const auto found = disabledFeatures.find(featureName);
	return found != disabledFeatures.end() && found->second;
}

std::unordered_map<std::string, bool>& State::GetDisabledFeatures()
{
	return disabledFeatures;
}

void State::SetFeatureFavorite(const std::string& featureName, bool isFavorite)
{
	if (isFavorite)
		favoriteFeatures[featureName] = true;
	else
		favoriteFeatures.erase(featureName);  // only favorites are stored
}

bool State::IsFeatureFavorite(const std::string& featureName)
{
	const auto found = favoriteFeatures.find(featureName);
	return found != favoriteFeatures.end() && found->second;
}

void State::LoadTheme()
{
	// Load the active preset from SettingsUser.json (already read during State::Load)
	auto presetName = globals::menu->GetSettings().SelectedThemePreset;
	if (presetName.empty()) {
		logger::info("No active theme preset set; skipping preset load");
		return;
	}

	// Ensure default themes exist and theme manager has discovered themes
	globals::menu->CreateDefaultThemes();
	auto themeManager = ThemeManager::GetSingleton();
	if (themeManager && !themeManager->IsDiscovered()) {
		themeManager->DiscoverThemes();
	}

	logger::info("Loading active theme preset: '{}'", presetName);
	if (!globals::menu->LoadThemePreset(presetName)) {
		logger::warn("Failed to load preset '{}', attempting to fall back to 'Default'", presetName);
		if (globals::menu->LoadThemePreset("Default")) {
			globals::menu->GetSettings().SelectedThemePreset = "Default";
			logger::info("Fallback to 'Default' theme succeeded");
		} else {
			logger::warn("Fallback to 'Default' theme failed");
		}
	}
}

bool State::HasDirectionalShadows() const
{
	return !Util::IsInterior() || globals::features::interiorSun.IsActiveInteriorSun();
}
