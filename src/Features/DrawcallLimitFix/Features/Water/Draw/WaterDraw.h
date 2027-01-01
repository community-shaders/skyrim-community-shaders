#pragma once

// Water drawn by DCLF: the Water program family and its two deferred ranges, the mask (the Stencil technique) and the surface (techniques
// 0, 9 and 11, and 8 while the camera is under water).
// - Each key gets a plain pipeline per range with the engine's states, and a second surface one for the underwater technique. All are
//   built before the key is drawn. A key that fails in one range draws nothing, so its objects stay the water batches'.
// - The mask never writes a water type's stencil bit, because the engine hands the bits out again in every update. WaterNative.cpp's
//   stamps write them.
// - The colour segment culls the ranges. The deferred+water stage's passes draw them, or the sun stage's for the surface under water.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Features::Water
{
	enum class View : std::uint8_t;
	struct ClaimedWater;
}

namespace DCLF::Features::Water::Indirect
{
	/** @brief The water object rows' register (Water.hlsl's kDCLFWaterObjectsRegister), served by WaterSceneRows.cpp's frame binding. */
	inline constexpr std::uint32_t kObjectRowsRegister = 42;

	/** @brief The frame textures Water.hlsl's DCLF path reads in place of the engine's per-draw slots. */
	inline constexpr std::uint32_t kRefractionRegister = 46;   // t1: kMAIN's copy
	inline constexpr std::uint32_t kDepthRegister = 48;        // t7: kPOST_ZPREPASS_COPY
	inline constexpr std::uint32_t kFlowMapRegister = 49;      // t8: the world's flow map, a buffer (WorldFlowMap.h)
	inline constexpr std::uint32_t kSsrRegister = 56;          // t10: kSSR
	inline constexpr std::uint32_t kSsrRawRegister = 75;       // t11: kSSR_RAW
	inline constexpr std::uint32_t kGlobalCubeRegister = 101;  // t3 for a material that reads the global cube: kREFLECTIONS

	/**
	 * @brief The engine's mask tests and writes depth (3) and its surface tests it (1). The mask and surface pipelines land one or two depth
	 * steps apart on the same water, so the mask writes its depth a few steps farther (Water.hlsl, DCLFMaskDepthPush), and the surface tests
	 * and writes (3) to leave the nearest water's depth. The surface's stencil mode is NOT_EQUAL on bit 0 with reference 1.
	 */
	inline constexpr std::uint8_t kSurfaceDepthMode = 3, kSurfaceStencilMode = 30;
	/** @brief The write modes: the mask's RT0 blue and RT1, the surface's kMAIN. */
	inline constexpr std::uint8_t kMaskDepthMode = 3, kMaskWriteMode = 9, kSurfaceWriteMode = 1;

	/** @brief Install time, main thread. Only while the water port is registered, since a program family needs its material port. */
	void Register(Api::InstallContext& a_context);

	/** @brief Install time. */
	void RegisterReport(Api::InstallContext& a_context);

	/** @brief Render thread, at the main pass's mask or water batch: takes the colour commit's draws of the view's range for the run's anchor pass. */
	void ReachBatch(View a_view, ClaimedWater& a_claimed, std::vector<std::shared_ptr<const void>>& a_owners);
}
