#pragma once

// Main ranges: a feature's ordered range in the colour segment's second pass, drawn after every opaque draw.
// The slots and their count words are BuildDrawsCS's compile-time layout (GpuLayouts.h).

#include "SceneRenderer/Api/ClassifyInputs.h"
#include "SceneRenderer/Api/ObjectContributors.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FrameAnchors
{
	class Texture;
}

namespace SceneRenderer::Api
{
	/** @brief A fixed slot keeps the feature's order through per-object ordinals. An appended slot's draws come in cull order. */
	enum class MainRangeSlot : std::uint8_t
	{
		Fixed0,     // decal group 1
		Fixed1,     // decal group 2
		Fixed2,     // decal group 3
		Appended0,  // terrain group 1
		Appended1,  // terrain group 2
		Count,
	};
	inline constexpr std::size_t kFixedMainRanges = static_cast<std::size_t>(MainRangeSlot::Appended0);

	/**
	 * @brief A main range, drawn by ascending order under the nvperf range "cs.dclf.colour.<name>".
	 *
	 * - depthPrepass: fixed slots only. Draws depth first, so a host fragment under an opaque texel fails the colour pass's EQUAL test.
	 */
	struct MainRangeContribution
	{
		MainRangeSlot slot = MainRangeSlot::Count;
		std::string_view name;
		std::uint8_t order = 0;
		bool depthPrepass = false;
	};

	/**
	 * @brief Objects a CS feature takes out of the opaque pass while heldWhile is on and replays after it, as Terrain Blending does.
	 * The first group whose propertyFlags match takes the object. Decals and layers draw in their own groups and are never held.
	 */
	struct HeldGroupContribution
	{
		ClassifyInput heldWhile = ClassifyInput::Count;
		MainRangeSlot slot = MainRangeSlot::Count;
		std::string_view name;
		std::uint8_t order = 0;
		std::uint64_t propertyFlags = 0;
	};

	// The near twin draws Appended0's near objects a second time in the depth segment, into the feature's own depth target.
	// Integrations/TerrainBlending defines both.

	/** @brief Render thread, per depth commit. Writes eye xyz and distance w. False means no test this frame. */
	bool NearTwinTest(float (&a_eyeDistance)[4]);
	/** @brief Render thread. The target, with the main depth's description. Empty when the feature is not loaded. */
	FrameAnchors::Texture NearTwinDepth();
}
