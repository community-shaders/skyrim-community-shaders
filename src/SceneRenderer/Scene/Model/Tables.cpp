// SceneTables' slot and column maintenance. Runs on the coordinator's scene lane, on its own live tables.

#include "SceneRenderer/Scene/Model/Tables.h"

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Scene/Coordinator/Internal.h"
#include "SceneRenderer/Scene/Model/BoneRows.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>

namespace SceneRenderer
{
	namespace
	{
		/** @brief Runs a_column(vector, value of a free slot...) for the published vectors parallel to objects, but setPhases and rangeOrdinal. */
		template <class F>
		void ForEachObjectColumn(SceneTables& a_tables, F&& a_column)
		{
			a_column(a_tables.objects, FreeObjectRecord());
			a_column(a_tables.objectGeometry);
			a_column(a_tables.objectIdentity);
			a_column(a_tables.ancestorValue);
			a_column(a_tables.drawnRanges);
			a_column(a_tables.draws);
			a_column(a_tables.boneOffset);
			a_column(a_tables.boneRows);
			a_column(a_tables.extraOffset, kNoExtraRows);
			a_column(a_tables.shadowTechnique);
			for (auto& column : a_tables.occlusionTechnique)
				a_column(column);
			a_column(a_tables.listedRoot);
			a_column(a_tables.hasFadeNode);
			a_column(a_tables.fadeDistance);
			a_column(a_tables.featureBits);
			a_column(a_tables.residentSlot);
			a_column(a_tables.streamRow, kNoStreamRow);
			a_column(a_tables.shadowDiffuse);
			a_column(a_tables.shadowMaterial);
			a_column(a_tables.sceneFlags, FreeObjectRecord().flags);
			a_column(a_tables.layerBase, kNoObjectSlot);
			a_column(a_tables.layerOf, kNoObjectSlot);
		}

		/** @brief The same for the coordinator's own, but slotGeneration. */
		template <class F>
		void ForEachLiveObjectColumn(LiveTables& a_tables, F&& a_column)
		{
			a_column(a_tables.objectGroup);
			a_column(a_tables.boneGeneration);
			a_column(a_tables.objectSeen);
		}
	}

	void SceneTables::GrowObjects(std::size_t a_count)
	{
		if (a_count <= objects.size())
			return;
		// A draw's object word carries the index below its local shadow lights (kObjectIndexMask).
		if (a_count > std::size_t(kObjectIndexMask) + 1)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} object slots do not fit a draw's object word ({} at most)", a_count, kObjectIndexMask + 1u));
		ForEachObjectColumn(*this, [&]<class T>(std::vector<T>& a_column, const std::type_identity_t<T>& a_free = {}) { a_column.resize(a_count, a_free); });
	}

	void LiveTables::GrowObjects(std::size_t a_count)
	{
		SceneTables::GrowObjects(a_count);
		ForEachLiveObjectColumn(*this, [&](auto& a_column) { a_column.resize(objects.size()); });
		// A new slot's first occupant has a generation of its own.
		while (slotGeneration.size() < objects.size())
			slotGeneration.push_back(++ownerSerial);
	}

	LiveTables::Columns LiveTables::ColumnsOf(std::uint32_t a_slot) const
	{
		Columns columns;
		if (a_slot >= objects.size())
			return columns;
		columns.object = objects[a_slot];
		columns.draw = draws[a_slot];
		columns.ancestorValue = ancestorValue[a_slot];
		columns.listedRoot = listedRoot[a_slot];
		columns.hasFadeNode = hasFadeNode[a_slot];
		columns.extraOffset = extraOffset[a_slot];
		if (columns.extraOffset != kNoExtraRows && (std::size_t(columns.extraOffset) + kExtraRows) * 4 <= extraRows.size())
			std::memcpy(columns.extras.data(), &extraRows[std::size_t(columns.extraOffset) * 4], sizeof(columns.extras));
		columns.geometry = objectGeometry[a_slot];
		columns.identity = objectIdentity[a_slot];
		columns.groupIdentity = objectGroup[a_slot];
		columns.shadowDiffuse = shadowDiffuse[a_slot];
		columns.shadowMaterial = shadowMaterial[a_slot];
		columns.fadeDistance = fadeDistance[a_slot];
		columns.featureBits = featureBits[a_slot];
		columns.boneOffset = boneOffset[a_slot];
		columns.boneRows = boneRows[a_slot];
		columns.shadowTechnique = shadowTechnique[a_slot];
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			columns.occlusionTechnique[v] = occlusionTechnique[v][a_slot];
		columns.streamRow = streamRow[a_slot];
		columns.sceneFlags = sceneFlags[a_slot];
		columns.drawnRanges = drawnRanges[a_slot];
		columns.resident = residentSlot[a_slot];
		return columns;
	}

	std::uint32_t LiveTables::CausesBetween(const Columns& a, const Columns& b)
	{
		auto same = [](const auto& a_left, const auto& a_right) { return std::memcmp(&a_left, &a_right, sizeof(a_left)) == 0; };
		std::uint32_t causes = 0;
		const auto& x = a.object;
		const auto& y = b.object;
		// Placement is FrameValues', not a column.
		if (x.flags != y.flags || x.materialIndex != y.materialIndex || x.pipelineIndex != y.pipelineIndex || a.draw.pipelineIndex != b.draw.pipelineIndex ||
			!same(a.fadeDistance, b.fadeDistance) || a.featureBits != b.featureBits || a.sceneFlags != b.sceneFlags || a.hasFadeNode != b.hasFadeNode ||
			a.listedRoot != b.listedRoot)
			causes |= kChangeBindings;
		if (!same(a.ancestorValue, b.ancestorValue))
			causes |= kChangeAncestorValue;
		if (a.drawnRanges != b.drawnRanges || a.boneOffset != b.boneOffset || a.boneRows != b.boneRows)
			causes |= kChangeSkin;
		if (a.extraOffset != b.extraOffset || !same(a.extras, b.extras))
			causes |= kChangeExtras;
		if (a.shadowTechnique != b.shadowTechnique || a.occlusionTechnique != b.occlusionTechnique || a.shadowDiffuse != b.shadowDiffuse ||
			a.shadowMaterial != b.shadowMaterial)
			causes |= kChangeShadow;
		auto geometryHalf = [](DrawSequence a_draw) {
			a_draw.pipelineIndex = 0;
			return a_draw;
		};
		if (x.geometryIndex != y.geometryIndex || !same(geometryHalf(a.draw), geometryHalf(b.draw)) || a.streamRow != b.streamRow || a.geometry != b.geometry ||
			a.identity != b.identity)
			causes |= kChangeGeometry;
		// A recycled slot is a new object even if its numeric columns happen to match.
		if (a.identity != b.identity || a.groupIdentity != b.groupIdentity)
			causes |= kChangeAll;
		if (a.resident != b.resident)
			causes |= kChangeMembership;
		return causes;
	}

	std::uint32_t LiveTables::PlaceBones(std::uint32_t a_slot, std::uint32_t a_rows)
	{
		if (a_rows && boneRows[a_slot] == a_rows)
			return boneOffset[a_slot];
		FreeBones(a_slot);
		const std::uint32_t offset = org::buffers::AllocateRange(boneFree, boneTop, a_rows);
		// FrameValues' palettes follow the top. No block moves.
		boneCapacity = BoneRows::Capacity(boneCapacity, boneTop);
		boneOffset[a_slot] = offset;
		boneRows[a_slot] = a_rows;
		boneGeneration[a_slot] = ++ownerSerial;
		return offset;
	}

	void LiveTables::ReturnBones(std::uint32_t a_offset, std::uint32_t a_rows)
	{
		(void)org::buffers::ReturnRange(boneFree, boneTop, a_offset, a_rows);
		// No version that is still held names a row past the top, so the tables may end there.
		boneCapacity = BoneRows::Capacity(boneCapacity, boneTop);
	}

	void LiveTables::FreeBones(std::uint32_t a_slot)
	{
		if (a_slot >= boneRows.size())
			return;
		if (boneRows[a_slot] && boneGeneration[a_slot]) {
			Retire(kRetiredBones, boneOffset[a_slot], boneRows[a_slot]);
			releasedBlocks.push_back({ boneOffset[a_slot], boneRows[a_slot], boneGeneration[a_slot] });
		}
		boneOffset[a_slot] = 0;
		boneRows[a_slot] = 0;
		boneGeneration[a_slot] = 0;
	}

	void LiveTables::BorrowBones(std::uint32_t a_slot, std::uint32_t a_owner)
	{
		FreeBones(a_slot);
		boneOffset[a_slot] = boneOffset[a_owner];
		boneRows[a_slot] = boneRows[a_owner];
	}

	void LiveTables::ResetObject(std::uint32_t a_slot)
	{
		SetClassMembers(a_slot, Api::EntryClass::None, nullptr);
		const auto before = ColumnsOf(a_slot);
		FreeExtras(a_slot);
		FreeBones(a_slot);
		// A free slot draws in no phase, also before the next commit.
		if (a_slot < setPhases.size() && setPhases[a_slot]) {
			setPhases[a_slot] = 0;
			NotePublished(a_slot);
		}
		// The slot's next occupant is a new owner.
		releasedSlots.push_back({ a_slot, 0, slotGeneration[a_slot] });
		slotGeneration[a_slot] = ++ownerSerial;
		ClearStreamRow(a_slot);
		// Both ends are noted for the publication, since the other end has no note of its own.
		if (const auto base = layerBase[a_slot]; base < layerOf.size() && layerOf[base] == a_slot) {
			layerOf[base] = kNoObjectSlot;
			NotePublished(base);
		}
		if (const auto layer = layerOf[a_slot]; layer < layerBase.size() && layerBase[layer] == a_slot) {
			layerBase[layer] = kNoObjectSlot;
			NotePublished(layer);
		}
		if (layerBase[a_slot] != kNoObjectSlot || layerOf[a_slot] != kNoObjectSlot)
			NotePublished(a_slot);
		const auto free = [&]<class T>(std::vector<T>& a_column, const std::type_identity_t<T>& a_free = {}) { a_column[a_slot] = a_free; };
		ForEachObjectColumn(*this, free);
		ForEachLiveObjectColumn(*this, free);
		NoteWrite(a_slot, before);
	}

	void LiveTables::WriteObject(std::uint32_t a_slot, ObjectRecord a_object, bool a_kept)
	{
		if (a_kept) {
			const auto& kept = objects[a_slot];
			a_object.flags = (a_object.flags & kSceneKeptFlags) | (kept.flags & ~kSceneKeptFlags);
			a_object.materialIndex = kept.materialIndex;
			a_object.pipelineIndex = kept.pipelineIndex;
		} else {
			// The accumulate phase allocates extras rows, since it derives the descriptors that need them.
			FreeExtras(a_slot);
			ancestorValue[a_slot] = ObjectAncestorValue{};
			fadeDistance[a_slot] = 0.0f;
			featureBits[a_slot] = 0;
		}
		objects[a_slot] = a_object;
	}

	void LiveTables::SetStreamRow(std::uint32_t a_slot, Api::VertexStreamRow a_row)
	{
		a_row.object = a_slot;
		auto& index = streamRow[a_slot];
		if (index == kNoStreamRow) {
			if (!streamRowFree.empty()) {
				index = streamRowFree.back();
				streamRowFree.pop_back();
			} else {
				index = static_cast<std::uint32_t>(streamRows.size());
				streamRows.emplace_back();
			}
		}
		streamRows[index] = std::move(a_row);
	}

	void LiveTables::ClearStreamRow(std::uint32_t a_slot)
	{
		auto& index = streamRow[a_slot];
		if (index == kNoStreamRow)
			return;
		streamRows[index] = {};
		Retire(kRetiredStreamRow, index);
		index = kNoStreamRow;
	}

	void LiveTables::Clear()
	{
		// Every owner goes with the slots. The released lists and ownerSerial outlive the clear.
		for (std::uint32_t slot = 0; slot < objects.size(); ++slot) {
			if (slot < boneRows.size() && boneRows[slot])
				releasedBlocks.push_back({ boneOffset[slot], boneRows[slot], BoneGeneration(slot) });
			if (objectGeometry[slot])
				releasedSlots.push_back({ slot, 0, SlotGeneration(slot) });
		}
		ClearClassMembers();
		auto clear = [](auto& a_column, auto&&...) { a_column.clear(); };
		ForEachObjectColumn(*this, clear);
		ForEachLiveObjectColumn(*this, clear);
		GeometryColumns(clear);
		PipelineColumns(clear);
		MaterialColumns(clear);
		geometrySlots.Clear();
		pipelineSlots.Clear();
		materialSlots.Clear();
		usedMaterialBits.clear();
		usedPipelineBits.clear();
		shadowTextureChanges.clear();
		setPhases.clear();
		geometryLog.Invalidate();
		++geometryShapes;
		families.Clear();
		shadowKeysUsed.clear();
		for (auto& keys : occlusionKeysUsed)
			keys.clear();
		NotePipelinesWrite();
		rangeOrdinal.clear();
		rangeCount = {};
		slotGeneration.clear();
		boneFree.clear();
		boneTop = 0;
		boneCapacity = 0;
		extraRows.clear();
		extraFree.clear();
		InvalidateChangeLog();
		streamRows.clear();
		streamRowFree.clear();
		objectFree.clear();
		liveObjects = 0;
		retiring.clear();
		objectsRetiring = 0;
		++slotEpoch;
	}
}
