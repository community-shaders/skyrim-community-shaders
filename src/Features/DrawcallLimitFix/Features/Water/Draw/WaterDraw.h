#pragma once

// Water drawn by DCLF: the Water program family and its two deferred
// ranges, the mask (the Stencil technique) and the surface (techniques 0, 9 and 11, and 8 while the camera
// is under water). Water.hlsl's DCLF_BINDLESS path draws both.
// - The family's keys come from the water port (Features/Water/Scene). Each key gets one plain pipeline per range, with the engine's
//   blend, depth and stencil state (DrawPipelines' TryRequestDeferred and BuildDeferred). The surface range has a second one, the
//   underwater technique's, which the frames with the camera under water draw. Both are built before the key is drawn at all.
// - DCLF's mask never writes a water type's stencil bit. The engine hands the bits out again in every water update, to the waters with
//   a wading displacement in view, so they are values of the frame. WaterNative.cpp's stamps write them.
// - A key DCLF cannot draw in both ranges fails its build, so its objects stay the water batches' (WaterBatches.cpp).
// - The ranges are culled in the colour segment. The deferred+water stage's water passes draw them (WaterDraws.cpp), or with
//   CS_DCLF_WATER_STAGE=0 the water.mask and water.surface epochs (WaterEpochs.cpp), triggered at the main pass's two water batches.
//   Each range picks its targets by frame: the normals mask or its swap, kMAIN or kRAW_WATER.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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
	inline constexpr std::uint32_t kRefractionRegister = 46;    // t1: kMAIN's copy
	inline constexpr std::uint32_t kDisplacementRegister = 47;  // t2: kWATER_DISPLACEMENT
	inline constexpr std::uint32_t kDepthRegister = 48;         // t7: kPOST_ZPREPASS_COPY
	inline constexpr std::uint32_t kFlowMapRegister = 49;       // t8: the flow map source (Unified Water's world flow map, or the ImageSpace port's map)
	inline constexpr std::uint32_t kSsrRegister = 56;           // t10: kSSR
	inline constexpr std::uint32_t kSsrRawRegister = 75;        // t11: kSSR_RAW
	inline constexpr std::uint32_t kGlobalCubeRegister = 54;    // t3 for a material that reads the global cube: kREFLECTIONS
	inline constexpr std::array<std::uint32_t, 7> kFrameTextureRegisters{ kRefractionRegister, kDisplacementRegister, kDepthRegister, kFlowMapRegister, kSsrRegister,
		kSsrRawRegister, kGlobalCubeRegister };

	/**
	 * @brief The depth modes. The engine's mask tests and writes depth (3) and its surface tests it (1). The SSR ray march between
	 * them reads that depth as each water pixel's start, so the mask writes it here too. DCLF's mask and surface pipelines land one
	 * or two depth steps apart on the same water, so Water.hlsl's mask writes its depth a few steps farther
	 * (DCLFMaskDepthPush) and the surface tests and writes (3): the depth after it holds the nearest water.
	 * The surface's stencil mode (engine/water.md) is NOT_EQUAL on bit 0 with reference 1.
	 */
	inline constexpr std::uint8_t kSurfaceDepthMode = 3, kSurfaceStencilMode = 30;
	/** @brief The mask's depth mode (see kSurfaceDepthMode), and the write modes: the mask's RT0 blue and RT1, the surface's kMAIN. */
	inline constexpr std::uint8_t kMaskDepthMode = 3, kMaskWriteMode = 9, kSurfaceWriteMode = 1;

	/**
	 * @brief Install time, main thread. Registers the program family, the two deferred ranges, their frame textures and the drawn
	 * input. Only while the water port is registered (WaterScene::On), since a program family needs its material port.
	 */
	void Register(Api::InstallContext& a_context);

	/** @brief Install time. Finds the water epochs' triggers, if the schedule has the epochs, and registers the report lines. Only with Register. */
	void RegisterEpochs(Api::InstallContext& a_context);

	/**
	 * @brief Render thread, at the main pass's mask or water batch. Takes the colour commit's water draws of the view's range for the
	 * water family's run to carry into its anchor pass (a_claimed): in a CPU-driven frame always, in a GPU-driven one while the
	 * deferred+water stage draws the water (RenderGraph::Frame::Recipes::WaterInDeferredStage), whose owners go to a_owners.
	 * Otherwise it submits the view's epoch inside its trigger, and the batch draws the rest of its water after it.
	 */
	void ReachBatch(View a_view, ClaimedWater& a_claimed, std::vector<std::shared_ptr<const void>>& a_owners);

	/** @brief Render thread. Whether the mask batch must run: DCLF draws water mask range, by its epoch or by the stage. */
	bool MaskBatchWanted();
}
