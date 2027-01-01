#pragma once

#include <cstdint>

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"

namespace SceneRenderer::SkinPalettes
{
	inline constexpr std::uint32_t kRowsPerBone = 3;  // float4 rows per bone
	inline constexpr std::uint32_t kMaxRows = 768;    // 256 bones, what a vertex's bone indices can name; the engine's own palettes hold 80

	/** @brief The palette rows a skin's record needs, 0 without skin data. */
	inline std::uint32_t RowsOf(const SceneCapture::GeometryRecord& a_geometry)
	{
		return a_geometry.skinData ? a_geometry.boneCount * kRowsPerBone : 0u;
	}
	/** @brief Whether a skin of a_rows takes a palette block. */
	inline bool Fits(std::uint32_t a_rows) { return a_rows && a_rows <= kMaxRows; }

	/**
	 * @brief The engine's per-frame palette update (AE 77461), which an owned skin would otherwise miss. Idempotent per frame
	 * under the skin's critical section, so any thread may run it.
	 */
	inline void Update(RE::NiSkinInstance* a_skin, const RE::NiTransform& a_world)
	{
		using UpdateSkinInstance = void (*)(RE::NiSkinInstance*, const RE::NiTransform*);
		static const REL::Relocation<UpdateSkinInstance> updateSkinInstance{ REL::Offset(Engine::Address::kUpdateSkinInstance) };
		updateSkinInstance(a_skin, &a_world);
	}

	/**
	 * @brief Runs the engine's update for a_geometry's a_skin if none ever has, for plugins that read its count and matrices: the engine's own
	 * first draw of a skin, which would fill them, doesn't run. They stay as of this call. Call it where the bones may be read, all of them bound.
	 */
	inline void EnsureMade(const RE::BSGeometry& a_geometry, RE::NiSkinInstance& a_skin)
	{
		if (a_skin.boneMatrices)
			return;
		// The update also reads rootParent, a raw pointer like the bones. A face's shapes name themselves.
		if (a_skin.rootParent != &a_geometry && !Engine::Lifetime::OnChain(a_geometry, a_skin.rootParent))
			return;
		Update(&a_skin, a_geometry.world);
		// The bones can still move in this engine frame, and an update for this frame's pose must not find it done.
		--a_skin.frameID;
	}

	// False when its size mismatches its block.
	inline bool Of(const RE::BSGeometry& a_geometry, std::uint32_t a_rows, const float*& a_current, const float*& a_previous)
	{
		auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
		if (!skin)
			return false;
		a_current = static_cast<const float*>(skin->boneMatrices);
		a_previous = static_cast<const float*>(skin->prevBoneMatrices);
		return a_current && a_previous && skin->numMatrices * 3 == a_rows;
	}

	/** @brief Main thread. Runs the palette update, then reads the palette. False when the size is not a_rows. */
	inline bool Sample(const RE::BSGeometry& a_geometry, std::uint32_t a_rows, const float*& a_current)
	{
		if (auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get())
			Update(skin, a_geometry.world);
		const float* previous = nullptr;
		return Of(a_geometry, a_rows, a_current, previous);
	}
}
