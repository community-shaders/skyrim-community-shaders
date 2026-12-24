#pragma once
#include "InteriorSunWindows.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameSnapshot.h"

struct InteriorSun : Feature
{
public:
	virtual inline std::string GetName() override { return "Interior Sun"; }
	virtual std::string GetDisplayName() override { return T("feature.interior_sun.name", "Interior Sun"); }
	virtual inline std::string GetShortName() override { return "InteriorSun"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.interior_sun.description", "Allows for the sun and moon to cast light and shadows into interior spaces."),
			{ T("feature.interior_sun.key_feature_1", "Functions only for explicitly enabled interiors"),
				T("feature.interior_sun.key_feature_2", "Utilizes existing sun, moon, and weather systems"),
				T("feature.interior_sun.key_feature_3", "Includes an option to force double-sided rendering for unprepared interiors"),
				T("feature.interior_sun.key_feature_4", "Fixes geometry culling issues that cause light leakage") } };
	};

	/** @brief Draws the ImGui settings UI for Interior Sun configuration. */
	virtual void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	/** Shows the interior shadow map with admitted openings highlighted. */
	void DrawDebugSection() override;
	/** Releases preview resources after the last frame that displays them. */
	void Reset() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Installs rendering hooks and patches for interior sun/shadow support. */
	virtual void PostPostLoad() override;
	/** @brief Updates the interior sun state based on the current cell during the early prepass. */
	virtual void EarlyPrepass() override;
	/** @brief INTERIOR_SUN_WINDOWS (InteriorSunWindows::Wanted). Utility takes it from the shader cache. */
	std::string_view GetShaderDefineName() override { return InteriorSunWindows::Wanted() ? "INTERIOR_SUN_WINDOWS" : ""; }
	bool HasShaderDefine(RE::BSShader::Type a_type) override
	{
		return InteriorSunWindows::Wanted() && (a_type == RE::BSShader::Type::Lighting || a_type == RE::BSShader::Type::ImageSpace);
	}
	/** @brief Declares Drawcall Limit Fix's window entry maps on the render graph. */
	void SetupResources() override;
	bool WantsPreShadowMapsHook() const override { return true; }
	/** @brief Collects the cell's mapped window panes and prepares their pipeline before the sun cascades render. */
	void PreShadowMaps() override;
	bool WantsPostShadowMapsHook() const override { return true; }
	/** @brief Binds the window entry maps written during the cascades for lighting and compute passes. */
	void PostShadowMaps() override;
	bool WantsDrawHook() const override { return true; }
	/** @brief Swaps in the window caster pixel shader for draws into the cascade that has window entries. */
	void OnDraw() override;
	bool WantsRenderPassSkipHook() const override { return true; }
	/** @brief Skips mapped window panes in the cascade they were rasterized into, so the panes never block the sun. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* pass) override;
	void ClearShaderCache() override;
	/** @brief Flags the window pipeline for a rebuild on the next shadow pass after a watched shader edit. */
	void OnShaderSourceChanged(const std::filesystem::path& path) override;
	void OnSceneTransitionReset(bool opening) override;

	/** @brief Registers the menu open/close event handler and loads the window texture mappings. */
	virtual void DataLoaded() override
	{
		MenuOpenCloseEventHandler::Register();
		LoadWindowTextures();
	}

	struct Settings
	{
		bool ForceDoubleSidedRendering = true;
		float InteriorShadowDistance = 5000;
		float WindowGlowMultiplier = 1.0f;
		// The sun enters a room only by its mapped windows and, with DetectOpenings, by the holes in its shell.
		bool WindowShadows = false;
		bool DetectOpenings = true;  // only with WindowShadows
		bool TraceOpeningRims = false;
		bool StabilizeShadows = true;
		float MinimumOpeningWidth = 16.0f;
		float MaximumOpeningWidth = 0.0f;
		float MinimumDepthDrop = 64.0f;
		int MinimumRimCoverage = 60;
		float GlobalDirectionalIntensity = 1.0f;
		float InteriorDirectionalIntensity = 1.0f;
		float GlobalVolumetricIntensity = 1.0f;
		float InteriorVolumetricIntensity = 1.0f;

		/** @brief Directional multiplier for a cell: global times scene-preset intensity when interior sun is active, else 1. */
		float GetDirectionalIntensity(bool active) const { return active ? GlobalDirectionalIntensity * InteriorDirectionalIntensity : 1.0f; }
		/** @brief Volumetric multiplier for a cell: global times scene-preset intensity when interior sun is active, else 1. */
		float GetVolumetricIntensity(bool active) const { return active ? GlobalVolumetricIntensity * InteriorVolumetricIntensity : 1.0f; }
	};

	Settings settings;

	// The render side's: set at EarlyPrepass from the snapshot it draws. The shadow cull (game side) tests its own cell.
	std::atomic<bool> isInteriorWithSun = false;
	// Game thread. Drawcall Limit Fix's sun fit holds the cascades itself (StabilizeShadows), so the cull hook leaves them alone.
	bool sunFitHoldsCascades = false;

	/** @brief Hook that intercepts world space queries to enable/disable interior sun based on cell flags. */
	struct GetWorldSpace
	{
		static RE::TESWorldSpace* thunk(RE::TES* tes);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that overrides directional shadow light culling to include rooms visible from the sun direction. */
	struct DirShadowLightCulling
	{
		static void thunk(RE::BSShadowDirectionalLight* dirLight, RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>& jobArrays, RE::BSTArray<RE::NiPointer<RE::NiAVObject>>& nodes);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Hook that updates the raster cull mode before each render pass to support double-sided rendering. For the shadow maps the
	 * engine draws; Drawcall Limit Fix draws its own with the same rule (its Interior Sun integration's CullCasters).
	 */
	struct BSBatchRenderer_RenderPassImmediately
	{
		static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Conditionally disables backface culling for shadow rendering in interior sun cells.
	 * @param pass The current render pass being processed.
	 * @param technique The shader technique flags for the pass.
	 */
	void UpdateRasterStateCullMode(const RE::BSRenderPass* pass, const uint32_t technique) const
	{
		if (isInteriorWithSun && settings.ForceDoubleSidedRendering && technique & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmap)) {
			const auto flags = pass->shaderProperty->flags;
			const auto renderTwoSided = flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided) || flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kAssumeShadowmask, RE::BSShaderProperty::EShaderPropertyFlag::kSkinned);
			if (renderTwoSided && *rasterStateCullMode != 0) {
				*rasterStateCullMode = 0;
				CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
			} else if (!renderTwoSided && *rasterStateCullMode != RE::BSGraphics::RasterStateCullMode::RASTER_STATE_CULL_MODE_BACK) {
				*rasterStateCullMode = RE::BSGraphics::RasterStateCullMode::RASTER_STATE_CULL_MODE_BACK;
				CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
			}
		}
	}

	/** @brief Event handler that resets interior sun state when the main menu opens. */
	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		/** @brief Processes menu open/close events to reset interior sun state on main menu. */
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*);

		/** @brief Registers the singleton event handler with the UI event source. */
		static bool Register()
		{
			static MenuOpenCloseEventHandler singleton;
			auto ui = CS_ENGINE_READ(UI, Other, globals::game::ui);
			if (!ui) {
				logger::error("UI event source not found");
				return false;
			}
			ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

			logger::info("Registered {}", typeid(singleton).name());
			return true;
		}
	};

	/**
	 * @brief Checks whether a cell is an interior with sunlight shadow flags enabled.
	 * @param cell The cell to check.
	 * @return True if the cell is an interior configured for sun and sky lighting with sunlight shadows.
	 */
	static bool IsInteriorWithSun(const RE::TESObjectCELL* cell);
	/** @brief The same test from captured data: a_interior is "the TES has an interior cell", a_cellHasSun is CellHasSun of that cell. */
	static bool IsInteriorWithSun(bool a_interior, bool a_cellHasSun);
	/** @brief Whether a cell carries the interior, sky, sky lighting and sunlight shadow flags. */
	static bool CellHasSun(const RE::TESObjectCELL* cell);

	/** @brief Interior Sun's snapshot block: the TES's interior cell and its flags, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::InteriorSun;

		bool interior = false;    // the TES has an interior cell
		bool cellHasSun = false;  // CellHasSun of that cell
		bool unculledCasters = false;  // Settings::ForceDoubleSidedRendering
		// The settings of the same names, for the window entry maps.
		bool windows = false;  // Settings::WindowShadows
		bool detectOpenings = false;
		bool traceOpeningRims = false;
		float minimumOpeningWidth = 0.0f;
		float maximumOpeningWidth = 0.0f;
		float minimumDepthDrop = 0.0f;
		std::uint32_t minimumRimCoverage = 0;
		std::uint32_t cell = 0;  // the interior cell's form
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Returns whether this feature is loaded and the current cell has interior sun enabled. */
	bool IsActiveInteriorSun() const { return loaded && isInteriorWithSun.load(); }
	/** @brief Directional-light multiplier for the current cell, folded into Linear Lighting's directional multiplier. */
	float GetDirectionalIntensity() const { return settings.GetDirectionalIntensity(IsActiveInteriorSun()); }
	/** @brief Volumetric multiplier for the current cell, applied to vanilla volumetric lighting and height-fog scattering. */
	float GetVolumetricIntensity() const { return settings.GetVolumetricIntensity(IsActiveInteriorSun()); }
	/** @brief Scales the game's volumetric lighting intensity after Sky::UpdateColors blends it for the frame. */
	void OnSkyUpdateColors();
	virtual bool IsCore() const override { return true; };

private:
	std::atomic<bool> windowShadersChanged{ false };
	/** @brief Rasterizes the mapped window panes into the cascade the shadow camera is about to render. */
	struct StartShadowCamera
	{
		static void thunk(RE::BSShaderAccumulator* accumulator, RE::NiCamera* camera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	/** @brief Reads Data/SKSE/Plugins/CommunityShaders/InteriorSun/InteriorSunWindows.json. */
	void LoadWindowTextures();
	// Gives the loaded rules their mesh groups and pane textures for Drawcall Limit Fix (InteriorSunWindows.h).
	void IndexWindowRules();
	/** @brief Deepens the sun cascades so physical openings behind the player stay inside the shadow depth range. */
	void ExtendOpeningDepth(RE::TESObjectCELL* cell, RE::BSShadowDirectionalLight& light);
	/** @brief Refits each ortho sun cascade to a sun-fixed basis and a held, texel-snapped extent, so its texels stay put in the world while the camera moves. */
	void StabilizeCascades(RE::BSShadowDirectionalLight& light);
	void InstallWindowGlowHooks();
	/** @brief The shadow camera hook, which only the window shadows need. */
	void InstallWindowShadowHooks();

	enum class CellFlagExt : uint16_t
	{
		kSunlightShadows = 1 << 15,
	};

	float* gShadowDistance = nullptr;
	float* gInteriorShadowDistance = nullptr;
	uint32_t* rasterStateCullMode = nullptr;

	// The shadow cull's (game side) cell, rooms and replacement job arrays.
	RE::TESObjectCELL* currentCell = nullptr;
	RE::NiPointer<RE::BSPortalGraph> currentPortalGraph = nullptr;

	/// Basis angle and half extents held per cascade between frames; StabilizeCascades re-picks them only on large changes.
	struct StableCascade
	{
		float angle = 0.0f;
		float halfX = 0.0f;
		float halfY = 0.0f;
		bool valid = false;
	};
	std::array<StableCascade, 4> stableCascades{};

	bool arraysCleared = true;
	RE::BSTArray<RE::NiPointer<RE::NiAVObject>> currentCellRoomsAndPortals = {};
	RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>> replacementJobArrays = {};
	eastl::hash_set<RE::NiAVObject*> addedSet = {};

	static RE::TESWorldSpace* enableInteriorSun;
	static RE::TESWorldSpace* disableInteriorSun;

	void ClearArrays();

	void InitialiseOnNewCell(const RE::NiPointer<RE::BSPortalGraph>& portalGraph);

	bool IsInSunDirectionAndWithinShadowDistance(const RE::NiPointer<RE::NiAVObject>& object, const RE::NiPoint3& lightDir, const RE::NiPoint3& playerPos) const;

	void PopulateReplacementJobArrays(RE::TESObjectCELL* cell, const RE::NiPointer<RE::BSPortalGraph>& portalGraph, const RE::BSShadowDirectionalLight* dirLight, RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>& jobArrays);

	/** @brief Game thread, at each capture: queues a write of the interior shadow distance setting when the engine's values are not it. */
	void UpdateInteriorShadowDistance(bool a_sunlitInterior);
};
