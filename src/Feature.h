#pragma once

#include "FeatureCategories.h"
#include "FeatureConstraints.h"
#include "FeatureVersions.h"
#include "I18n/I18n.h"
#include "Utils/RestartSettings.h"

#include <filesystem>
#include <map>
#include <span>
#include <string_view>
#ifdef TRACY_ENABLE
#	include <Tracy/Tracy.hpp>
#endif

struct SharedLighting;

struct Feature
{
	/** @brief A setting the Go To palette lists for a feature, for controls the settings catalog cannot see. */
	struct SettingSearchEntry
	{
		std::string id;                       ///< Stable per feature; keys the recent picks
		std::string label;                    ///< Shown as the result title
		std::string description;              ///< Extra searchable text
		std::function<void()> focusCallback;  ///< Runs when the palette queues the feature page, before it draws; set state for the next draw rather than assume the page is open
	};
	/** @brief Override to list settings the Go To palette should find; none by default. */
	virtual std::vector<SettingSearchEntry> GetSettingsSearchEntries() { return {}; }

	// Restart-required settings introspection. Default: none.
	// Features with restart-gated fields override these to expose them to UI
	// helpers and MCP/RemoteControl without per-feature glue.
	virtual std::span<const Util::Settings::RestartFieldInfo> GetRestartRequiredFields() const { return {}; }
	/**
 * Retrieves the boot configuration value for a given JSON key.
 * @param jsonKey The JSON key identifying which boot value to retrieve.
 * @returns A pointer to the boot configuration value, or nullptr if not defined.
 */
	virtual const void* GetBootValue(std::string_view /*jsonKey*/) const { return nullptr; }
	/**
 * Retrieves the raw settings data blob.
 * @return Pointer to the settings blob data, or nullptr if unavailable.
 */
	virtual const void* GetSettingsBlob() const { return nullptr; }
	virtual size_t GetSettingsBlobSize() const { return 0; }

	// Nexus Mods base URL for Skyrim Special Edition
	static constexpr std::string_view NEXUS_BASE_URL = "https://www.nexusmods.com/skyrimspecialedition/mods/";
	bool loaded = false;
	// Whether the feature .ini is present on disk. Unlike `loaded` this stays true for
	// features disabled at boot, so they remain reachable in the UI.
	bool installed = false;
	std::string version;
	std::string failedLoadedMessage;

	virtual std::string GetName() = 0;
	virtual std::string GetShortName() = 0;
	virtual std::string GetDisplayName() { return GetName(); }

	/** @brief Names a renamed feature was saved under before, so a user's settings and boot toggle carry over. */
	struct LegacyNames
	{
		std::string name;       ///< Former GetName(): the key of its settings in the user config
		std::string shortName;  ///< Former GetShortName(): the key of its Disable at Boot toggle
	};
	/** @brief The feature's names before a rename; empty when it was never renamed. */
	virtual LegacyNames GetLegacyNames() const { return {}; }
	virtual std::string GetFeatureModLink() { return ""; }
	virtual std::string_view GetShaderDefineName() { return ""; }

	/** @brief Gets additional shader define key-value pairs for this feature. */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() { return {}; }
	// Names and values must outlive queued compilations; explicit caller defines take precedence.
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetCommonShaderDefines() { return {}; }

protected:
	/** @brief Builds a full Nexus Mods URL from a numeric mod ID. */
	static std::string MakeNexusModURL(std::string_view modId) noexcept
	{
		std::string url;
		url.reserve(NEXUS_BASE_URL.size() + modId.size());
		url.append(NEXUS_BASE_URL);
		url.append(modId);
		return url;
	}

public:
	virtual bool HasShaderDefine(RE::BSShader::Type) { return false; }

	/**
	 * @brief Whether the feature is a CORE feature.
	 *
	 * Core features appear under "Core Features" in the UI. If a "CORE" file
	 * is present in the feature folder root, the feature is bundled into the
	 * main CS zip and automatically considered core.
	 */
	virtual bool IsCore() const
	{
		return FeatureVersions::FEATURE_CORE_NAMES.contains(const_cast<Feature*>(this)->GetShortName());
	}

	/**
	 * @brief Gets the category for UI grouping (e.g., "Terrain", "Lighting", "Characters").
	 *
	 * Core features are distributed to their respective categories.
	 */
	virtual std::string_view GetCategory() const { return FeatureCategories::kOther; }

	/**
	 * Release maturity stage, declared via the feature .ini (Alpha/Beta flags) and
	 * baked into FeatureVersions.h at build time. Alpha takes precedence over Beta.
	 */
	enum class ReleaseStage
	{
		Release,
		Beta,
		Alpha
	};

	virtual ReleaseStage GetReleaseStage() const
	{
		const auto name = const_cast<Feature*>(this)->GetShortName();
		if (FeatureVersions::FEATURE_ALPHA_NAMES.contains(name))
			return ReleaseStage::Alpha;
		if (FeatureVersions::FEATURE_BETA_NAMES.contains(name))
			return ReleaseStage::Beta;
		return ReleaseStage::Release;
	}

	bool IsAlpha() const { return GetReleaseStage() == ReleaseStage::Alpha; }
	bool IsBeta() const { return GetReleaseStage() == ReleaseStage::Beta; }

	/**
	 * Whether the feature has yet to ship, declared via `Unreleased = True` in the
	 * feature .ini and baked into FeatureVersions.h at build time. Orthogonal to
	 * ReleaseStage: it gates UI visibility only, and carries no marker of its own.
	 */
	bool IsUnreleased() const { return FeatureVersions::FEATURE_UNRELEASED_NAMES.contains(const_cast<Feature*>(this)->GetShortName()); }

	/**
	 * Whether an unreleased feature must stay out of the UI entirely. Unreleased
	 * features only surface once their .ini is installed, so a shipped build never
	 * advertises work in progress; once installed they render like any other feature.
	 */
	bool IsHiddenUnreleased() const { return !installed && IsUnreleased(); }

	/**
	 * Whether the feature is disabled at boot by default (before any user override).
	 * Only pre-release CORE features start disabled, since they ship with the base mod
	 * without the user asking for them. A pre-release addon is installed deliberately,
	 * so it starts enabled. Users can flip either via the "Disable at Boot" menu.
	 */
	virtual bool IsDisabledByDefault() const { return IsCore() && GetReleaseStage() != ReleaseStage::Release; }

	/** @brief Whether the feature can never be disabled at boot, e.g. infrastructure other features rely on. */
	virtual bool IsAlwaysEnabled() const { return false; }

	/** @brief Whether the feature persists through the shared settings JSON rather than its own store. */
	virtual bool UsesMainSettings() const { return true; }

	/**
	 * Whether the feature will show up in the GUI menu
	 */
	virtual bool IsInMenu() const { return true; }

	/**
	 * @brief Whether the feature gets its own entry in the menu's feature list.
	 *
	 * False for a feature drawn inside a built-in page instead (the Performance Overlay lives on the
	 * Profiling page). Such a feature stays in the menu everywhere else: scene settings, presets, search tools.
	 */
	virtual bool IsInFeatureList() const { return IsInMenu(); }

	/**
	 * Whether to print the INI version missing message when this feature is unloaded
	 */
	virtual bool DrawFailLoadMessage() const { return true; }

	/**
	 * @brief Gets the feature summary and key features for hover tooltip and unloaded UI.
	 * @return Pair of {description, key feature bullet points}.
	 */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() { return {}; }

	/** @brief Once, on the game thread, when the device and the render graph exist. Set the feature's graph port up here. A failure is fatal. */
	virtual void SetupResources() {}
	/** @brief As SetupResources, after every loaded feature's. */
	virtual void PostSetupResources() {}
	virtual void ModifySharedLighting(SharedLighting&) {}

	/** @brief Render thread, after each present: the feature's state of the frame that was just shown. */
	virtual void Reset() {}

	virtual void DrawSettings() {}

	/** @brief Opt-in: whether the feature page shows a Debug section (see Util::DebugSection). */
	virtual bool HasDebugSection() const { return false; }

	/** @brief Draws the Debug section body; only called when HasDebugSection() is true. Use Util::DebugSection. */
	virtual void DrawDebugSection() {}

	/** @brief Draws the UI shown when this feature failed to load. */
	virtual void DrawUnloadedUI();

	/**
	 * @brief Render thread, at each render's start: after the snapshot, the settings and the camera are taken and before the render's first
	 * shared constants (State::BeginRender). For the state a feature makes once for the whole render. Also in renders without a world.
	 */
	virtual void BeginRender() {}

	// The three below run on the render thread, once per render, just before the anchor of the same name (FrameAnchors.h). A render can
	// repeat or skip a game update (Snapshot::GameStep). For CPU work only: a draw or dispatch made here is dropped, GPU work is a graph pass.

	/** @brief Before the frame's reflection cubemap faces. */
	virtual void ReflectionsPrepass() {}

	/** @brief After the Z-prepass and before the G-buffer. */
	virtual void Prepass() {}

	/** @brief After the shadow maps and before the Z-prepass. */
	virtual void EarlyPrepass() {}

	/**
	 * @brief Called during disk-cache shader loading to generate additional shader permutations.
	 *
	 * Invoked once per BSShader load when the shader cache is in disk-cache mode.
	 * Features can override this to inject custom permutation descriptors into the
	 * shader cache so that feature-specific technique variants are compiled and stored.
	 * This is a cold path (disk I/O, not per-frame); performance is not critical here.
	 *
	 * @param shader The BSShader being loaded.
	 */
	virtual void GenerateShaderPermutations(RE::BSShader*) {}

	/** @brief Main thread, at SKSE's Load: the earliest point, only for critical hooks like D3D. */
	virtual void Load() {}

	/** @brief Main thread, after the game's data files are loaded. */
	virtual void DataLoaded() {}

	/**
	 * @brief Main thread, render thread parked: the game is about to free every form and load them again (Util::FormReload). Let go
	 * of every form pointer, and of data built from forms.
	 */
	virtual void FormsUnloading() {}

	/** @brief Main thread, render thread parked: the game has loaded its forms again. Their IDs may have changed. */
	virtual void FormsReloaded() {}

	/** @brief Main thread, before a save loads or a new game starts: forget the session. */
	virtual void GameReset() {}

	/** @brief Main thread, after a save has loaded. */
	virtual void GameLoaded() {}

	/** @brief Main thread, after every SKSE plugin finished PostLoad. */
	virtual void PostPostLoad() {}

	/**
	 * @brief Loads the feature from its INI file and JSON settings.
	 *
	 * Validates the INI version against FeatureVersions, sets the loaded flag,
	 * and delegates to LoadSettings on success.
	 * @param o_json Root JSON object containing per-feature settings sections.
	 */
	void Load(json& o_json);

	void Save(json& o_json);
	virtual void SaveSettings(json&) {}
	virtual void LoadSettings(json&) {}
	/**
	 * @brief Loads a whole settings document that differs from the current settings only in a few objects.
	 *
	 * Scene blends call this many times a second, so a feature with many settings overrides it to read only those objects.
	 * If it throws, the caller loads the previous document with LoadSettings.
	 * @param a_changed The innermost object of each changed value, as "cloudLayer/wind", or the member itself at the root. Sorted, no repeats.
	 */
	virtual void LoadChangedSettings(json& a_document, [[maybe_unused]] std::span<const std::string_view> a_changed) { LoadSettings(a_document); }
	/** @brief Entry schema of each map setting whose keys are data, by setting path. */
	virtual json GetSettingMapEntrySchemas() const { return nullptr; }
	/**
	 * @brief Adds the files an exported preset must ship for these settings to work.
	 * @param a_settings Shaped like SaveSettings output, but may hold only some of the settings.
	 * @param a_files Filled with path inside the preset -> file to copy there.
	 */
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const
	{
		(void)a_settings;
		(void)a_files;
	}
	virtual void RestoreDefaultSettings() {}

	/** @brief Rewrites defaults that depend on the current settings, so a middle-click reset restores the right value.
	 *  @param a_defaults The feature's default settings, in the shape SaveSettings writes. */
	virtual void ApplyContextualDefaults(json& a_defaults) const { (void)a_defaults; }

	/**
	 * @brief Toggles the "disabled at boot" state for this feature.
	 * @return The new disabled state (true = disabled at boot).
	 */
	virtual bool ToggleAtBootSetting();

	/** @brief Why the menu's on/off toggle is locked this session. Both are null when it is not locked. */
	struct BootToggleLock
	{
		const char* note = nullptr;  // short, shown in place of the toggle's caption
		const char* why = nullptr;   // the toggle's tooltip
	};

	/** @brief A locked toggle is drawn disabled, and the feature's ToggleAtBootSetting should refuse the change too. */
	virtual BootToggleLock GetBootToggleLock() const { return {}; }

	/**
	 * Weather analysis configuration for features that want to provide weather analysis.
	 * If sectionName is empty, the feature will not appear in weather analysis UI.
	 * Features should populate this struct to opt-in to weather analysis display.
	 */
	struct WeatherAnalysisConfig
	{
		std::string sectionName;             // Display name for the collapsible section (empty = no weather analysis)
		std::function<void()> drawFunction;  // Custom draw function for weather analysis content

		// Constructor for easy initialization
		WeatherAnalysisConfig() = default;
		WeatherAnalysisConfig(const std::string& name, std::function<void()> drawFunc) :
			sectionName(name), drawFunction(std::move(drawFunc)) {}
	};

	/**
	 * Get weather analysis configuration for this feature.
	 * Returns empty sectionName by default (no weather analysis).
	 * Features should override this to provide their weather analysis section name and draw function.
	 */
	virtual WeatherAnalysisConfig GetWeatherAnalysisConfig() const { return {}; }

	/**
	 * @brief Returns constraints this feature imposes on other features' settings
	 *
	 * Features override this to declare runtime incompatibilities with other features.
	 * The constraint system will automatically:
	 * - Force the target setting to the specified value
	 * - Disable the UI control for the constrained setting
	 * - Show a tooltip explaining which features caused the constraint
	 *
	 * @return Vector of constraints this feature currently imposes (empty if none)
	 */
	virtual std::vector<FeatureConstraints::Constraint> GetActiveConstraints() const { return {}; }

	/** @brief Invalidates any cached compiled shaders owned by this feature. */
	virtual void ClearShaderCache() {}

	static const std::vector<Feature*>& GetFeatureList();

	/**
	 * @brief Finds a loaded feature by its short name.
	 *
	 * @param shortName The short name to search for.
	 * @return Pointer to the feature if found and loaded, nullptr otherwise.
	 */
	static Feature* FindFeatureByShortName(const std::string& shortName);

	/** @brief Unlike FindFeatureByShortName, also finds features that are not loaded. */
	static Feature* FindAnyFeatureByShortName(const std::string& shortName);

	/**
	 * @brief Maps a renamed feature's former short name to its current one, so files written before the rename (packs,
	 * Baseline files, saved favourites and boot toggles) still reach it.
	 *
	 * @param shortName A short name as stored.
	 * @return The current short name, or shortName unchanged when no feature was renamed from it.
	 */
	static std::string CurrentShortName(const std::string& shortName);

	/**
	 * @brief Gets sorted short names of all loaded features that appear in the menu.
	 *
	 * @return Sorted vector of short name strings.
	 */
	static std::vector<std::string> GetLoadedFeatureNames();

	// Feature utility functions
	/**
	 * @brief Gets the minimum required version for a feature as a formatted string.
	 * @param shortName The short name of the feature.
	 * @return Formatted version string, or "unknown" if the feature is not in FEATURE_MINIMAL_VERSIONS.
	 */
	static std::string GetFeatureRequiredVersion(const std::string& shortName);

	/**
	 * @brief Checks if a feature has a minimum required version defined.
	 * @param shortName The short name of the feature.
	 * @param outVersion If non-null, receives the minimum version when found.
	 * @return True if the feature exists in FEATURE_MINIMAL_VERSIONS.
	 */
	static bool IsFeatureKnown(const std::string& shortName, REL::Version* outVersion = nullptr);

	/** @brief Writes "<a_shortName>::<a_method>" into a_buffer without allocating, truncating to fit; returns a_buffer. */
	static const char* FormatZoneName(std::span<char> a_buffer, std::string_view a_shortName, std::string_view a_method) noexcept
	{
		if (a_buffer.empty())
			return a_buffer.data();

		std::size_t length = 0;
		for (const auto part : { a_shortName, std::string_view("::"), a_method }) {
			const auto count = std::min(part.size(), a_buffer.size() - 1 - length);
			std::memcpy(a_buffer.data() + length, part.data(), count);
			length += count;
		}
		a_buffer[length] = '\0';
		return a_buffer.data();
	}

	/**
	 * @brief Invokes a callback on every loaded feature with optional Tracy profiling.
	 * @param methodName Label for the Tracy zone (e.g. "Reset", "Prepass").
	 * @param callback Callable receiving a Feature* for each loaded feature.
	 */
	template <typename Func>
	static inline void ForEachLoadedFeature([[maybe_unused]] std::string_view methodName, Func&& callback)
	{
		for (auto* feature : GetFeatureList()) {
			if (!feature->loaded)
				continue;
#ifdef TRACY_ENABLE
			const bool tracy = TracyIsConnected;
			char name[128];
			name[0] = '\0';  // the zone measures it without a connection too
			if (tracy)
				FormatZoneName(name, feature->GetShortName(), methodName);
			ZoneTransientN(___tracy_feature_zone, name, tracy);
#endif
			callback(feature);
		}
	}
};
