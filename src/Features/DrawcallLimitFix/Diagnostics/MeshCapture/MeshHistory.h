#pragma once

// What happened to the meshes' index pool ranges and drawn index ranges, always recorded, in fixed memory. A capture writes it for
// the meshes it finds drawn. The buffers' own history is RenderGraph::Engine::Buffers::GeometryHistory.

#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/Observe/MirrorEvents.h"
#include "SceneRenderer/Observe/SceneEvents.h"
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

	/**
	 * @brief What the scene learned of a shape's mesh, and what it drew the shape with. By the shape's address, which the engine gives to
	 * another shape once it has freed this one, so the events before a Captured can be an earlier shape's.
	 */
	struct ShapeEvent
	{
		enum class What : std::uint32_t
		{
			Captured,        // its record was read from the engine at an attach or a leaf's change
			CapturedAtLoad,  // the same, read on its loader thread before the attach
			Updated,         // a hook said its mesh was changed
			Detached,        // it left the world
			SlotGiven,       // slot was given this mesh for it
			Drawn            // object draws from slot from now on
		};
		const void* shape = nullptr;
		std::uint64_t vertices = 0, indices = 0;  // the buffers' contents, as GeometryHistory names them. 0: none, or not in the pool
		std::uint64_t sequence = 0;               // the capture's number. A capture older than the record it meets changes nothing
		std::uint32_t frame = 0;
		What what = What::Captured;
		std::uint32_t vertexCount = 0, indexCount = 0;
		std::uint32_t object = 0, slot = 0;
	};

	/** @brief The scene lane. */
	void NoteCapture(const SceneRenderer::SceneCapture::Records& a_records);
	void NoteUpdate(const void* a_shape);
	void NoteDetach(std::span<RE::BSGeometry* const> a_shapes);
	void NoteSlot(const MeshSlotWritten& a_event);
	/** @brief Any thread. As PoolEvents. */
	std::vector<ShapeEvent> ShapeEvents(std::uint64_t& a_lost);

	/** @brief The render thread, where the index pool is updated. */
	void NotePool(const Draws::IndexRanges::Update& a_update, const Draws::IndexRanges& a_pool);
	/** @brief The scene lane. */
	void NoteEntryRanges(const void* a_shape, std::span<const Api::EntryRange> a_ranges);

	/** @brief Any thread. Oldest first. a_lost: how many older ones were replaced. */
	std::vector<PoolEvent> PoolEvents(std::uint64_t& a_lost);
	std::vector<RangeEvent> RangeEvents(std::uint64_t& a_lost);

	std::uint64_t MemoryBytes();
}
