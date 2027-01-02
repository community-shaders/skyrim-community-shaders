#pragma once

#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>

#include <Buffer.h>
#include <array>
#include <atomic>
#include <d3d11_1.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string_view>

using json = nlohmann::json;

#include "SharedData.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/MenuState.h"
#include "Utils/SettingsEdits.h"
#include <FeatureBuffer.h>

#include <Hooks.h>
#include <unordered_map>
#include <unordered_set>

struct Feature;

// lastSharedData (an alignas(16) block) pads the class.
#pragma warning(push)
#pragma warning(disable: 4324)
class State
{
public:
	static State* GetSingleton()
	{
		static State singleton;
		return &singleton;
	}

	std::string adapterDescription = "";

	spdlog::level::level_enum logLevel = spdlog::level::info;
	bool enableDeveloperMode = false;  ///< Explicit developer mode toggle; also enabled when log level is debug/trace.
	/** @brief Names and values. A published list is replaced, never changed, so a build on another thread can keep its own. */
	using Defines = std::vector<std::pair<std::string, std::string>>;
	using DefinesPtr = std::shared_ptr<const Defines>;

	// Guarded by shaderDefinesMutex; read it through GetDefinesString().
	std::string shaderDefinesString = "";
	DefinesPtr shaderDefines = std::make_shared<const Defines>();  // the user's defines, then the feature defines; needed to avoid dangling pointers
	Defines userShaderDefines;                                     // parsed from shaderDefinesString
	std::vector<std::string> featureShaderDefines;                 // set by features through SetFeatureDefine()
	std::uint64_t shaderDefinesRevision = 1;                       // moves when shaderDefines changes, under the same mutex
	// Guarded by shaderDefinesMutex: the loaded features' common defines as last published, and the whole list the graph's programs build with.
	Defines featureCommonDefines;
	DefinesPtr commonDefines = std::make_shared<const Defines>();
	std::atomic<std::uint64_t> commonDefinesRevision{ 0 };  // moves, under the mutex, before commonDefines or imageSpaceDefines does
	// Guarded by shaderDefinesMutex: the loaded features' ImageSpace defines as last published.
	DefinesPtr imageSpaceDefines = std::make_shared<const Defines>();
	std::mutex shaderDefinesMutex;

	/** @brief The render frame's end, after its Present: feature resets and the render frame counter. */
	void Reset();

	/** @brief Every render's start, after Renderer::Begin's work: the features' state for this render. Render thread. */
	void BeginRender();

	/** @brief CS's own engine writes, once per game update. Game thread, after the snapshot's capture. */
	static void WriteCsEngineState();

	/** @brief The shaders' Timer: game seconds at the render's presentation time, stopped while paused and never past the newest snapshot. */
	float Timer() const;

	/** @brief One-time post-D3D setup: creates resources, probes GPU caps, initializes features. */
	void Setup();

	/**
	 * @brief Which feature owns the HDR tonemap pass this frame.
	 *
	 * Effects11 and Post Processing both replace the vanilla ISHDR tonemap and cannot
	 * coexist: Effects11 skips the whole pass, while Post Processing relies on it running
	 * so ISHDR can take its passthrough branch. Exactly one owner is resolved per frame.
	 */
	enum class TonemapOwner : uint
	{
		kVanilla = 0,         ///< Vanilla ISHDR tonemap runs unmodified.
		kPostProcessing = 1,  ///< Post Processing pipeline drives tonemapping.
		kEffects11 = 2        ///< Effects11 (ENB-compatible) replaces the pass entirely.
	};

	/**
	 * @brief Resolves the tonemap owner for the current render frame (cached once per render frame, from its adopted menus).
	 *
	 * Effects11 wins when both features want the pass, because it applies a whole-preset
	 * look that degrades badly when partially applied. The choice is surfaced in both
	 * feature UIs so the loser is not silently disabled.
	 *
	 * @return The feature owning tonemapping this frame.
	 */
	TonemapOwner GetTonemapOwner();

	/** @brief Puts the frame's tonemap owner into the shared data ISHDR and HDR Display read, when that holds another frame's. */
	void PublishTonemapOwner();

	/** @brief What GetTonemapOwner gives this frame, for a reader earlier in the frame: caches nothing and tells no feature. */
	TonemapOwner PeekTonemapOwner() const;

	/** @brief The owner with these menus open. Caches nothing and tells no feature; the snapshot capture asks with the menus it captured. */
	TonemapOwner TonemapOwnerFor(bool a_mainOrLoadingOpen) const;

	/**
	 * @brief Loads settings: the code's defaults, then enabled Baseline packs, then the user's edits
	 *        from SettingsUser.json.
	 * @param a_allowReload If true, retries once after a parse error.
	 * @return False when the user's edits could not be read or applied, which is logged.
	 */
	bool Load(bool a_allowReload = true);
	/** @brief Writes the user's edits and the core settings to SettingsUser.json. @return False when that failed, which is logged. */
	bool Save();
	/**
	 * @brief Writes every feature's code defaults to FeatureDefaults.json, for reference.
	 * @return The written file, or an empty path if the write failed.
	 */
	std::filesystem::path DumpFeatureDefaults() const;

	/**
	 * @brief Serializes all settings to a JSON object (in-memory, no disk I/O).
	 * @param o_json Output JSON object to populate.
	 */
	void SaveToJson(nlohmann::json& o_json);
	/**
	 * @brief Restores settings from a JSON object (in-memory, no disk I/O).
	 * @param i_json Input JSON object to read from.
	 */
	void LoadFromJson(nlohmann::json& i_json);

	/**
	 * @brief Recombines defaults and the enabled Baseline packs under every loaded feature, keeping the
	 *        user's edits on top. Call after the set of Baseline packs, or their files, changes.
	 */
	void ReapplySettingsLayers();

	/**
	 * @brief Clears the user's edits to one feature, so it shows what defaults and Baseline packs give it.
	 * @param feature A loaded feature.
	 */
	void RestoreFeatureLayers(Feature* feature);

	/** @brief Loaded features whose user edits change settings a Baseline pack also sets. */
	std::vector<Feature*> FindEditsUnderPack(const std::string& packId);

	/** @brief Drops the user's edits to every setting a Baseline pack sets, so the pack shows as authored. */
	void ClearEditsUnderPack(const std::string& packId);

	/**
	 * @brief Whether the user's edits to a feature override settings an enabled Baseline pack sets.
	 * @details Cached per feature; InvalidateEditsUnderBaselines marks the answer stale after an edit.
	 */
	bool HasEditsUnderBaselines(Feature* feature);

	/**
	 * @brief Forgets the cached HasEditsUnderBaselines and HasUserEdits answers for one feature, or every
	 *        feature when null. Call after anything rewrites a feature's settings or its base.
	 */
	void InvalidateEditsUnderBaselines(Feature* feature = nullptr);

	/**
	 * @brief Whether a feature's settings differ from defaults with the enabled Baseline packs applied: the
	 *        edits Restore Defaults clears. Saving does not change the answer.
	 * @details Cached per feature; InvalidateEditsUnderBaselines marks the answer stale.
	 */
	bool HasUserEdits(Feature* feature);

	/**
	 * @brief The edits HasUserEdits answers for: the parts of a feature's settings that differ from GetFeatureBase.
	 * @details Not cached; meant for an on-demand listing rather than every frame.
	 * @return An empty object when the feature has none.
	 */
	nlohmann::json GetUserEdits(Feature* feature);

	/** @brief Fills the HasUserEdits cache for every loaded feature under one scene layer suspension. */
	void PrimeUserEdits();

	/** @brief Bumped whenever a cached HasUserEdits answer may have changed, so callers can tell when to recount. */
	std::uint64_t GetUserEditsRevision() const { return userEditsRevision; }

	/** @brief Drops the user's edits to every setting an enabled Baseline pack sets on one feature. */
	void ClearFeatureEditsUnderBaselines(Feature* feature);

	/** @brief Notes that a feature's settings were edited, without diffing them; for edits still in progress. */
	void MarkSettingsChanged(Feature* feature);

	/** @brief Marks a feature unsaved when its settings differ from what was last saved or loaded, and clears it otherwise. */
	void CheckFeatureSettingsChanged(Feature* feature);

	/** @brief Re-checks the sections that are not feature settings (Menu, General, ...) against the last save or
	 *  load. Cheap enough to call on any frame the main menu edited something. */
	void CheckCoreSettingsChanged();

	/** @brief Core settings, as JSON pointers into the user config, that save themselves when the menu closes and
	 *  never count as unsaved. */
	static constexpr std::array<std::string_view, 6> SELF_SAVING_SETTINGS = {
		"/Menu/RecentFeatures", "/Menu/LastSettingsSection", "/Menu/FeatureListSort", "/Menu/SkipConstraintWarning",
		"/Menu/SkipClearCacheConfirmation", "/Menu/ShowPerformanceOverlay"
	};

	/**
	 * @brief Saves the named core settings that differ from the last save in one write, without a full Save.
	 * @param paths JSON pointers into the user config naming core settings, e.g. "/Menu/RecentFeatures".
	 * @param force Write every named setting, even one equal to the last save (it may be absent from disk).
	 * @return True when nothing differed or the write succeeded.
	 */
	bool SaveCoreSettings(std::span<const std::string_view> paths, bool force = false);

	/**
	 * @brief A feature's settings in the layers beneath the user's edits: defaults with the enabled Baseline packs applied.
	 * @param featureName The feature's GetName().
	 * @return Null when the feature has no settings layers.
	 */
	const nlohmann::json* GetFeatureBase(const std::string& featureName) const
	{
		const auto found = featureBases.find(featureName);
		return found != featureBases.end() ? &found->second : nullptr;
	}

	/**
	 * @brief Whether the user's file or an enabled Baseline pack holds this setting, also when its value is the code's default.
	 * @param key The setting's name at the top of the feature's settings.
	 */
	bool IsSettingChosen(Feature* feature, const std::string& key) const;

	/**
	 * @brief A feature's code defaults, captured on the first load before any settings layer applies.
	 * @param featureName The feature's GetName().
	 * @return Null before the first load or when the feature has no settings.
	 */
	const nlohmann::json* GetFeatureDefaults(const std::string& featureName) const
	{
		const auto found = defaultSettings.find(featureName);
		return found != defaultSettings.end() && found->is_object() ? &*found : nullptr;
	}

	/** @brief True when the user config has changes not yet saved. */
	bool HasUnsavedChanges() const { return !changedFeatures.empty() || coreSettingsChanged; }

	/** @brief Loads the active theme preset from the menu settings. */
	void LoadTheme();

	/**
	 * @brief Sets the global log level and flushes on that level.
	 * @param a_level The spdlog severity level to apply.
	 */
	void SetLogLevel(spdlog::level::level_enum a_level = spdlog::level::info);
	spdlog::level::level_enum GetLogLevel();

	/**
	 * @brief Parses a semicolon-delimited "NAME=VALUE" string into shader defines.
	 * @param defines Semicolon-separated define string (e.g. "FOO=1;BAR=2").
	 */
	void SetDefines(std::string defines);
	/** @brief Adds or removes a feature's own define, which has no value and is not saved or shown in the user's Shader Defines setting. */
	void SetFeatureDefine(std::string_view name, bool enabled);
	/** @brief The defines every shader compiles with: the user's, then the feature defines the user did not set. */
	DefinesPtr GetDefines();
	/** @brief Any thread. Moves each time GetDefines() changes, and only then. Graph programs of an earlier revision are built again. */
	std::uint64_t GetDefinesRevision();
	/** @brief Any thread. What every graph program compiles with after its own defines: GetDefines(), then the features' common defines. */
	DefinesPtr GetCommonDefines();
	/** @brief Any thread. Moves each time GetCommonDefines() or GetImageSpaceDefines() changes, before a build can read the new list. */
	std::uint64_t GetCommonDefinesRevision() const { return commonDefinesRevision.load(std::memory_order_acquire); }
	/** @brief Any thread. The loaded features' defines for ImageSpace shaders. A graph program takes them with CommonDefines::kImageSpaceFeatures. */
	DefinesPtr GetImageSpaceDefines();
	/**
	 * @brief Render owner. Collects the loaded features' common and ImageSpace defines, which builds read on other threads. Whoever changes a
	 * value they follow publishes, then reloads the shaders (ShaderCache::Reload does both).
	 */
	void PublishCommonDefines();
	/** @brief Returns a copy of the normalized define string; safe to call from any thread. */
	std::string GetDefinesString();

	/**
	 * @brief Checks whether developer mode is active.
	 *
	 * Active when Enable Developer Mode is on, or when log level is debug/trace.
	 * Developer mode enables advanced options. Use at your own risk.
	 * @return True if in developer mode.
	 */
	bool IsDeveloperMode();

	/**
	 * @brief Adds UAV access support to a render target.
	 * @param a_targetIndex The render target to modify.
	 * @param a_properties The target's properties (modified in place).
	 */
	void ModifyRenderTarget(RE::RENDER_TARGETS::RENDER_TARGET a_targetIndex, RE::BSGraphics::RenderTargetProperties& a_properties);

	/** @brief Sizes FeatureData and starts the profiler. */
	void SetupResources();

	/**
	 * @brief Strips and rewrites shader descriptor bits for Community Shaders' pipeline.
	 * @param a_shader The shader being compiled.
	 * @param a_vertexDescriptor Vertex descriptor flags (modified in place).
	 * @param a_pixelDescriptor Pixel descriptor flags (modified in place).
	 * @param a_deferred Whether the draw is the deferred pass's, which sets the Deferred flag.
	 */
	void ModifyShaderLookup(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_deferred = false);
	void ModifyShaderLookup(RE::BSShader::Type a_shaderType, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_deferred = false);

	/**
	 * @brief Pixel descriptor bits a shader type reads at runtime although they also take part in the lookup.
	 * @param a_shader Shader whose descriptor is being uploaded.
	 */
	[[nodiscard]] static uint32_t GetRuntimePixelBits(const RE::BSShader& a_shader);

	/** @brief Converts and stores the GPU adapter description from wide string. */
	void SetAdapterDescription(const std::wstring& description);

	/// Size limit of the shader store in MB. It applies at startup, and never evicts what recent starts used.
	/// Atomic: written from the UI thread.
	std::atomic<uint32_t> shaderStoreMaxMB{ 4096 };
	static constexpr uint32_t kShaderStoreMinMB = 512;
	static constexpr uint32_t kShaderStoreMaxMB = 32768;

	/// The game thread's update-rate cap, in updates per second; 0 is uncapped.
	/// Atomic: written from the UI thread, read on the game thread.
	std::atomic<uint32_t> updateRateCap{ 60 };
	static constexpr uint32_t kUpdateRateCapMax = 1000;

	/** @brief Bitflags describing extra shader-specific properties. */
	enum class ExtraShaderDescriptors : uint32_t
	{
		InWorld = 1 << 0,
		IsReflections = 1 << 1,
		IsBeastRace = 1 << 2,
		GrassSphereNormal = 1 << 3,
		IsSun = 1 << 4,
		SuppressExternalEmittance = 1 << 5,
		AdditiveLighting = 1 << 6,
		IsEye = 1 << 7,
		SourceAlphaBlend = 1 << 8,
		NoSkyScattering = 1 << 9,  ///< Cloud layer drawn without Effects11 cloud scattering
		IsAurora = 1 << 10,
		IsMoon = 1 << 11,
		ProjectedTextureIsSRGB = 1 << 12,
		Forward = 1 << 13,  ///< DCLF draw of the engine's blended pass, whose second target takes the color
		IsSecunda = 1 << 14,
		HairNormalFlow = 1 << 16,  ///< Hair normal map holds the normal xy in RG and the flow xy in BA (HairSpecular)
		LeafCards = 1 << 17,       ///< Tree-animated or free-standing two-sided shape: leaf cards when it is also alpha-tested
	};

	/** @brief Bitflags describing extra feature-specific properties related to terrain displacement and material models. */
	enum class ExtraFeatureDescriptors : uint32_t
	{
		THLand0HasDisplacement = 1 << 0,
		THLand1HasDisplacement = 1 << 1,
		THLand2HasDisplacement = 1 << 2,
		THLand3HasDisplacement = 1 << 3,
		THLand4HasDisplacement = 1 << 4,
		THLand5HasDisplacement = 1 << 5,
		ETMaterialModel = 0b111 << 6,
		THLandHasDisplacement = 1 << 9
	};

	bool activeReflections = false;

	// The adopted snapshot's menu states, set at each render frame's Begin (AdoptMenus).
	bool isMainMenuOpen = false;
	bool isLoadingMenuOpen = false;
	bool isMapMenuOpen = false;
	bool isStatsMenuOpen = false;
	bool flatWorldMapLoaded = false;  ///< FlatMapMarkersSSE is loaded, which flat world map mods (e.g. FWMF) rely on
	/** @brief Takes the render frame's menu states from its adopted snapshot. Renderer::Begin, after the adoption. */
	void AdoptMenus(const Snapshot::MenuStates& a_menus)
	{
		isMainMenuOpen = a_menus.main;
		isLoadingMenuOpen = a_menus.loading;
		isMapMenuOpen = a_menus.map;
		isStatsMenuOpen = a_menus.stats;
	}
	/** @brief The map menu is open while a flat world map mod is installed. */
	bool IsFlatWorldMapOpen() const { return isMapMenuOpen && flatWorldMapLoaded; }
	/**
	 * @brief Checks whether the main menu or loading menu is cached as open.
	 * @returns true if either the main menu or loading menu is open, false otherwise.
	 */
	bool IsMainOrLoadingMenuOpen() const { return isMainMenuOpen || isLoadingMenuOpen; }
	/**
	 * @brief Checks whether the main menu or loading menu is open. Any thread.
	 * @param ui Pointer to the UI manager; if non-null, also checks the menu event flags, which can be ahead of the cached ones.
	 * @returns true if the main menu or loading menu is open, false otherwise.
	 */
	bool IsMainOrLoadingMenuOpen(RE::UI* ui) const
	{
		return IsMainOrLoadingMenuOpen() ||
		       (ui && (Util::MenuState::Open(Util::MenuState::Menu::Main) || Util::MenuState::Open(Util::MenuState::Menu::Loading)));
	}
	/** @brief Full-screen menus drawing their own art, which must not be graded by post-process effects. */
	bool IsFullScreenMenuOpen() const { return IsMainOrLoadingMenuOpen() || isMapMenuOpen || isStatsMenuOpen; }

	/**
	 * @brief Fills the shared constants. The first call of a render makes them whole; the later ones write only what changes within a
	 * render (UpdateLateSharedData, and UpdateLateBlocks in FeatureBuffer.cpp). A function of the adopted snapshot's core block
	 * (Snapshot::CoreFrame), CS settings and render state: it reads no engine object.
	 * @param a_inWorld Whether the main world view renders (fills the water tiles and the post-water composite flag).
	 */
	void UpdateSharedData(bool a_inWorld);

	/** @brief SharedData::BufferDim as it stands now: the render size for native's world before the upscale, the display size otherwise. */
	float4 SharedBufferDim();

	/** @brief Puts SharedBufferDim into the shared data, for the passes after the upscale. Render thread. */
	void RefreshBufferDim();
	/** @brief Sets the sky bits of the permutation. The geometry is only a key and is not read. */
	void UpdateSkyShaderPermutation(std::uint32_t a_skyObjectType, const void* a_geometry);
	/**
	 * @brief Checks whether directional shadows are available for the current scene.
	 * @returns true if directional shadows are present, false otherwise.
	 */
	bool HasDirectionalShadows() const;

	/** @brief Permutation.hlsli's block (Permutation, b4). */
	struct PermutationCB
	{
		uint VertexShaderDescriptor;
		uint PixelShaderDescriptor;
		uint ExtraShaderDescriptor;
		uint ExtraFeatureDescriptor;
	};
	STATIC_ASSERT_ALIGNAS_16(PermutationCB);
	static_assert(sizeof(PermutationCB) == 16);

	using SharedDataCB = ::SharedDataCB;

	/** @brief SharedData as UpdateSharedData last filled it. Its readers copy it into buffers of their own. */
	SharedDataCB lastSharedData{};

	/** @brief FeatureData as UpdateSharedData last filled it, read as lastSharedData is. */
	std::vector<std::byte> lastFeatureData;
	/** @brief FeatureData's size, fixed at build time. */
	std::uint32_t featureDataBytes = 0;

	PermutationCB permutationData{};
	void RequestHistoryReset() { historyResetFrame = frameCount + 1u; }
	/** @brief The render frame resets temporal histories: a requested reset, a snapshot event that breaks them, or the game's TAA reset. */
	bool ShouldResetHistory() const;
	/**
	* @brief How many render frames have reset temporal histories, this one included. A history written at another count is from before a
	* break, also when its producer did not run in that frame. Render owner.
	*/
	std::uint32_t HistoryBreaks();

	uint frameCount = 0;
	// Frozen for all views/passes in a frame, including reflection rendering.
	float preExposure = 1.0f;
	float previousPreExposure = 1.0f;
	uint preExposureFrame = UINT_MAX;
	// Thread-safe mirror of frameCount maintained by the render thread.
	// Off-thread readers (MCP listener, future telemetry) must read this
	// instead of touching frameCount directly to avoid a data race.
	std::atomic<uint32_t> frameCountAtomic{ 0 };

	void ClearDisabledFeatures();
	bool SetFeatureDisabled(const std::string& featureName, bool isDisabled);
	bool IsFeatureDisabled(const std::string& featureName);
	std::unordered_map<std::string, bool>& GetDisabledFeatures();
	void SetFeatureFavorite(const std::string& featureName, bool isFavorite);
	bool IsFeatureFavorite(const std::string& featureName);

	std::unordered_map<std::string, bool> disabledFeatures;
	std::unordered_map<std::string, bool> favoriteFeatures;
	std::mutex m_mutex;

private:
	/// The code's defaults, captured on the first load; the bottom settings layer.
	nlohmann::json defaultSettings;
	/// Per feature (keyed by GetName()): defaults with the enabled Baseline packs applied. The user's
	/// edits are what a feature's settings differ from this by.
	std::unordered_map<std::string, nlohmann::json> featureBases;
	/// Per feature: the cached HasEditsUnderBaselines answer.
	std::unordered_map<std::string, bool> editsUnderBaselines;
	/// Per feature: the cached HasUserEdits answer.
	std::unordered_map<std::string, bool> userEdits;
	/// See GetUserEditsRevision().
	std::uint64_t userEditsRevision = 0;
	/// Per feature: the edits SettingsUser.json holds, kept for features that are not loaded so a save
	/// carries them over untouched.
	std::unordered_map<std::string, nlohmann::json> userFeatureEdits;
	/// Per feature: edits the user handed back to the layers since the last save or load. The next save drops them.
	std::unordered_map<std::string, Util::Settings::ReleasedEdits> releasedFeatureEdits;

	/** @brief Defaults with the enabled Baseline packs applied, for one feature. */
	nlohmann::json BuildFeatureBase(Feature* feature);
	/** @brief The part of a feature's settings that differs from its base: the user's edits. */
	nlohmann::json DiffFromFeatureBase(const std::string& featureName, const nlohmann::json& current) const;
	/** @brief Strips a config to user edits; returns them for Save to commit. */
	std::unordered_map<std::string, nlohmann::json> KeepOnlyUserEdits(nlohmann::json& settings) const;
	/** @brief A loaded feature's edits to save: what differs from its base and what the user's file already holds, less the released edits. */
	nlohmann::json FeatureEditsToSave(const std::string& featureName, const nlohmann::json& current) const;

	/** @brief Writes the sections that are not feature settings; the caller holds m_mutex. */
	void SaveCoreToJson(nlohmann::json& settings);
	/** @brief What SaveCoreToJson writes, to tell whether those sections changed. */
	nlohmann::json CaptureCoreSettings();
	/** @brief Clears the unsaved state after the user config was written or read. */
	void MarkSettingsSaved();
	/** @brief Drops a feature's edits to the settings packData sets, so those show the pack's values.
	 *  The caller holds a SceneLayerGuard. */
	void DropEditsUnder(Feature* feature, const nlohmann::json& packData);

	/// GetName() of each feature whose settings differ from the last save or load.
	std::unordered_set<std::string> changedFeatures;
	bool coreSettingsChanged = false;
	bool featuresSetUp = false;  ///< The loaded features have their resources: no other feature can start before a restart.

	/** @brief Rebuilds shaderDefines from the user's and the feature defines; the caller holds shaderDefinesMutex. */
	void PublishShaderDefines();
	/** @brief Makes commonDefines from shaderDefines and featureCommonDefines; the caller holds shaderDefinesMutex. */
	void JoinCommonDefines();
	/// The core sections as last saved or loaded; partial saves patch it.
	nlohmann::json savedCore;

	std::optional<TonemapOwner> tonemapOwner;
	Snapshot::RenderTick tonemapOwnerFrame;  // the render frame tonemapOwner was resolved in
	/** @brief lastSharedData for a new render, but the late fields. */
	void MakeSharedData();
	/**
	 * @brief The fields that differ between a render's points: the target size and what upscaling and TAA read (the upscale comes between
	 * the world and the UI), and the water cells and the water composite, which only the world has.
	 */
	void UpdateLateSharedData(bool a_inWorld);
	std::uint64_t sharedDataRender = UINT64_MAX;  // the FrameClock frame MakeSharedData last ran in
	float terrainBiasEase = 0.0f;                 // ExtendedMaterials::TerrainBiasEase in that frame
	uint historyResetFrame = UINT_MAX;
	uint historyBreakFrame = UINT_MAX;  // the frame historyBreaks last counted
	std::uint32_t historyBreaks = 0;
};
#pragma warning(pop)
