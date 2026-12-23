#pragma once

#include "Feature.h"
#include "SceneRenderer/Api/RayScene.h"

/**
 * @brief Drawcall Limit Fix: draws what the engine would draw per object with GPU-driven indirect draws, run by the render graph.
 * See docs/development/dclf-architecture.md.
 *
 * This is the feature's shell: install, engine hook thunks, render-thread lifecycle points, the menu toggle and settings UI.
 * Render thread unless noted. It is DCLF's one integration point with the rest of CS, and other CS code calls DCLF only through this header.
 */
struct DrawcallLimitFix : Feature
{
	virtual inline std::string GetName() override { return "Drawcall Limit Fix"; }
	virtual inline std::string GetShortName() override { return "DrawcallLimitFix"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	virtual bool IsInMenu() const override { return true; }
	/** @brief On by default, unlike other pre-release core features. */
	virtual bool IsDisabledByDefault() const override { return false; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { "Replaces the game's per-object opaque draw loop with GPU-driven indirect draws on the Vulkan render graph.",
			{ "Tracks static scene geometry directly from the scene graph",
				"Builds per-object draw tables for indirect execution" } };
	}

	/** @brief SKSE kPostLoad. SceneWriterFramework's provider election, when PostPostLoad will install DCLF. */
	void PostLoad();
	virtual void PostPostLoad() override;
	/** @brief SKSE kDataLoaded. SceneWriterFramework's integrity check, once every plugin has installed its hooks. */
	virtual void DataLoaded() override;
	/** @brief A new game or a load begins: what was captured for the world before it goes. */
	virtual void GameReset() override;

	/** @brief The startup pipeline step's progress, for the startup gate and the overlay. */
	struct PipelinePrecompileProgress
	{
		bool pending = false;  // the startup gate holds while set, unless shader compilation went to the background
		std::uint32_t total = 0;
		std::uint32_t finished = 0;
		std::uint32_t failed = 0;
		bool preparing = false;  // the pipelines' shader stages are being read or compiled, and none of the pipelines has finished
		std::uint32_t stages = 0;
		std::uint32_t stagesFinished = 0;
	};
	/**
	 * @brief Any thread, when a batch of Community Shaders' startup compile ends. Starts on the shader stages the listed pipelines
	 * need (DrawPipelines::PrepareStages). Does nothing when DCLF is not installed.
	 */
	void PreparePipelineStages();
	/**
	 * @brief SKSE kDataLoaded, main thread, once Community Shaders' startup compile is done or skipped. Queues every pipeline the
	 * pipeline manifests list, so no DCLF pipeline builds in play. Does nothing when DCLF is not installed.
	 */
	void StartPipelinePrecompile();
	/** @brief Any thread. */
	PipelinePrecompileProgress GetPipelinePrecompileProgress() const;

	/** @brief Play's pipeline builds and shader stages (SceneRenderer::GetForegroundBuildProgress), for the overlay. */
	struct PlayPipelineProgress
	{
		bool active = false;  // builds queued or running
		std::uint64_t total = 0;
		std::uint64_t finished = 0;
		double seconds = 0.0;  // since the batch started
	};
	/** @brief Any thread. Inactive when DCLF is not installed. */
	PlayPipelineProgress GetPlayPipelineProgress() const;
	/**
	 * @brief Any thread. Whether the scheduler should give background work every worker for DCLF: a load hold keeps the world off
	 * screen, or play's pipeline builds are queued.
	 */
	bool WantsWideBackground() const;

	// The rest of CS calls into DCLF through the shell. These forward to DCLF's parts that CS's boot, menu and features use.

	/** @brief Whether CS_DCLF leaves DCLF on: anything but 0 (unset means on). */
	static bool SwitchedOn();
	/**
	 * @brief Any thread. Whether DCLF draws an exterior's loaded land on the GPU, so it can also draw it into the terrain virtual
	 * texture's pages. False on a device or with a setting that draws exteriors CPU-driven, which records no view epochs.
	 */
	bool DrawsExteriorsOnGpu() const;
	/** @brief XSE load, before Main's init: the actor, object and scene publishers' hooks on the game's writers. */
	static void InstallPublishers();
	/** @brief PostPostLoad, whether or not the feature loaded: its sections of the diagnostic capture. */
	static void InstallCaptureSections();
	/** @brief Whether the load hold keeps Present from showing the world. */
	static bool PresentsHeld();
	/** @brief What the load hold waits for, for a screenshot's caption. */
	static std::string DescribeLoadHold();
	/** @brief The frame rows' audit, for a screenshot's caption. */
	static std::string AuditFrameRows();
	/** @brief TESWaterReflections::Update of a reflection CS owns, which no hooked call runs. */
	static void UpdateWaterReflection(RE::TESWaterReflections* a_reflection);
	/** @brief The Lighting technique the engine's GetRenderPasses selects from a property's flags. */
	static std::uint32_t SelectLightingTechnique(std::uint64_t a_flags);
	virtual void SetupResources() override;
	/** @brief After every feature's SetupResources. Sets up the engine draw families. */
	virtual void PostSetupResources() override;
	/** @brief Locked in graph mode, which draws the world through DCLF. A saved change applies at the next launch. */
	virtual BootToggleLock GetBootToggleLock() const override;
	/** @brief Refuses the change while the toggle is locked. */
	virtual bool ToggleAtBootSetting() override;
	virtual void Reset() override;
	/** @brief The Present hook, before the present. */
	void BeforePresent();
	virtual void Prepass() override;
	virtual void EarlyPrepass() override;
	virtual void DrawSettings() override;
	/** @brief The menu's live toggles by name, the culling mode and the compatibility monitor. A set CS_DCLF_* switch always beats a saved value. */
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	/** @brief CS's "Clear shader cache", any thread. Rebuilds every live render graph pipeline from the shader files as they are now. */
	virtual void ClearShaderCache() override;

	/** @brief Where the main pass's opaque batches start. Captures what it binds for the colour epoch. */
	void BeforeOpaquePass();
	/**
	 * @brief The Z-prepass, with the views' depth work, where Main::RenderDepth has drawn the world's depth. CS's RenderDepth calls it.
	 * Render thread, inside the depth pass, while the world camera is current.
	 */
	void DepthPassDrawn();
	/**
	 * @brief The end of the main pass's opaque batches, which runs DCLF's colour epoch. Anything the engine draws after this blends onto
	 * the G-buffer or tests against opaque depth, so DCLF's objects must already be drawn: Terrain Blending's terrain, then blended decals.
	 */
	void AfterOpaquePass();
	/**
	 * @brief The main pass's membrane group (FUN_1414b3d50): after the opaque pass, the blended decals and the deferred composite, before
	 * the water. In graph modes DCLF draws the world's membrane passes here. Render thread, inside Main::RenderWorld.
	 */
	void DrawMembranes();

	/**
	 * @brief Before the engine draws the shadow maps. The scene graph and main camera cull are final, but the main accumulator's passes are not,
	 * because their registration jobs run alongside the shadow draws.
	 */
	void BeforeShadowMaps();
	/** @brief After Main_RenderShadowMaps returns. Runs the shadow epoch with the occlusion maps OcclusionReady took. */
	void AfterShadowMaps();

	/** @brief Native, game thread: the start of the skeleton driver's game half (PrepareFrame), once per routed update. */
	void OnNativeGameHalfStart();
	/**
	* @brief Native, render owner: a routed render's DCLF frame start, before the render's Renderer::Begin (ExpectTicket: the Begin's
	* revision adopts the ticket's scene) and after it (the render half of a_ticket, a SceneRenderer::FrameTicket made by the game half).
	*/
	void ExpectNativeTicket(std::shared_ptr<const void> a_ticket);
	void BeginNativeRenderHalf();
	/** @brief Native, game thread: the ticket the last game half made (a SceneRenderer::FrameTicket), null without DCLF. */
	std::shared_ptr<const void> NativeGameTicket() const;
	/** @brief Native, game thread, at a publish: a_old's routed snapshot was never rendered; a_fresh's ticket takes its scene if it has none. */
	void NativeTicketSuperseded(const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh);
	/** @brief Native, main thread: the end of the skeleton driver's game half (before Main::Draw's tail), every render. */
	void OnNativeGameHalfEnd();

	/**
	 * @brief The occlusion maps, Skylighting's sky map and the precipitation mask, which DCLF draws in its shadow epoch.
	 * OcclusionReady, before the shadow maps, asks for a map this frame. OcclusionDrawn, at the engine's occlusion point, tells whether it
	 * was drawn; one that was not holds no occluders. The engine renders both maps only on D3D11.
	 */
	enum OcclusionMap : std::uint32_t
	{
		kSkyOcclusion = 0,            // SceneRenderer::Api::OcclusionMap::Sky
		kPrecipitationOcclusion = 1,  // SceneRenderer::Api::OcclusionMap::Precipitation
	};
	/** @brief Before the shadow maps. Whether this frame's shadow epoch draws the map. Occluders still joining are left out until they join. */
	bool OcclusionReady(OcclusionMap a_map);
	/** @brief At the engine's occlusion point. Whether the shadow epoch drew the map this frame. */
	bool OcclusionDrawn(OcclusionMap a_map);
	/** @brief Once the map's camera is set up. DCLF's view of the map, from that camera. */
	void OcclusionView(OcclusionMap a_map);
	/** @brief Render thread, at Present. Whether to skip the present and keep the last frame, during a load without a loading menu. */
	bool LoadHoldsPresents() const;
	/** @brief Before the shadow maps. Without Skylighting, sets up the precipitation mask DCLF draws this frame. */
	void RenderPrecipitationAtShadowMaps();

	// ---- Calls from the rest of CS. Each is inert in a build without DCLF.

	/** @brief Any thread, lock-free. A material was written in place by code that bypasses the hooked writers, such as CS's PBR materials. */
	static void NoteMaterialWritten(const RE::BSShaderMaterial* a_material);
	/** @brief Calls NoteMaterialWritten when the scope ends, for in-place rewrites with early returns. */
	struct MaterialWriteScope
	{
		const RE::BSShaderMaterial* material;
		~MaterialWriteScope() { NoteMaterialWritten(material); }
	};
	/**
	 * @brief CS's own writes to scene objects, made through SceneWriterFramework so every subscriber sees them like engine writes.
	 * A plain store where no provider serves it. Call on the thread the engine allows the write on.
	 */
	static void WriteHidden(RE::NiAVObject* a_object, bool a_hidden);
	static void WriteShaderProperty(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property);
	static void WriteAlphaFlags(RE::NiAlphaProperty* a_alpha, std::uint16_t a_flags);
	/** @brief ShaderCache's precompile of a Lighting, Effect or DistantTree permutation. DCLF builds the same one as SPIR-V. */
	static void PrecompileShader(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
	/** @brief A descriptor the engine loaded for a_shader. Builds the engine draw families' ORG stages and keeps the shader object for their defines. */
	static void PrecompileFamilyStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
	/**
	 * @brief DCLF's Lighting and Utility stages for a descriptor, queued as Community Shaders' compile jobs. For descriptors no
	 * Community Shaders compile task hands to PrecompileShader (background compilation on, or no disk cache).
	 */
	static void QueueProgramStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
	/** @brief DCLF's own Utility stage batch: the shadow, occlusion and refraction techniques it composes. a_utility is the engine's Utility shader. */
	static void PrecompileDerivedStages(const RE::BSShader& a_utility);
	/** @brief The D3D11 context's Map, Unmap and UpdateSubresource, for DCLF's constant buffer mirror. */
	static void OnMap(ID3D11Resource* a_resource, void* a_data);
	static void OnUnmap(ID3D11Resource* a_resource);
	static void OnUpdateSubresource(ID3D11Resource* a_resource, const D3D11_BOX* a_box, const void* a_data);
	/**
	 * @brief At a CS buffer's creation, before its first write: a CPU-written structured buffer that DCLF's passes copy as a frame
	 * buffer (t16 and up). The mirror watches it from here, so it holds the buffer's first write. Immediate-context thread.
	 */
	static void MirrorFrameBuffer(ID3D11Buffer* a_buffer);
	/**
	 * @brief Render thread. The ray scene, for a pass outside DCLF that traces it (docs/development/ray-scene.md). Ask at setup whether
	 * there is one, and in the pass's commit whether this frame has built it.
	 */
	static SceneRenderer::Api::RaySceneAccess GetRayScene();
	/** @brief The local maps other plugins asked the engine for, and the time the drawn ones took on each thread, summed. */
	struct PluginLocalMaps
	{
		std::uint64_t asked = 0, drawn = 0;
		std::uint64_t gameUs = 0, renderUs = 0;
	};
	/** @brief Any thread. */
	static PluginLocalMaps GetPluginLocalMaps();
	/** @brief The feature's state for the diagnostic capture. */
	struct CaptureInfo
	{
		bool installed = false;
		std::string unavailableReason;
	};
	/** @brief Render thread. The feature's state, for the diagnostic capture. */
	CaptureInfo GetCaptureInfo() const { return { installed, unavailableReason }; }

private:
	struct Hooks
	{
		/** @brief The main camera's depth pass, which CS draws in the engine's place. */
		struct Main_RenderDepth
		{
			static void thunk(bool a_firstPerson, bool a_a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Draw's first call at AE +0xD3, before the main cull jobs are queued. The frame's scene phase starts here, about 1 ms before the shadow maps. */
		struct Main_Draw_Early
		{
			static std::int64_t thunk(void* a_main);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief Main::Update's first call (AE 0x140645ea0 +0x3E) on the main thread, before the frame's job lists start: a detour on
		 * the function it calls (SE 68163 / AE 69510), its only caller, so plugins' hooks on the call stay outside it.
		 * The one point every reader sees in the same frame, so the owned roots' kAccumulated writes and fade write-backs go here.
		 */
		struct Main_Update_Entry
		{
			static void thunk(void* a_stages);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Without Skylighting, Main::Draw's call of Precipitation::RenderOcclusion (AE FUN_1404076c0, SE FUN_1403ae920). Skipped when DCLF drew the mask. */
		struct Main_Precipitation_RenderOcclusion
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The sites Install writes, checked before any hook is written. */
		static void Preflight();
		static void Install();
	};

	// DCLF installs only in graph mode, and once installed it stays on for the session.
	bool installed = false;

	// The frame's start, from Main::Draw's early hook.
	void BeginSceneFrame();
	// The scene pump's watchdog. A stopped pump is fatal, rather than keeping the last snapshot forever.
	void WatchScenePump();
	bool pumpLagging = false;
	std::uint32_t pumpLagDone = 0;  // the last scene pass's frame when pumpLagSince was taken
	std::chrono::steady_clock::time_point pumpLagSince;
	// Why DCLF did not install, shown in the menu.
	std::string unavailableReason;
	// The settings LoadSettings read, applied to the requested toggles once they are seeded, and again at each load.
	json savedSettings;
	void ApplySavedSettings();
};
