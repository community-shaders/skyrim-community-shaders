#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <cstddef>
#include <cstdint>

namespace DCLF::Features::Shadows::Native::EngineCameras
{
	/** @brief The allocation context the engine sets around the shadow lights' accumulators and the cascades' cameras. */
	inline constexpr std::uint32_t kMemoryContext = 0x1D;

	/** @brief A NiCamera in the engine's heap, under the caller's allocation context, or null. */
	inline RE::NiCamera* NewCamera()
	{
		constexpr std::size_t kSize = 0x188;
		using Constructor = RE::NiCamera* (*)(void*);
		static const REL::Relocation<Constructor> construct{ REL::RelocationID(69258, 70624) };
		void* memory = RE::MemoryManager::GetSingleton()->Allocate(kSize, 0, false);
		return memory ? construct(memory) : nullptr;
	}

	/** @brief A BSShaderAccumulator in the engine's heap, with the argument the shadow lights pass, or null. */
	inline RE::BSShaderAccumulator* NewAccumulator()
	{
		constexpr std::size_t kSize = 0x180;
		constexpr std::uint32_t kArgument = 99;
		using Constructor = RE::BSShaderAccumulator* (*)(void*, std::uint32_t);
		static const REL::Relocation<Constructor> construct{ REL::RelocationID(99920, 106564) };
		const SceneRenderer::Engine::ScopedMemoryContext context(kMemoryContext);
		void* memory = RE::MemoryManager::GetSingleton()->Allocate(kSize, 0, false);
		return memory ? construct(memory, kArgument) : nullptr;
	}

	/** @brief Keeps a frustum's near plane within a camera's limits (NiCamera::minNearPlaneDist and maxFarNearRatio). */
	inline void KeepNear(RE::NiFrustum& a_frustum, float a_minNear, float a_maxFarNearRatio)
	{
		const float farLimit = a_frustum.fFar / a_maxFarNearRatio;
		if (!(a_frustum.fNear >= farLimit))
			a_frustum.fNear = farLimit;
		if (!(a_frustum.fNear >= a_minNear))
			a_frustum.fNear = a_minNear;
	}

	/** @brief NiCamera::SetViewFrustum (AE 70626, SE 69260). */
	inline void SetViewFrustum(RE::NiCamera& a_camera, const RE::NiFrustum& a_frustum)
	{
		auto& data = a_camera.GetRuntimeData2();
		data.viewFrustum = a_frustum;
		KeepNear(data.viewFrustum, data.minNearPlaneDist, data.maxFarNearRatio);
	}
}
