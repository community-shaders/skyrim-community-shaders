#pragma once

#include <DirectXMath.h>

#include "Buffer.h"
#include "RE/B/BSShadowDirectionalLight.h"
#include "Utils/VersionedRelocation.h"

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
	// Mirrored in ShadowSampling.hlsli, VolumetricFogLightScatteringCS.hlsl,
	// LightScattering.cs.hlsl, ApShadow.hlsli and RTGI/Shading.hlsli; a size change here must change all of them.
	static_assert(sizeof(DirectionalShadowLightData) == 5 * sizeof(float4x4) + 2 * sizeof(float4));

	/** @brief Creates render targets, samplers, and the directional shadow structured buffer. */
	void SetupResources();

	/** @brief Runs feature reflection prepasses with render targets unbound. */
	void ReflectionsPrepasses();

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

	/** @brief Whether the reflections of water can be added after it is drawn. Without temporal antialiasing the game draws it straight into the scene, and only the hook after it can add the rest. */
	bool CanCompositeWater() const;

	/** @brief Whether a water draw with this pixel descriptor may leave its reflection to CompositeWater. */
	bool DefersWaterReflection(uint32_t a_pixelDescriptor) const;

	/** @brief Adds the output for the reflection to the render targets of a water draw. */
	void BindWaterReflection();

	/**
	 * @brief Adds the reflections to the water drawn since the last call.
	 * @param a_target Render target that holds this water.
	 */
	void CompositeWater(RE::RENDER_TARGET a_target);

	/** @brief Releases cached composite compute shaders, forcing recompilation on next use. */
	void ClearShaderCache();

	/**
	 * @brief Gets or compiles the exterior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with feature-dependent defines.
	 */
	ID3D11ComputeShader* GetComputeMainComposite();

	/**
	 * @brief Gets or compiles the interior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader, without Physical Sky.
	 */
	ID3D11ComputeShader* GetComputeMainCompositeInterior();

	/** @brief Compiles the composite of water without RTGI, which only reflects the game's cube map. Until then, Water.hlsl adds the reflections itself. */
	void CompileWaterComposite();

	/**
	 * @brief Uploads directional shadow parameters from BSShadowDirectionalLight to the t98 structured buffer.
	 *
	 * Reads cascade splits and world-to-shadow projections. Called during EarlyPrepasses
	 * once shadow maps have been rendered.
	 */
	void CopyShadowLightData();

	/** @brief Retains the engine's directional shadow array for later medium passes. */
	void CaptureDirectionalShadowMap();

	/** @brief Returns the directional shadow array only with current-frame cascade data; in a sunlit interior without a shadow mask pass, the cascade depth itself. */
	ID3D11ShaderResourceView* GetDirectionalShadowMap() const;

	ID3D11BlendState* deferredBlendStates[7][2][13][2];
	ID3D11BlendState* forwardBlendStates[7][2][13][2];

	RE::RENDER_TARGET forwardRenderTargets[4];

	ID3D11ComputeShader* mainCompositeCS = nullptr;
	ID3D11ComputeShader* mainCompositeInteriorCS = nullptr;
	ID3D11ComputeShader* waterCompositeCS = nullptr;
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
	std::unique_ptr<Texture2D> waterReflection;  ///< Second output of Water.hlsl, for WaterCompositeCS.hlsl
	winrt::com_ptr<ID3D11RenderTargetView> waterReflectionTarget;
	winrt::com_ptr<ID3D11ShaderResourceView> waterCubeMap;  ///< Of the water drawn since the last CompositeWater
	bool waterDrawn = false;                                ///< waterReflection waits for CompositeWater
	bool waterCompositeCompiled = false;                    ///< Or failed to compile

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

			stl::write_thunk_call<Main_RenderShadowMaps>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x2EC, 0x2EC, 0x30A));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x831, 0x841, 0x85E));
			stl::write_thunk_call<Main_RenderWorld_Start>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308));

			stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x944, 0x954, 0x971));

			stl::detour_thunk<Renderer_ResetState>(REL::RelocationID(75570, 77371));

			logger::info("[Deferred] Installed hooks");
		}
	};
};
