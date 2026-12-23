#pragma once

#include <DirectXMath.h>

#include "Buffer.h"
#include "RE/B/BSShadowDirectionalLight.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <functional>

#define ALBEDO RE::RENDER_TARGETS::kINDIRECT
#define SPECULAR RE::RENDER_TARGETS::kINDIRECT_DOWNSCALED
#define REFLECTANCE RE::RENDER_TARGETS::kRAWINDIRECT
#define NORMALROUGHNESS RE::RENDER_TARGETS::kRAWINDIRECT_DOWNSCALED
#define MASKS RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS
#define MASKS2 RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED

class Deferred
{
public:
	/** @brief Gets the singleton instance. */
	static Deferred* GetSingleton()
	{
		static Deferred singleton;
		return &singleton;
	}

	struct alignas(16) DirectionalShadowLightData
	{
		float4x4 ShadowProj[2];
		float4x4 InvShadowProj[2];
		float2 EndSplitDistances;
		float2 StartSplitDistances;
		// Third sun cascade, which reaches past the two cascades above; Interior Sun samples its window entries.
		float DistantEndSplit;
		uint pad0[3];
		float4x4 DistantShadowProj;
	};
	STATIC_ASSERT_ALIGNAS_16(DirectionalShadowLightData);
	// Mirrored in Common/DirectionalShadowLightData.hlsli, and read field by field by ApShadow.hlsli's latch loader;
	// a layout change here must change both, plus the byte counts ORG and DCLF keep for this record.
	static_assert(sizeof(DirectionalShadowLightData) == 5 * sizeof(float4x4) + 2 * sizeof(float4));

	/** @brief The targets the deferred pass draws into, in slot order: kMAIN, motion vectors, then CS's G-buffer from slot 2. */
	static constexpr std::array<RE::RENDER_TARGET, 8> kTargets{ RE::RENDER_TARGET::kMAIN, RE::RENDER_TARGET::kMOTION_VECTOR, NORMALROUGHNESS, ALBEDO, SPECULAR,
		REFLECTANCE, MASKS, MASKS2 };

	/** @brief Creates render targets, samplers, and the directional shadow structured buffer. */
	void SetupResources();

	/**
	 * @brief With CS_ORG_ENGINE_TARGETS, tells the engine targets which of the engine's render targets SetupResources remakes,
	 * and how, so ORG makes them that way from the start. Called once at hook install, before the render graph exists.
	 */
	static void PlanTargets();

	/** @brief Runs feature reflection prepasses with render targets unbound. */
	void ReflectionsPrepasses();

	/**
	 * @brief What CS does around one reflection face render: the reflection prepasses and the IsReflections bit before it.
	 * The cube camera's face render hook calls it, and so does Drawcall Limit Fix for the faces it draws without the engine. Those
	 * read what the prepasses bind once a frame, so it passes a_prepasses false after the frame's first.
	 */
	void BeginReflectionFace(bool a_prepasses = true);
	/** @brief Ends what BeginReflectionFace began. */
	void EndReflectionFace();

	/** @brief Runs early feature prepasses and uploads shadow light data after shadow map rendering. */
	void EarlyPrepasses();

	/** @brief Begins deferred rendering by binding GBuffer targets and overriding blend states. */
	void StartDeferred();

	/** @brief Replaces engine blend states with deferred-compatible variants for GBuffer output. */
	void OverrideBlendStates();

	/** @brief Restores original forward blend states after deferred pass completes. */
	void ResetBlendStates();

	/** @brief Dispatches the deferred composite compute shader and post-deferred feature passes. */
	void DeferredPasses();

	/** @brief Ends deferred rendering, restores forward targets, and triggers DeferredPasses. */
	void EndDeferred();

	/** @brief Runs feature prepasses between StartDeferred and geometry rendering. */
	void PrepassPasses();

	/**
	* @brief Where the main pass's first opaque batch starts (the pre-resolve's first RenderBatches, SE 99938 +0x8E, AE 106583 +0x84):
	* StartDeferred and Drawcall Limit Fix's BeforeOpaquePass. The engine's hook and native's RenderWorld driver call it.
	*/
	void WorldStart();

	/**
	* @brief Where the opaque batches end (the pre-resolve's RenderOpaqueDecals, SE 99938 +0x319, AE 106583 +0x308): Drawcall Limit
	* Fix's AfterOpaquePass, terrain blending, a_decals (the engine's decal call, null for native's driver), EndDeferred and the depth
	* copy from before the water.
	*/
	void WorldOpaqueEnd(const std::function<void()>* a_decals);

	/** @brief Releases cached composite compute shaders, forcing recompilation on next use. */
	void ClearShaderCache();

	/**
	 * @brief The defines of the deferred composite's build (DeferredCompositeCS.hlsl) besides the common ones: INTERIOR, and the
	 * loaded features it reads. One list for the D3D11 shaders and the ORG composite (ORGDeferredComposite).
	 */
	static std::vector<std::pair<const char*, const char*>> CompositeDefines(bool a_interior, bool a_ssgiSpecular);

	/**
	 * @brief Gets or compiles the exterior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with feature-dependent defines.
	 */
	ID3D11ComputeShader* GetComputeMainComposite();

	/**
	 * @brief Gets or compiles the interior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with INTERIOR and feature-dependent defines.
	 */
	ID3D11ComputeShader* GetComputeMainCompositeInterior();

	/**
	 * @brief Uploads directional shadow parameters from BSShadowDirectionalLight to the t98 structured buffer.
	 *
	 * Reads cascade splits and world-to-shadow projections. Called during EarlyPrepasses
	 * once shadow maps have been rendered.
	 */
	void CopyShadowLightData();

	/** @brief Retains the engine's directional shadow array (the shadow mask's t4) for later medium passes. */
	void CaptureDirectionalShadowMap(ID3D11ShaderResourceView* a_shadowMap);

	/** @brief Returns the directional shadow array only with current-frame cascade data; in a sunlit interior without a shadow mask pass, the cascade depth itself. */
	ID3D11ShaderResourceView* GetDirectionalShadowMap() const;

	/**
	 * @brief The directional shadow parameters CopyShadowLightData uploads, as of now: false, a_out untouched, when there is no sun
	 * shadow light. For passes that latch them rather than read the t98 buffer.
	 */
	bool GetDirectionalShadowLightData(DirectionalShadowLightData& a_out);

	/** @brief The directional shadow as a graph pass latches it (LatchDirectionalShadow). */
	struct DirectionalShadowLatch
	{
		DirectionalShadowLightData light{};           // zero without a sun shadow light
		bool lit = false;                             // a sun shadow light this frame
		ID3D11ShaderResourceView* map = nullptr;      // GetDirectionalShadowMap, null unless lit
	};

	/** @brief The sun shadow light's parameters and shadow map as of now, for passes that latch them. Empty before Deferred exists. */
	static DirectionalShadowLatch LatchDirectionalShadow();

	// The engine's blend states as the deferred pass draws with them (OverrideBlendStates, made once on its first call; null
	// until then), and the forward ones they replace for its duration.
	ID3D11BlendState* deferredBlendStates[7][2][13][2]{};
	ID3D11BlendState* forwardBlendStates[7][2][13][2]{};

	RE::RENDER_TARGET forwardRenderTargets[4];

	ID3D11ComputeShader* mainCompositeCS = nullptr;
	ID3D11ComputeShader* mainCompositeInteriorCS = nullptr;
	bool mainCompositeSsgiSpecular = false;
	bool mainCompositeInteriorSsgiSpecular = false;
	bool postWaterHookInstalled = false;

	// Directional shadow structured buffer (t98): cascade splits and projections.
	Buffer* directionalShadowLights = nullptr;

	bool deferredPass = false;

	/// Set once DeferredPasses copies the finished opaque depth, cleared at frame start.
	/// Util::GetCurrentSceneDepthSRV returns that final depth while set.
	bool sceneDepthFinal = false;

	ID3D11SamplerState* linearSampler = nullptr;
	ID3D11SamplerState* pointSampler = nullptr;

private:
	winrt::com_ptr<ID3D11ShaderResourceView> directionalShadowMap;
	uint32_t directionalShadowMapFrame = UINT32_MAX;
	uint32_t directionalShadowDataFrame = UINT32_MAX;

	template <typename T>
	void SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd, const RE::BSShadowDirectionalLight& sun);

public:
	struct Hooks
	{
		struct PostWater_SetCamera
		{
			static void thunk(void* graphicsState, RE::NiCamera* camera, uint32_t flags);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		static void InstallPostWaterHook();
		struct Main_RenderShadowMaps
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
			/**
			* @brief While one lives, thunk returns at once on this thread. Native's game half calls the call site's chain under it, so
			* the plugins' detours around CS's run on the game thread and CS's shadow maps run only in the render half.
			*/
			struct PluginsOnly
			{
				PluginsOnly() { active = true; }
				~PluginsOnly() { active = false; }
				PluginsOnly(const PluginsOnly&) = delete;
				PluginsOnly& operator=(const PluginsOnly&) = delete;
				static inline thread_local bool active = false;
			};
		};

		struct Main_RenderWorld
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_Start
		{
			static void thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_BlendedDecals
		{
			static void thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSCubeMapCamera_RenderCubemap
		{
			static void thunk(RE::NiAVObject* camera, int a2, bool a3, bool a4, bool a5);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_ResetState
		{
			static void thunk(void* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Installs all deferred rendering hooks into the game's vtables and call sites. */
		static void Install()
		{
			InstallPostWaterHook();
			stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);
			NativeHooks::ReplacedBy<BSCubeMapCamera_RenderCubemap>("the reflection faces (Features/Reflection/ReflectionFaces.cpp)");

			stl::write_thunk_call<Main_RenderShadowMaps>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x2EC, 0x2EC, 0x30A));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x831, 0x841, 0x85E));
			stl::write_thunk_call<Main_RenderWorld_Start>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308));
			NativeHooks::Reached<Main_RenderShadowMaps, Main_RenderWorld>();
			NativeHooks::ReplacedBy<Main_RenderWorld_Start, Main_RenderWorld_BlendedDecals>("the world's passes (Native::RenderWorld)");

			stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x944, 0x954, 0x971));
			NativeHooks::Reached<Main_RenderFirstPersonView>("first person");

			stl::detour_thunk<Renderer_ResetState>(REL::RelocationID(75570, 77371));
			NativeHooks::NotNeeded<Renderer_ResetState>("it binds shared constants on the engine's context, which native draws do not use");

			PlanTargets();

			logger::info("[Deferred] Installed hooks");
		}
	};
};
