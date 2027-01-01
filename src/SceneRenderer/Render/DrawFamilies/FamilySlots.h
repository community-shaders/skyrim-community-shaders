#pragma once

// What a draw family has in the scene. A new family needs its enum value, its pipeline lane slot (DrawFamilyLaneSlots.h) and the feature's
// registration. Self-contained so features can include it.

#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/Pipelines/DrawFamilyLaneSlots.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"

#include <Render/PreparedPass.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	/** @brief Whether a_family's scene resources exist. */
	inline bool FamilySetUp(const SceneBuffers& a_scene, Api::DrawFamily a_family)
	{
		return Extensions::SceneResourcesStateOf(a_scene, Extensions::DrawFamilyOf(a_family).resources) != nullptr;
	}

	/**
	 * @brief Whether a family that writes IDs draws in this frame, for its depth draws on both pipelines and its resolve. While the graph
	 * changes, a frame can have the exterior's graph with a target that no longer exists, which is then one texel.
	 */
	inline bool HasIdTarget(const org::PassPrepareContext& a_preparation, const org::DeclaredViewToken& a_ids)
	{
		return a_ids.layout && a_preparation.Describe(a_ids).texture.width > 1;
	}

	/** @brief Any thread. Null before the game half first published them. */
	inline std::shared_ptr<const FamilyPipelines> FamilyPipelinesOf(const SceneBuffers& a_scene, Api::DrawFamily a_family)
	{
		return a_scene.familyPipelines[static_cast<std::size_t>(a_family)].Load();
	}
}
