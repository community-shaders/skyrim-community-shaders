#pragma once

// Core's fixed slot per draw family, reserved whichever feature takes it.
// A new family needs its enum value, its slot here, its pipeline lane slot (DrawFamilyLaneSlots.h) and the feature's
// registration. The family's GPU layout belongs to its feature. Self-contained so features can include it.

// volk must come before every Vulkan header, so SceneBuffers.h goes first.
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/Pipelines/DrawFamilyLaneSlots.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"

#include <Render/PreparedPass.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	/** @brief A family's slot: the forward key flags of a trees view's pipeline for it. */
	struct FamilySlot
	{
		Api::DrawFamily family;
		std::uint32_t forwardFlags;
	};
	inline constexpr std::array<FamilySlot, Extensions::kDrawFamilies> kFamilySlots = { {
		{ Api::DrawFamily::TreeInstances, DrawFamilyLaneSlotOf(Api::DrawFamily::TreeInstances).forwardFlags },
		{ Api::DrawFamily::Grass, DrawFamilyLaneSlotOf(Api::DrawFamily::Grass).forwardFlags },
	} };
	static_assert(kFamilySlots[static_cast<std::size_t>(Api::DrawFamily::TreeInstances)].family == Api::DrawFamily::TreeInstances &&
	                  kFamilySlots[static_cast<std::size_t>(Api::DrawFamily::Grass)].family == Api::DrawFamily::Grass,
		"kFamilySlots is by family");

	inline const FamilySlot& FamilySlotOf(Api::DrawFamily a_family) { return kFamilySlots[static_cast<std::size_t>(a_family)]; }

	/** @brief Whether a_family is taken in a_scene and its scene resources exist. Without them it has no decision, draws or lists. */
	inline bool FamilySetUp(const SceneBuffers& a_scene, Api::DrawFamily a_family)
	{
		const auto& entry = Extensions::DrawFamilyOf(a_family);
		return entry.taken && Extensions::SceneResourcesStateOf(a_scene, entry.contribution.resources) != nullptr;
	}

	/**
	 * @brief Whether a family that writes IDs draws in this frame: only with an ID target that exists. This is the one condition for its
	 * depth draws on both pipelines and for its resolve. A graph without the family's passes (an interior's) declares no target. While the
	 * graph changes, a frame can have the exterior's graph with a target that does not exist any more, which is then one texel.
	 */
	inline bool HasIdTarget(const org::PassPrepareContext& a_preparation, const org::DeclaredViewToken& a_ids)
	{
		return a_ids.layout && a_preparation.Describe(a_ids).texture.width > 1;
	}

	/** @brief Any thread: a_family's pipelines as the lane published them, null before the first. */
	inline std::shared_ptr<const FamilyPipelines> FamilyPipelinesOf(const SceneBuffers& a_scene, Api::DrawFamily a_family)
	{
		return a_scene.familyPipelines[static_cast<std::size_t>(a_family)].Load();
	}
}
