#pragma once

// Ray scene: a ray tracing acceleration structure of the scene DCLF draws. Off by default (CS_DCLF_RAY_SCENE=1 turns it on), and
// only native Vulkan and native D3D12 have it. Off, it registers its switches and nothing else: no resource, program or pass.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Api/RayScene.h"

#include <cstdint>
#include <memory>

namespace rhi
{
	class Device;
}

namespace DCLF::Features::RayScene
{
	Api::Feature Feature();

	/** @brief CS_DCLF_RAY_SCENE=1. Any thread, after install. */
	bool Wanted();
	/** @brief Wanted, with the checks and test commands (CS_DCLF_RAY_SCENE_VERIFY=1). Any thread, after install. */
	bool Verifying();
	/** @brief CS_DCLF_RAY_SCENE_BUDGET_MB, the most memory the acceleration structures may take. */
	std::uint64_t BudgetBytes();
	/** @brief The most triangles one run refits or builds, whatever CS_DCLF_RAY_SCENE_POSED_TRIANGLES says. */
	inline constexpr std::uint32_t kBodyTriangles = 4'000'000;
	/** @brief CS_DCLF_RAY_SCENE_POSED_TRIANGLES. */
	std::uint32_t MostPosedTriangles();

	/**
	 * @brief Render thread. What passes outside DCLF trace the ray scene with (DrawcallLimitFix::GetRayScene). The first call must come
	 * at CS's setup, before the first graph build, because it publishes the frame buffer.
	 */
	Api::RaySceneAccess Access();

	/**
	 * @brief Render thread, at the scene resources' setup. Whether the device and the mode can hold a ray scene. The first call logs
	 * the answer, as "[RayScene] available" or "[RayScene] unavailable: <reason>".
	 */
	bool Available(rhi::Device a_device);
}
