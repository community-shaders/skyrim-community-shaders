#pragma once

#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>
#include <Tracy/TracyD3D11.hpp>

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
#include <FeatureBuffer.h>

#include <Hooks.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

struct Feature;

// lastSharedData (an alignas(16) block) pads the class.
#pragma warning(push)
#pragma warning(disable: 4324)
class State
{
public:
	State()
	{
		std::lock_guard<std::mutex> lock(statsMutex);
		for (auto& v : smoothDrawCalls) v = 0.0;
		for (auto& v : drawCalls) v = 0;
		for (auto& v : frameTimePerType) v = 0.0f;
		for (auto& v : smoothFrameTimePerType) v = 0.0f;
		for (auto& v : enabledClasses) v = true;

		// Initialize QueryPerformanceCounter frequency
		frameTimingFrequency.QuadPart = 0;
		frameStartTime.QuadPart = 0;
	}
	/** @brief Acquires the stats mutex and returns a scoped lock guard. */
	std::lock_guard<std::mutex> Lock() { return std::lock_guard<std::mutex>(statsMutex); }

	static State* GetSingleton()
	{
		static State singleton;
		return &singleton;
	}

	bool enabledClasses[RE::BSShader::Type::Total - 1];
	bool enablePShaders = true;
	bool enableVShaders = true;
	bool enableCShaders = true;

	bool updateShader = true;
	bool settingCustomShader = false;
	RE::BSGraphics::VertexShader* customVertexShader = nullptr;
	RE::BSGraphics::PixelShader* customPixelShader = nullptr;
	RE::BSShader* currentShader = nullptr;
	std::string adapterDescription = "";

	uint32_t currentVertexDescriptor = 0;
	uint32_t currentPixelDescriptor = 0;
	spdlog::level::level_enum logLevel = spdlog::level::info;
	bool enableDeveloperMode = false;  ///< Explicit developer mode toggle; also enabled when log level is debug/trace.
	// Guarded by shaderDefinesMutex; read it through GetDefinesString().
	std::string shaderDefinesString = "";
	std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> shaderDefines = std::make_shared<const std::vector<std::pair<std::string, std::string>>>();  // the user's defines, then the feature defines; needed to avoid dangling pointers
	std::vector<std::pair<std::string, std::string>> userShaderDefines;  // parsed from shaderDefinesString
	std::vector<std::string> featureShaderDefines;                       // set by features through SetFeatureDefine()
	// Guarded by shaderDefinesMutex. Moves when shaderDefines changes; each revision's list is kept (GetDefinesAt).
	std::uint64_t shaderDefinesRevision = 1;
	std::vector<std::shared_ptr<const std::vector<std::pair<std::string, std::string>>>> shaderDefinesHistory{ shaderDefines };  // index: revision - 1
	std::mutex shaderDefinesMutex;

	double smoothDrawCalls[RE::BSShader::Type::Total + 1];
	int drawCalls[RE::BSShader::Type::Total + 1];

	// Frame time tracking per shader type (in milliseconds)
	float frameTimePerType[RE::BSShader::Type::Total + 1];        ///< Per-type frame time in milliseconds.
	float smoothFrameTimePerType[RE::BSShader::Type::Total + 1];  ///< EMA-smoothed per-type frame time in milliseconds.
	float smoothPresentTimeMs = 0.0f;                             ///< EMA-smoothed CPU time blocked in Present, in milliseconds.

	// Timing state for per-type frame time tracking using QueryPerformanceCounter
	LARGE_INTEGER frameTimingFrequency;
	LARGE_INTEGER frameStartTime;
	bool frameTimingActive = false;

	/**
	 * @brief Per-draw-call hook: updates feature state, constant buffers, and overlay.
	 * @param a_isCompute True when the engine is setting up a compute dispatch rather than a draw.
	 */
	void Draw(bool a_isCompute);

	/**
	 * @brief The sun's shadow mask draw (a Utility RenderShadowmask pass): the features that take the shadow cascades from it
	 * (a_shadowMap, its t4) take them now. Draw calls it for a draw that reaches D3D11, and Drawcall Limit Fix's shadow mask family
	 * for a draw it takes onto the render graph (that draw never reaches SetDirtyStates' hook). Render thread.
	 */
	void OnShadowMaskDraw(ID3D11ShaderResourceView* a_shadowMap);
	/** @brief Accumulates per-shader-type draw call counts and frame timing for the performance overlay. */
	void Debug();
	/** @brief Drain transitions before the frame's first rendering pass. */
	void DispatchSceneTransitions();
	/**
	 * @brief The render frame's end, after its Present: feature resets, menu state, descriptor tracking, the render frame
	 * counter (frameCount). Game time is not here: it is the adopted snapshot's (Timer).
	 */
	void Reset();

	/**
	 * @brief CS's own engine writes, once per game update: Landscape Seams Fix's geometry release, the sun's shadow mask bits,
	 * reflections on water only and the "improved" snow shader off. Plain D3D11 makes them in Reset, the graph modes on the
	 * game side after the capture (Snapshot/SideEffects).
	 */
	static void WriteCsEngineState();

	/**
	 * @brief The shaders' Timer: game seconds at the render's presentation time (Snapshot::PresentationClock::GameTime), stopped while
	 * paused. It moves every render between the adopted snapshots' game times, never past the newest, so a dropped snapshot loses none.
	 */
	float Timer() const;

	/** @brief Selects sphere-normal lighting and TruePBR for the next grass draw. */
	void SetGrassFlags(bool sphereNormal, bool pbr);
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
		kVanilla = 0,                ///< Vanilla ISHDR tonemap runs unmodified.
		kPostProcessing = 1,         ///< Post Processing pipeline drives tonemapping.
		kEffects11 = 2,              ///< Effects11 (ENB-compatible) replaces the pass entirely.
		kPostProcessingFallback = 3  ///< ISHDR receives raw scene color after a failed Post Processing pass.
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

	/// Publishes the tone pass result to ISHDR and HDR Display without changing frame ownership.
	void SetPostProcessingFallback(bool fallback);
	bool IsPostProcessingFallback() const { return postProcessingFallback; }

	/**
	 * @brief The tonemap owner GetTonemapOwner resolves this frame, without resolving it: the cached owner when it was resolved, else
	 * what it would resolve to now. Nothing is cached and no feature is told, so a reader earlier in the frame (the frame description)
	 * changes nothing.
	 */
	TonemapOwner PeekTonemapOwner() const;

	/**
	 * @brief The owner the tonemap would have with the main or loading menu open or not. Caches nothing and tells no feature. The
	 * snapshot capture asks with the menus it captured: the cached owner is the render frame's, resolved with that frame's menus.
	 */
	TonemapOwner TonemapOwnerFor(bool a_mainOrLoadingOpen) const;

	/**
	 * @brief Dispatches the HDR tonemap pass to the resolved owner.
	 * @param a_input Render target holding the scene color to tonemap.
	 * @param a_output Render target receiving the tonemapped result.
	 * @return True if the vanilla pass was fully replaced and must not be invoked.
	 */
	bool HandlePostProcessing(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output);

	/**
	 * @brief Loads settings: the code's defaults, then enabled Baseline packs, then the user's edits
	 *        from SettingsUser.json.
	 * @param a_allowReload If true, retries once after a parse error.
	 */
	void Load(bool a_allowReload = true);
	/** @brief Writes the user's edits and the core settings to SettingsUser.json. */
	void Save();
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
	/** @brief No-op kept for backward compatibility; theme is now saved with user settings. */
	void SaveTheme();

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
	/**
	 * @brief Adds or removes a feature's own define. Feature defines are compiled after the user's, but are not
	 * part of the user's Shader Defines setting, so they are never saved or shown in it.
	 * @param name The define's name, compiled without a value.
	 * @param enabled Whether the define is added or removed.
	 */
	void SetFeatureDefine(std::string_view name, bool enabled);
	/** @brief The defines every shader compiles with: the user's, then the feature defines the user did not set. */
	std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> GetDefines();
	/**
	 * @brief Any thread. Moves each time GetDefines() changes, and only then. Graph programs built at an earlier revision are
	 * built again (RenderGraphRuntime::ServicePipelineReload).
	 */
	std::uint64_t GetDefinesRevision();
	/** @brief Any thread. GetDefines() as it was at a revision, or null for a revision there never was. */
	std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> GetDefinesAt(std::uint64_t revision);
	/** @brief Returns a copy of the normalized define string; safe to call from any thread. */
	std::string GetDefinesString();

	/**
	 * @brief Checks whether the given shader type is enabled.
	 * @param a_type The type of shader to check.
	 * @return True if the shader type is enabled.
	 */
	bool ShaderEnabled(const RE::BSShader::Type a_type);

	/**
	 * @brief Checks whether the given shader is enabled.
	 * @param a_shader The shader to check.
	 * @return True if the shader is enabled.
	 */
	bool IsShaderEnabled(const RE::BSShader& a_shader);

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

	/** @brief Allocates constant buffers, Tracy context, and profiler resources. */
	void SetupResources();

	/**
	 * @brief Logs per-format support for D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD.
	 *
	 * We perform typed UAV loads on a number of non-guaranteed formats; on GPUs
	 * that lack TypedUAVLoadAdditionalFormats those reads return undefined data.
	 * Called once at startup; emits one info line per supported format and one
	 * warn line per unsupported format with the feature that needs it.
	 */
	void CheckTypedUAVLoadSupport();
	/**
	 * @brief Strips and rewrites shader descriptor bits for Community Shaders' pipeline.
	 * @param a_shader The shader being compiled.
	 * @param a_vertexDescriptor Vertex descriptor flags (modified in place).
	 * @param a_pixelDescriptor Pixel descriptor flags (modified in place).
	 * @param a_forceDeferred If true, forces the Deferred flag regardless of current pass.
	 */
	void ModifyShaderLookup(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_forceDeferred = false);
	void ModifyShaderLookup(RE::BSShader::Type a_shaderType, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_forceDeferred = false);

	/**
	 * @brief Pixel descriptor bits a shader type reads at runtime although they also take part in the lookup.
	 * @param a_shader Shader whose descriptor is being uploaded.
	 */
	[[nodiscard]] static uint32_t GetRuntimePixelBits(const RE::BSShader& a_shader);

	/** @brief Whether perf events reach a consumer: an attached capture tool, a connected Tracy client, or an Nsight Perf pass. */
	[[nodiscard]] bool PerfEventsConsumed() const;
	/** @brief Whether Frame Annotations' per-draw events are worth building: the setting is on and consumed. */
	[[nodiscard]] bool AnnotateDraws() const { return frameAnnotations && PerfEventsConsumed(); }
	/** @brief Opens a named GPU performance event (D3D annotation + Tracy zone). */
	void BeginPerfEvent(std::string_view title);
	/** @brief Closes the most recent GPU performance event. */
	void EndPerfEvent();
	/** @brief Inserts a single-point GPU performance marker. */
	void SetPerfMarker(std::string_view title);

	/** @brief Converts and stores the GPU adapter description from wide string. */
	void SetAdapterDescription(const std::wstring& description);

	bool frameAnnotations = false;
	// The saved "Frame Annotations" value while the GPU event timers or counters force annotations on.
	std::optional<bool> frameAnnotationsSetting;
	/** @brief Debugger events are being emitted (Frame Annotations, or a capture tool is attached). */
	bool debuggerEvents = false;

	// Pass D3DCOMPILE_PARTIAL_PRECISION to fxc. With explicit min16float types this is
	// mostly belt-and-braces in SM5, but it lets the compiler downgrade unmarked float
	// ops to FP16 where it can prove safety. On by default; toggle off when reversing
	// shaders or chasing a precision bug.
	// Atomic: written from the UI thread, read from compilation pool workers.
	std::atomic_bool enablePartialPrecision{ false };

	// Pass D3DCOMPILE_AVOID_FLOW_CONTROL to fxc. Forces the compiler to flatten branches
	// into predicated ops instead of using dynamic flow control. Can win on uniform-branch
	// or short-body branches; can lose on long divergent branches that vanilla flow
	// control would skip. Transient (session-only); not saved to config because the
	// right setting depends on the current scene/work, not the user.
	// Atomic: written from the UI thread, read from compilation pool workers.
	std::atomic_bool enableAvoidFlowControl{ false };

	/// Size limit of the shader store in MB. It applies at startup, and never evicts what recent starts used.
	/// Atomic: written from the UI thread.
	std::atomic<uint32_t> shaderStoreMaxMB{ 4096 };
	static constexpr uint32_t kShaderStoreMinMB = 512;
	static constexpr uint32_t kShaderStoreMaxMB = 32768;

	/// The game thread's update-rate cap, in updates per second; 0 is uncapped. It paces routed
	/// updates while native's render thread renders them (Snapshot::PaceGameUpdate).
	/// Atomic: written from the UI thread, read on the game thread.
	std::atomic<uint32_t> updateRateCap{ 60 };
	static constexpr uint32_t kUpdateRateCapMax = 1000;

	uint lastVertexDescriptor = 0;
	uint lastPixelDescriptor = 0;
	uint modifiedVertexDescriptor = 0;
	uint modifiedPixelDescriptor = 0;
	uint lastModifiedVertexDescriptor = 0;
	uint lastModifiedPixelDescriptor = 0;
	uint lastExtraDescriptor = 0;
	uint lastExtraFeatureDescriptor = 0;

	/**
	 * Updates Lighting shader permutation state from the current render pass.
	 * @param a_pass The Lighting render pass whose blend state should be inspected.
	 */
	void UpdateLightingShaderPermutation(RE::BSRenderPass* a_pass);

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
		GrassPBR = 1 << 13,
		IsSecunda = 1 << 14,
		WaterFlowmapAtlas = 1 << 15,  ///< Water draw whose ObjectUV and CellTexCoordOffset hold Unified Water flowmap atlas values
		HairNormalFlow = 1 << 16,     ///< Hair normal map holds the normal xy in RG and the flow xy in BA (HairSpecular)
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
		THLandHasDisplacement = 1 << 9,
		TVMeshVariation = 1 << 10,
		TerrainNoBlend = 1 << 11
	};

	/**
	 * @brief This thread draws the main world pass now. Each thread has its own value: in native mode another plugin can send a scene
	 * through the engine on the game thread while the render thread draws the world, and that scene is not the main world pass.
	 */
	static inline thread_local bool inWorld = false;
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
	 * @brief Checks whether the main menu or loading menu is open, from the cached flags and, when ui is given, the menu event flags.
	 * Any thread: the event flags (Util::MenuState) catch a menu the cached flags have not caught up with, without reading the
	 * UI's menu map.
	 * @param ui Pointer to the UI manager; if non-null, also checks the menu event flags.
	 * @returns true if the main menu or loading menu is open, false otherwise.
	 */
	bool IsMainOrLoadingMenuOpen(RE::UI* ui) const
	{
		return IsMainOrLoadingMenuOpen() ||
		       (ui && (Util::MenuState::Open(Util::MenuState::Menu::Main) || Util::MenuState::Open(Util::MenuState::Menu::Loading)));
	}
	/** @brief Full-screen menus drawing their own art, which must not be graded by post-process effects. */
	bool IsFullScreenMenuOpen() const { return IsMainOrLoadingMenuOpen() || isMapMenuOpen || isStatsMenuOpen; }
	/** @brief The main menu, a loading screen or the flat world map is open. */
	bool IsMainLoadingOrFlatMapOpen() const { return IsMainOrLoadingMenuOpen() || IsFlatWorldMapOpen(); }
	/** @brief Gameplay is paused or suspended behind a menu. Cached menus are kept explicit in case a mod clears kPausesGame. */
	bool IsPausedOrMenuOpen(RE::UI* ui) const
	{
		return (ui && ui->GameIsPaused()) || IsMainOrLoadingMenuOpen(ui) || isMapMenuOpen;
	}

	/**
	 * @brief Fills the shared constant buffer. A function of the adopted snapshot's core block (Snapshot::CoreFrame), CS settings
	 * and render state: it reads no engine object.
	 * @param a_inWorld Whether the main world view renders (fills the water tiles and the post-water composite flag).
	 */
	void UpdateSharedData(bool a_inWorld);

	/** @brief SharedData::BufferDim as it stands now: the render size for native's world before the upscale, the display size otherwise. */
	float4 SharedBufferDim();

	/** @brief Writes SharedBufferDim into the uploaded shared data, for the passes after the upscale. Render thread. */
	void RefreshBufferDim();
	/**
	 * @brief Updates sky shader permutation based on the current render pass.
	 * @param a_pass The render pass to inspect.
	 */
	void UpdateSkyShaderPermutation(RE::BSRenderPass* a_pass);
	/** @brief The same from a sky object's type and its geometry, used only as a key (DCLF's native sky reads captured values). */
	void UpdateSkyShaderPermutation(std::uint32_t a_skyObjectType, const void* a_geometry);
	/**
	 * @brief Flags effect shader passes that draw the aurora (sky objects under the sky's aurora root).
	 * @param a_pass The render pass to inspect.
	 */
	void UpdateEffectShaderPermutation(RE::BSRenderPass* a_pass);
	/**
	 * @brief Checks whether directional shadows are available for the current scene.
	 * @returns true if directional shadows are present, false otherwise.
	 */
	bool HasDirectionalShadows() const;

	struct PermutationCB
	{
		uint VertexShaderDescriptor;
		uint PixelShaderDescriptor;
		uint ExtraShaderDescriptor;
		uint ExtraFeatureDescriptor;

		float EffectRadius;
		uint BaseTextureIsWorking;
		uint RenderToUI;
		// Model-space height of the grass mesh being drawn, for root-to-tip canopy occlusion.
		float GrassCanopyHeight;

		// Extended Materials height pyramid slices of the draw's height sources, two 16-bit
		// slices per element (ExtendedMaterials::PrepareHeightPyramids).
		uint HeightPyramidSlices[4];

		// Interior Sun window glow scale for the current lighting draw; 1 leaves emittance unchanged.
		float MaterialEmissiveMultiplier = 1.0f;
		float PerShaderPadding[3]{};

		bool operator==(const PermutationCB& other) const
		{
			return VertexShaderDescriptor == other.VertexShaderDescriptor &&
			       PixelShaderDescriptor == other.PixelShaderDescriptor &&
			       ExtraShaderDescriptor == other.ExtraShaderDescriptor &&
			       ExtraFeatureDescriptor == other.ExtraFeatureDescriptor &&
			       EffectRadius == other.EffectRadius && BaseTextureIsWorking == other.BaseTextureIsWorking && RenderToUI == other.RenderToUI &&
			       GrassCanopyHeight == other.GrassCanopyHeight &&
			       std::equal(std::begin(HeightPyramidSlices), std::end(HeightPyramidSlices), std::begin(other.HeightPyramidSlices)) &&
			       MaterialEmissiveMultiplier == other.MaterialEmissiveMultiplier;
		}
	};
	STATIC_ASSERT_ALIGNAS_16(PermutationCB);

	std::unique_ptr<ConstantBuffer> permutationCB;

	using SharedDataCB = ::SharedDataCB;

	std::unique_ptr<ConstantBuffer> sharedDataCB;
	std::unique_ptr<ConstantBuffer> featureDataCB;

	/**
	 * @brief The last SharedData uploaded to sharedDataCB.
	 *
	 * Drawcall Limit Fix packs this buffer's contents into its own per-draw constants, and it cannot read
	 * them back from the GPU buffer: the constant mirror only sees writes made through the hooked device
	 * context, which this one is not. Keeping the struct is exact and costs a copy per frame.
	 */
	SharedDataCB lastSharedData{};

	/** @brief The last FeatureData uploaded to featureDataCB, for the same reason as lastSharedData. */
	std::vector<std::byte> lastFeatureData;
	/** @brief featureDataCB's size (FeatureBuffer.cpp's packed size, fixed at build time): where Drawcall Limit Fix lays the block out. */
	std::uint32_t featureDataBytes = 0;

	PermutationCB permutationData{};
	PermutationCB permutationDataPrevious{};

	Util::FrameChecker frameChecker;
	/// Resets the Active Shaders counts once per frame; separate from frameChecker, which only ticks while the performance overlay shows.
	Util::FrameChecker shaderTrackingFrameChecker;
	void RequestHistoryReset() { historyResetFrame = frameCount + 1u; }
	/**
	* @brief The render frame resets temporal histories: a requested reset, a snapshot event that breaks them (Snapshot::HistoryBreak),
	* or the game's TAA reset (ImageSpace::TaaResetDue, native).
	*/
	bool ShouldResetHistory() const;
	/**
	* @brief The render frames that reset temporal histories so far, this one included. A history written at another count is from before a
	* break, also when its producer did not run in the break's frame (RenderGraph::Frame::TemporalHistory). Render owner.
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

	// Skyrim constants
	D3D_FEATURE_LEVEL featureLevel;

	TracyD3D11Ctx tracyCtx = nullptr;  // Tracy context
	// CS_FEATURE_GPU_ZONES=1: Tracy GPU zones (a D3D11 query pair each) on CS's own D3D11 work, see CS_GPU_ZONE.
	bool gpuZones = false;

	void ClearDisabledFeatures();
	bool SetFeatureDisabled(const std::string& featureName, bool isDisabled);
	bool IsFeatureDisabled(const std::string& featureName);
	std::unordered_map<std::string, bool>& GetDisabledFeatures();
	void SetFeatureFavorite(const std::string& featureName, bool isFavorite);
	bool IsFeatureFavorite(const std::string& featureName);

	bool useFrameAnnotations = false;

	// --- Utility Methods ---
	/**
	 * @brief Gets the total smoothed draw calls from the global state
	 * @return Total number of draw calls as float
	 */
	float GetTotalSmoothedDrawCalls() const;

	/**
	 * @brief Base helper that iterates through valid shader types (excluding None and Total)
	 * @param callback Function to call for each valid shader type with parameters: (type, typeIndex, classIndex)
	 */
	template <typename Callback>
	static void ForEachValidShaderType(Callback callback)
	{
		for (auto type : magic_enum::enum_values<RE::BSShader::Type>()) {
			if (type == RE::BSShader::Type::None || type == RE::BSShader::Type::Total)
				continue;
			int typeIndex = magic_enum::enum_integer(type);
			int classIndex = typeIndex - 1;
			callback(type, typeIndex, classIndex);
		}
	}

	/**
	 * @brief Iterates through valid shader types with performance metrics
	 * @param callback Function to call for each shader type with parameters: (type, typeIndex, drawCalls, frameTime, percent, costPerCall)
	 */
	template <typename Callback>
	static void ForEachShaderTypeWithMetrics(Callback callback)
	{
		ForEachValidShaderType([&](auto type, int typeIndex, [[maybe_unused]] int classIndex) {
			float drawCalls = static_cast<float>(GetSingleton()->smoothDrawCalls[typeIndex]);
			float frameTime = static_cast<float>(GetSingleton()->smoothFrameTimePerType[typeIndex]);
			float percent = (frameTime > 0.0f && GetSingleton()->smoothFrameTimePerType[magic_enum::enum_integer(RE::BSShader::Type::Total)] > 0.0f) ?
			                    (frameTime / GetSingleton()->smoothFrameTimePerType[magic_enum::enum_integer(RE::BSShader::Type::Total)] * 100.0f) :
			                    0.0f;
			float costPerCall = (drawCalls > 0.0f) ? (frameTime / drawCalls) : 0.0f;
			callback(type, typeIndex, drawCalls, frameTime, percent, costPerCall);
		});
	}

	/**
	 * @brief Iterates through valid shader types with class indices for UI operations
	 * @param callback Function to call for each shader type with parameters: (type, classIndex)
	 */
	template <typename Callback>
	static void ForEachShaderTypeWithIndex(Callback callback)
	{
		ForEachValidShaderType([&](auto type, [[maybe_unused]] int typeIndex, int classIndex) {
			callback(type, classIndex);
		});
	}

	std::unordered_map<std::string, bool> disabledFeatures;
	std::unordered_map<std::string, bool> favoriteFeatures;
	std::mutex m_mutex;

	inline ~State()
	{
#ifdef TRACY_ENABLE
		if (tracyCtx)
			TracyD3D11Destroy(tracyCtx);
#endif
	}

private:
	Util::FrameChecker sceneTransitionFrame;
	bool dispatchedLoading = false;  ///< the loading menu state features were last told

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
	/// Per feature: edits the user handed back to the layers since the last save or load (RestoreFeatureLayers,
	/// DropEditsUnder). True for the whole feature, else an object naming the settings. The next save drops them.
	std::unordered_map<std::string, nlohmann::json> releasedFeatureEdits;

	/** @brief Defaults with the enabled Baseline packs applied, for one feature. */
	nlohmann::json BuildFeatureBase(Feature* feature);
	/** @brief The part of a feature's settings that differs from its base: the user's edits. */
	nlohmann::json DiffFromFeatureBase(const std::string& featureName, const nlohmann::json& current) const;
	/** @brief Strips a config to user edits; returns them for Save to commit. */
	std::unordered_map<std::string, nlohmann::json> KeepOnlyUserEdits(nlohmann::json& settings) const;
	/**
	 * @brief A loaded feature's edits to save: what differs from its base, what changed since the last save or load, and the
	 *        settings the user's file already holds, each at its current value, less the edits handed back to the layers.
	 */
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

	/** @brief Rebuilds shaderDefines from the user's and the feature defines; the caller holds shaderDefinesMutex. */
	void PublishShaderDefines();
	/// The core sections as last saved or loaded; partial saves patch it.
	nlohmann::json savedCore;

	std::optional<TonemapOwner> tonemapOwner;
	std::uint64_t tonemapOwnerFrame = 0;  // the render frame tonemapOwner was resolved in (Snapshot::Render().frame)
	bool postProcessingFallback = false;
	inline static SharedDataCB sharedData{};
	uint historyResetFrame = UINT_MAX;
	uint historyBreakFrame = UINT_MAX;  // the frame historyBreaks last counted
	std::uint32_t historyBreaks = 0;
	winrt::com_ptr<ID3DUserDefinedAnnotation> pPerf;
	std::mutex statsMutex;
};
#pragma warning(pop)

/**
 * @brief A debugger event (Nsight, RenderDoc, PIX) around one scope of GPU work, emitted only while
 * State::debuggerEvents is on, so the name costs nothing otherwise.
 */
class ScopedPerfEvent
{
public:
	explicit ScopedPerfEvent(std::string_view a_name);
	~ScopedPerfEvent();
	ScopedPerfEvent(const ScopedPerfEvent&) = delete;
	ScopedPerfEvent& operator=(const ScopedPerfEvent&) = delete;

private:
	bool active = false;
};

// A Tracy GPU zone on CS's D3D11 work. A D3D11 query pair each, so opt-in (CS_FEATURE_GPU_ZONES=1). In the graph modes the
// work these time runs on the render graph, so the queries time nothing there.
#define CS_GPU_ZONE(ctx, name) TracyD3D11NamedZone(ctx, ___cs_gpu_zone, name, globals::state->gpuZones)
