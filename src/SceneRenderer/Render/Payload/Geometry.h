#pragma once

// Per-object helpers shared by the builds on DCLF's pool and the commits on the render thread.

namespace SceneRenderer::Draws
{
	/** @brief Visits the geometry slots an object draws, in BuildDrawsCS's order: its own, or its chain's. */
	template <class F>
	void ForEachDrawnGeometry(const SceneTables& a_tables, std::uint32_t a_firstSlot, std::uint32_t a_ranges, F&& a_draw);

	/** @brief What the buffer versions a_sealed names can hold. The payload holds all its records, so those parts are unbounded. */
	inline SceneFit SceneFitOf(const NamedVersions& a_sealed, const SceneBuffers& a_scene, std::uint64_t a_objectBuffers)
	{
		SceneFit fit;
		fit.objects = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_objectBuffers, UINT32_MAX));
		Extensions::FitSceneResources(a_sealed, a_scene.sceneResources, fit);
		return fit;
	}

	/**
	 * @brief Whether a_object's rows fit in the scene's buffers.
	 * An object past them waits for growth, so no draw or culling test reads past a buffer.
	 */
	inline bool ObjectFits(const SceneTables& a_tables, std::uint32_t a_object, const SceneFit& a_fit)
	{
		if (a_object >= a_fit.objects)
			return false;
		const auto families = a_tables.families.All();
		for (std::size_t f = 0; f < families.size(); ++f)
			if (!families[f].RowFits(a_object, a_fit.familyRows[f]))
				return false;
		if (a_object < a_tables.streamRow.size() && a_tables.streamRow[a_object] != kNoStreamRow) {
			const std::uint32_t row = a_tables.streamRow[a_object];
			if (row < a_tables.streamRows.size() && std::uint64_t(a_tables.streamRows[row].first) + a_tables.streamRows[row].count > a_fit.streamVertices)
				return false;
		}
		return true;
	}

	template <class F>
	void ForEachDrawnGeometry(const SceneTables& a_tables, std::uint32_t a_firstSlot, std::uint32_t a_ranges, F&& a_draw)
	{
		std::uint32_t slot = a_firstSlot;
		const std::uint32_t links = a_ranges & kRangeChain ? a_ranges & kRangeChainCount : 1u;
		for (std::uint32_t i = 0; i < links && slot < a_tables.geometries.size(); ++i) {
			a_draw(slot);
			slot = a_tables.geometries[slot].nextRange;
		}
	}

	inline std::uint32_t DrawnRangesOf(const SceneTables& a_tables, std::uint32_t a_object)
	{
		return a_object < a_tables.drawnRanges.size() ? a_tables.drawnRanges[a_object] : 0u;
	}

	/** @brief Each object's root slot. Empty without a producer. Fetch once per build or commit, not per object. */
	inline std::span<const std::uint32_t> ObjectRootsOf(const SceneTables& a_tables)
	{
		const auto* family = RootFamilyOf(a_tables);
		return family ? std::span<const std::uint32_t>(family->objectRow) : std::span<const std::uint32_t>();
	}

	/** @brief An object's fade root slot, ~0u for none. A shadow caster is dropped while its root fades. */
	inline std::uint32_t FadeRootOf(const SceneTables& a_tables, std::uint32_t a_object)
	{
		const auto* family = RootFamilyOf(a_tables);
		return family ? family->RowOf(a_object) : ~0u;
	}

	/** @brief Sets a main input's fade row. The slot and distance change only with its membership and bindings. */
	inline void SetFadeRow(DrawInput& a_input, std::span<const std::uint32_t> a_objectRoots, const SceneTables& a_tables, std::size_t a_object)
	{
		if (a_object < a_objectRoots.size())
			a_input.fadeRoot = a_objectRoots[a_object];
		if (!(a_input.flags & (kObjectFadeTest | kObjectHeightTest)) || a_object >= a_tables.fadeDistance.size() || a_object >= a_tables.hasFadeNode.size())
			return;
		if (!a_tables.hasFadeNode[a_object])
			return;  // no fade node: nothing to measure
		a_input.fadeDistance = a_tables.fadeDistance[a_object];
	}

	// Sets a draw template's geometry. The second stream repeats the first unless the draw has its own, such as face positions.
	inline void SetSequenceGeometry(DrawSequence& a_sequence, const GeometryBuffers& a_geometry, bool a_ownStream = false)
	{
		if (!a_ownStream) {
			a_sequence.streamBufferRef = a_geometry.vertexRef;
			a_sequence.streamBufferSize = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_geometry.vertexBytes, UINT32_MAX));
			a_sequence.streamStride = a_geometry.vertexStride;
		}
		a_sequence.vertexBufferRef = a_geometry.vertexRef;
		a_sequence.vertexBufferSize = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_geometry.vertexBytes, UINT32_MAX));
		a_sequence.vertexStride = a_geometry.vertexStride;
		a_sequence.indexBufferAddress = a_geometry.indexAddress;
		a_sequence.indexBufferSize = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_geometry.indexBytes, UINT32_MAX));
		a_sequence.indexCount = a_geometry.indexCount;
		a_sequence.firstIndex = a_geometry.firstIndex;
	}

	inline GeometryDraw PackGeometryDraw(const SceneTables& a_tables, std::uint32_t a_slot, std::size_t a_count)
	{
		const auto& geometry = a_tables.geometries[a_slot];
		return { geometry.vertexRef, static_cast<std::uint32_t>(std::min<std::uint64_t>(geometry.vertexBytes, UINT32_MAX)), geometry.vertexStride,
			geometry.indexAddress, static_cast<std::uint32_t>(std::min<std::uint64_t>(geometry.indexBytes, UINT32_MAX)), geometry.indexCount, geometry.firstIndex,
			geometry.nextRange < a_count ? geometry.nextRange : kNoNextRange, geometry.lodEnds };
	}

	/** @brief Updates the geometry slots' draws from the store's log, or packs them all without a store. */
	void UpdateGeometryDraws(GeometryStore* a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation,
		std::uint32_t a_frame, GeometryDrawsOut& a_out);

	// ---- The vertex stream, used for face positions. Each row gets a GeometryDraw after the geometry slots,
	// whose vertex buffer view is the row's range of the stream buffer.

	// Object a_object's stream row GeometryDraw, or ~0u when there is none. Indices follow the geometry slots.
	inline std::uint32_t StreamGeometry(const SceneTables& a_tables, std::size_t a_object, RenderGraph::BufferRef a_vertices)
	{
		if (!a_vertices || a_object >= a_tables.streamRow.size() || a_tables.streamRow[a_object] == kNoStreamRow)
			return ~0u;
		return static_cast<std::uint32_t>(a_tables.geometries.size() + a_tables.streamRow[a_object]);
	}

	inline bool IsStreamObject(const SceneTables& a_tables, std::size_t a_object)
	{
		return a_object < a_tables.streamRow.size() && a_tables.streamRow[a_object] != kNoStreamRow;
	}

	// Call after PackGeometryDraws. Appends the stream rows in streamRows order.
	inline void AppendStreamRows(const SceneTables& a_tables, RenderGraph::BufferRef a_vertices, GeometryDrawsOut& a_geometries)
	{
		if (!a_vertices)
			return;
		auto& a_out = a_geometries.streamRows;
		for (const auto& row : a_tables.streamRows) {
			GeometryDraw draw{};
			if (row.object == Api::VertexStreamRow::kNoObject) {
				draw.nextRange = kNoNextRange;
				a_out.push_back(draw);
				continue;
			}
			draw.vertexBufferRef = a_vertices + std::uint64_t(row.first) * kStreamVertexBytes;
			draw.vertexBufferSize = row.count * kStreamVertexBytes;
			draw.vertexStride = kStreamVertexBytes;
			draw.nextRange = kNoNextRange;
			a_out.push_back(draw);
		}
	}

	inline void SetSequenceStream(DrawSequence& a_sequence, const SceneTables& a_tables, std::size_t a_object, RenderGraph::BufferRef a_vertices)
	{
		const auto& row = a_tables.streamRows[a_tables.streamRow[a_object]];
		a_sequence.streamBufferRef = a_vertices + std::uint64_t(row.first) * kStreamVertexBytes;
		a_sequence.streamBufferSize = row.count * kStreamVertexBytes;
		a_sequence.streamStride = kStreamVertexBytes;
	}
}
