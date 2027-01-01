#pragma once

#include <cstdint>

// The segments alone, for headers that need their count. Keep the often-changing description fields out of this header.

namespace RenderGraph::Frame
{
	/** @brief The declared frame's segments, in frame order. */
	enum class SegmentId : std::uint8_t
	{
		PreDepth,  // the frame's start (cubemap faces, face tint, water effects) and the EarlyPrepass clients
		PreMain,   // the depth copy, Terrain Blending, the shadow mask, light culling and the Prepass clients
		Deferred,  // deferred passes, composite, water mask, RenderWorld scopes, kMAIN copy, water and the post-water composite
		Sun,       // precipitation, under water the water, the sun's occlusion query. Between DCLF's forward and first-person epochs
		Ui,        // every frame kind: in world frames volumetric lighting through the tonemap first, then the menus, movies and overlay
		Count
	};
	inline constexpr std::uint32_t kSegments = static_cast<std::uint32_t>(SegmentId::Count);

	const char* SegmentName(SegmentId a_segment);
}
