#pragma once

#include <DirectXMath.h>

#include "Buffer.h"
#include "RE/B/BSShadowDirectionalLight.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <cstdint>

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
		uint pad0, pad1, pad2;
		float4x4 DistantShadowProj;
	};
	STATIC_ASSERT_ALIGNAS_16(DirectionalShadowLightData);
	// Mirrored in Common/DirectionalShadowLightData.hlsli, and read field by field by ApShadow.hlsli's latch loader;
	// a layout change here must change both, plus the byte counts ORG and DCLF keep for this record.
	static_assert(sizeof(DirectionalShadowLightData) == 5 * sizeof(float4x4) + 2 * sizeof(float4));

	/** @brief In slot order: kMAIN, motion vectors, then CS's G-buffer from slot 2. */
	static constexpr std::array<RE::RENDER_TARGET, 8> kTargets{ RE::RENDER_TARGET::kMAIN, RE::RENDER_TARGET::kMOTION_VECTOR, NORMALROUGHNESS, ALBEDO, SPECULAR,
		REFLECTANCE, MASKS, MASKS2 };

	/** @brief Sets up the G-buffer clears and the deferred composite on the render graph. */
	void SetupResources();

	/** @brief Tells the engine targets which formats CS gives them, once at hook install, before the render graph makes them. */
	static void PlanTargets();

	void ReflectionsPrepasses();

	/** @brief Runs early feature prepasses and keeps the sun shadow record after shadow map rendering. */
	void EarlyPrepasses();

	/**
	 * @brief Pipeline::EngineBlendState for the deferred pass, whose normals and motion vectors blend by alpha whatever the state says. Any
	 * thread, once the engine has made its own.
	 */
	static ID3D11BlendState* BlendState(std::uint32_t a_mode, std::uint32_t a_alphaToCoverage, std::uint32_t a_writeMode, std::uint32_t a_extra);

	/** @brief Runs the deferred composite and the post-deferred feature passes. */
	void DeferredPasses();

	/** @brief Runs the feature prepasses before geometry rendering. */
	void PrepassPasses();

	/** @brief The main pass's first opaque batch starts (the engine's pre-resolve: its first RenderBatches, SE 99938 +0x8E, AE 106583 +0x84). */
	void WorldStart();

	/** @brief The opaque batches end (the pre-resolve's RenderOpaqueDecals, SE 99938 +0x319, AE 106583 +0x308). */
	void WorldOpaqueEnd();

	/** @brief The frame's sun shadow, kept once the shadow maps are rendered. */
	struct SunShadow
	{
		DirectionalShadowLightData light{};  // without a sun shadow light, the last one's
		bool lit = false;                    // the frame has a sun shadow light
		bool map = false;                    // kSHADOWMAPS_ESRAM holds its cascades
	};

	/** @brief Render thread, from EarlyPrepasses on. The map is known once the shadow mask is drawn. */
	static const SunShadow& Sun();

	/** @brief The shadow mask drew the sun from its cascades. */
	static void NoteSunMask();

	/// Set once DeferredPasses copies the finished opaque depth, cleared at frame start.
	/// SceneDepth::Id names that final depth while set.
	bool sceneDepthFinal = false;

	struct Hooks
	{
		struct Main_RenderShadowMaps
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
			/**
			* @brief While one lives, thunk returns at once on this thread. CS's game half calls the call site's chain under it, so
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

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool, bool);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_thunk_call<Main_RenderShadowMaps>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x2EC, 0x2EC, 0x30A));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x831, 0x841, 0x85E));

			stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x944, 0x954, 0x971));

			PlanTargets();

			logger::info("[Deferred] Installed hooks");
		}
	};
};
