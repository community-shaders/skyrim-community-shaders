#pragma once

// The scene side of the LOD covers (LodCovers.h), as a coordinator component: it waits for a cover's geometries to be drawn.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Features::Lod::Covers
{
	/** @brief The stack channel that carries each cover's references, after their attaches. Written once, at install. */
	inline Api::EngineChannelId coverChannel;
	/** @brief Set on a cover's token when the cover closes: the event names no references and ends the wait. */
	inline constexpr std::uint64_t kClosedCover = 1ull << 63;

	/** @brief Installs the engine hooks and registers the channel, its component and its report line. */
	void Register(Api::InstallContext& a_context);
}
