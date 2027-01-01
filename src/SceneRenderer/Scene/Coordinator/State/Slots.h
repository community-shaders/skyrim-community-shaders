#pragma once

#include "SceneRenderer/Scene/Coordinator/State/BufferSlots.h"
#include "SceneRenderer/Scene/Model/Tables.h"

// The slot tables and their indices by key, the slot references and the geometry scan's index.

namespace SceneRenderer::Scene
{
	/**
	 * @brief A counted reference to a slot. Move counts the new slot and gives back the old, so a slot's count is always its holders'. A copy
	 * is not counted. A table's Clear drops the counts, so the holders must be cleared with it (ResetSlotTables).
	 */
	struct SlotReference
	{
		static constexpr std::uint32_t kNone = ~0u;
		std::uint32_t slot = kNone, generation = 0;
		bool operator==(const SlotReference&) const = default;
		explicit operator bool() const { return slot != kNone; }
		/** @brief Not counted yet. None for a free slot. */
		static SlotReference To(const org::async::SlotTable& a_table, std::uint32_t a_slot)
		{
			SlotReference reference;
			if (a_table.Alive(a_slot)) {
				reference.slot = a_slot;
				reference.generation = a_table.Generation(a_slot);
			}
			return reference;
		}
		void Move(org::async::SlotTable& a_table, const SlotReference& a_to)
		{
			if (*this == a_to)
				return;
			if (slot != kNone)
				a_table.Release(slot, generation);
			if (a_to.slot != kNone)
				a_table.AddRef(a_to.slot, a_to.generation);
			*this = a_to;
		}
		void Drop(org::async::SlotTable& a_table) { Move(a_table, SlotReference()); }
	};

	struct CoordinatorSlots
	{
		LiveTables tables;
		ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> geometryIndex;
		ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash> pipelineIndex;
		ankerl::unordered_dense::map<std::pair<const RE::BSShaderMaterial*, std::uint32_t>, std::uint32_t> materialIndex;
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::vector<std::uint32_t>> materialDependents;
		std::uint32_t tablesGeneration = 0;
		std::uint32_t materialVersions = 0;
		std::vector<std::uint32_t> refreshedGeometry;  // re-resolved in place this walk
		// Counted from the logs. Objects that draw a stale geometry slot are rewritten.
		struct SlotReferences
		{
			struct Counted
			{
				SlotReference geometry, pipeline, material;
			};
			LogCursor objects, links;
			std::vector<Counted> object;
			std::vector<SlotReference> link;
		} slotReferences;
		std::vector<std::uint32_t> freedGeometry;
		BufferSlots bufferSlots;          // of the live slots
		std::uint64_t movedGeometry = 0;  // GpuResources::MovedSince's cursor
		std::vector<std::uint64_t> movedBuffers;
		std::vector<std::uint32_t> movedSlots;
		/** @brief Keys only, checked again at the scan: an entry may be stale but none is missing. Range links lead back to a head. */
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> headObjects;
		std::vector<std::uint32_t> objectHead, objectHeadAt;  // per object: its head, or kNoNextRange, and its index under it
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> linkedFrom;
		// CheckObjectSlots runs then: only a freed slot can leave a bound object pointing at a dead one.
		bool slotsFreedThisFrame = true;
		struct GeometrySource
		{
			const RE::BSGraphics::TriShape* key = nullptr;
			const void* shape = nullptr;  // the BSGeometry, for the log
			ID3D11Buffer* vertexBuffer = nullptr;
			ID3D11Buffer* indexBuffer = nullptr;
			std::uint64_t vertexDesc = 0;
			std::uint32_t vertexCount = 0;
			std::uint32_t indexCount = 0;
			std::uint32_t firstIndex = 0;  // of an index range (object LOD). 0 for the whole
			std::array<std::uint32_t, 2> lodEnds{};
			bool layer = false;        // a non-TriShape key: a layer's second index list, or particle quads
			bool ownsBuffers = false;  // the key is DCLF's own and never reused, so its slot follows it to other buffers

			GeometryKey SlotKey() const { return ownsBuffers ? GeometryKey{ key } : GeometryKey{ key, vertexBuffer, indexBuffer, lodEnds }; }

			/**
			 * @brief Whole triangles inside a_indexBytes (0: not known yet). An object LOD shape's segments can count more triangles than its buffer
			 * has. D3D11 reads the missing indices as 0, but here they would be the next mesh's in the shared index pool.
			 */
			std::uint32_t DrawnIndices(std::uint64_t a_indexBytes) const
			{
				if (!a_indexBytes)
					return indexCount;
				const std::uint64_t held = a_indexBytes / sizeof(std::uint16_t);
				const std::uint64_t left = held > firstIndex ? held - firstIndex : 0;
				return indexCount <= left ? indexCount : static_cast<std::uint32_t>(left / 3 * 3);
			}
		};
		ankerl::unordered_dense::set<const void*> clampedShapes;
	};
}
