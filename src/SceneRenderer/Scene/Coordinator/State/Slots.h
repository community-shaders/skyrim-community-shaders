#pragma once

// The slot tables, their indices by key, object indices, slot references and the geometry scan's index.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace SceneRenderer::MeshDetail
{
	class Detail;
}

namespace SceneRenderer::Scene
{
	/**
	 * @brief A holder's reference to a slot. Each holder counts its own through Move and gives it back the same way, so the counts
	 * are always the sum of the holders and are never made again from a list of them. A copy is not counted. A table's Clear
	 * drops every count, so the holders must be cleared with it (ResetSlotTables).
	 */
	struct SlotReference
	{
		static constexpr std::uint32_t kNone = ~0u;
		std::uint32_t slot = kNone, generation = 0;
		bool operator==(const SlotReference&) const = default;
		explicit operator bool() const { return slot != kNone; }
		/** @brief To a_slot's occupant, none for a free slot. Not counted yet. */
		static SlotReference To(const org::async::SlotTable& a_table, std::uint32_t a_slot)
		{
			SlotReference reference;
			if (a_table.Alive(a_slot)) {
				reference.slot = a_slot;
				reference.generation = a_table.Generation(a_slot);
			}
			return reference;
		}
		/** @brief Gives back what it holds and counts a_to instead. */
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
		SceneTables tables;
		// Bumping it invalidates every entry's object index at once.
		std::uint32_t objectStamp = 1;
		ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> geometryIndex;
		ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash> pipelineIndex;
		ankerl::unordered_dense::map<std::pair<const RE::BSShaderMaterial*, std::uint32_t>, std::uint32_t> materialIndex;
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::vector<std::uint32_t>> materialDependents;
		std::uint32_t tablesGeneration = 0;
		std::uint32_t materialVersions = 0;  // the last Tables::materialVersion handed out
		std::array<std::uint64_t, kChangeCauseCount> reportedChangeCounts{};
		std::vector<std::uint32_t> refreshedGeometry;  // geometry slots re-resolved in place this walk
		// Slot liveness, counted from the logs. Objects drawing a stale geometry slot are rewritten.
		struct SlotReferences
		{
			struct Counted
			{
				SlotReference geometry, pipeline, material;
			};
			LogCursor objects, links;
			std::vector<Counted> object;  // per object slot
			std::vector<SlotReference> link;  // per geometry slot
		} slotReferences;
		std::vector<std::uint32_t> freedGeometry;
		std::vector<std::uint32_t> staleGeometrySlots;
		BufferSlots bufferSlots;                // the live slots' records, by buffer
		MovedBuffers::Cursor movedGeometry;     // GpuResources::Scene()'s moves
		std::vector<ID3D11Buffer*> movedBuffers;  // FollowMovedGeometry's scratch
		std::vector<std::uint32_t> movedSlots;
		/**
		 * @brief Geometry slot to object slots, keys only and checked again at the scan. An entry may go stale but none is missing.
		 * A stale slot's objects are those under the heads its range links lead back to.
		 */
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> headObjects;
		std::vector<std::uint32_t> objectHead, objectHeadAt;  // per object slot: its head (kNoNextRange: none) and its index under it
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> linkedFrom;  // geometry slot: the slots linked to it
		bool geometryResolvedLastWalk = false;
		// Only a freed slot can leave a bound object pointing at a dead slot, so CheckObjectSlots runs only then.
		bool slotsFreedThisFrame = true;
		struct GeometrySource
		{
			const RE::BSGraphics::TriShape* key = nullptr;
			const void* shape = nullptr;  // the BSGeometry it is drawn for, named when its indices do not fit
			ID3D11Buffer* vertexBuffer = nullptr;
			ID3D11Buffer* indexBuffer = nullptr;
			std::uint64_t vertexDesc = 0;
			std::uint32_t vertexCount = 0;
			std::uint32_t indexCount = 0;
			std::uint32_t firstIndex = 0;  // an index range (object LOD's visible ranges); 0: the whole
			std::array<std::uint32_t, 2> lodEnds{};  // GeometryBuffers::lodEnds
			std::shared_ptr<MeshDetail::Detail> detail;
			bool layer = false;            // a non-TriShape key (Tables::geometryLayerKey): a layer's second index list, particle quads
			bool ownsBuffers = false;      // key is DCLF's own and never reused: its slot follows it to other buffers, for every object on it

			GeometryKey SlotKey() const { return ownsBuffers ? GeometryKey{ key } : GeometryKey{ key, vertexBuffer, indexBuffer }; }

			/**
			 * @brief The index count to draw from an index buffer of a_indexBytes (0: not known yet): whole triangles inside it.
			 * An object LOD shape's segments can count more triangles than its 16-bit triangle count, which sizes the buffer. D3D11 reads
			 * the missing indices as 0 and draws nothing for them. Here they would be the next mesh's indices in the shared index pool.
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
		ankerl::unordered_dense::set<const void*> clampedShapes;  // the shapes NoteClampedIndices has logged
	};
}
