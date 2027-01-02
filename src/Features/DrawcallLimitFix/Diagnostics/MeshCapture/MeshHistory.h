#pragma once

// Which mesh the scene read of each shape and which it drew the shape with, always recorded, in fixed memory. A capture writes it for the
// objects it finds drawn, and for those drawn with another mesh than their shape has.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Observe/MirrorEvents.h"
#include "SceneRenderer/Observe/SceneEvents.h"

#include <cstdint>
#include <span>
#include <vector>

namespace DCLF::Diagnostics::MeshHistory
{
	/**
	 * @brief What the scene learned of a shape's mesh, and what it drew the shape with. By the shape's address, which the engine gives to
	 * another shape once it has freed this one, so the events before a Captured can be an earlier shape's.
	 */
	struct ShapeEvent
	{
		enum class What : std::uint32_t
		{
			Captured,   // its record was read from the engine at an attach or a leaf's change
			Updated,    // a hook said its mesh was changed
			Detached,   // it left the world
			SlotGiven,  // slot was given this mesh for it
			Drawn       // object draws from slot from now on
		};
		const void* shape = nullptr;
		std::uint64_t vertices = 0, indices = 0;  // the buffers' contents (Buffers::ContentsOf). 0: none, or not in the pool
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
	/** @brief Any thread. Oldest first. a_lost: how many older ones were replaced. */
	std::vector<ShapeEvent> ShapeEvents(std::uint64_t& a_lost);

	std::uint64_t MemoryBytes();
}
