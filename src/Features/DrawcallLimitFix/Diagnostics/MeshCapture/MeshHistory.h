#pragma once

// What happened to the meshes' index pool ranges and drawn index ranges, always recorded, in fixed memory. A capture writes it for
// the meshes it finds drawn. The buffers' own history is RenderGraph::Engine::Buffers::GeometryHistory.

#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/Render/Resources/IndexRanges.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <span>
#include <vector>

namespace DCLF::Diagnostics::MeshHistory
{
	struct PoolEvent
	{
		enum class What : std::uint32_t
		{
			Given,
			Released,
			Waiting,    // no room yet: the slot has no range
			RelaidOut,  // every range moved and copied again: slot is their count, first the new end
			Rebuilt     // every range given out anew
		};
		std::uint64_t contents = 0;  // the index buffer's, GeometryBuffers::indexContents
		std::uint32_t frame = 0;
		What what = What::Given;
		std::uint32_t slot = 0;  // the geometry slot
		std::uint32_t first = 0, count = 0;
		std::uint32_t copies = 0;  // how many ranges the same update copied
	};

	/** @brief An entry that draws some of its index ranges (object LOD) changed which. */
	struct RangeEvent
	{
		const void* shape = nullptr;
		std::uint32_t frame = 0;
		std::uint32_t ranges = 0;
		std::uint32_t indices = 0;                // of all ranges
		std::uint32_t first = 0, firstCount = 0;  // the first range
		std::uint32_t end = 0;                    // past the last index drawn
	};

	/** @brief The render thread, where the index pool is updated. */
	void NotePool(const Draws::IndexRanges::Update& a_update, const Draws::IndexRanges& a_pool);
	/** @brief The scene lane. */
	void NoteEntryRanges(const void* a_shape, std::span<const Api::EntryRange> a_ranges);

	/** @brief Any thread. Oldest first. a_lost: how many older ones were replaced. */
	std::vector<PoolEvent> PoolEvents(std::uint64_t& a_lost);
	std::vector<RangeEvent> RangeEvents(std::uint64_t& a_lost);

	std::uint64_t MemoryBytes();
}
