#pragma once

// The scene side of the LOD covers (LodCovers.h), as a coordinator component: it waits for a cover's geometries to be drawn.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Features::Lod::Covers
{
	/** @brief The stack channel that carries each cover's references, after their attaches. */
	inline Api::EngineChannelId coverChannel;
	/** @brief Set on the token of the event that ends the wait of a cover that closed. */
	inline constexpr std::uint64_t kClosedCover = 1ull << 63;

	void Register(Api::InstallContext& a_context);
}
