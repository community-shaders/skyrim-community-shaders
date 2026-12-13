// SceneTables' slot and column maintenance. Runs on the coordinator's scene lane, on its own live tables.

#include "Features/DrawcallLimitFix/Core/Scene/Model/Tables.h"

#include "Features/DrawcallLimitFix/Core/Scene/Coordinator/Internal.h"
#include "RenderGraph/Fatal.h"

namespace DCLF
{
	void SceneTables::GrowObjects(std::size_t a_count)
	{
		if (a_count <= objects.size())
			return;
		// A draw's object word carries the index below its local shadow lights (kObjectIndexMask).
		if (a_count > std::size_t(kObjectIndexMask) + 1)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} object slots do not fit a draw's object word ({} at most)", a_count, kObjectIndexMask + 1u));
		const std::size_t first = objects.size();
		objects.resize(a_count, FreeObjectRecord());
		objectGeometry.resize(a_count, nullptr);
		objectIdentity.resize(a_count, 0);
		objectGroup.resize(a_count, 0);
		ancestorValue.resize(a_count, ObjectAncestorValue{});
		skinPartitions.resize(a_count, 0);
		skinLodPartitions.resize(a_count, 0);
		draws.resize(a_count, DrawSequence{});
		boneOffset.resize(a_count, 0);
		boneRows.resize(a_count, 0);
		// A new slot's first occupant has a generation of its own.
		slotGeneration.resize(a_count, 0);
		for (std::size_t slot = first; slot < a_count; ++slot)
			slotGeneration[slot] = ++ownerSerial;
		boneGeneration.resize(a_count, 0);
		extraOffset.resize(a_count, kNoExtraRows);
		shadowTechnique.resize(a_count, 0);
		shadowReject.resize(a_count, 0);
		for (auto& column : occlusionTechnique)
			column.resize(a_count, 0);
		listedRoot.resize(a_count, nullptr);
		hasFadeNode.resize(a_count, 0);
		fadeDistance.resize(a_count, 0.0f);
		residentSlot.resize(a_count, 0);
		streamRow.resize(a_count, kNoStreamRow);
		shadowDiffuse.resize(a_count, nullptr);
		shadowMaterial.resize(a_count, nullptr);
		objectSeen.resize(a_count, 0);
		sceneFlags.resize(a_count, FreeObjectRecord().flags);
		layerBase.resize(a_count, kNoObjectSlot);
		layerOf.resize(a_count, kNoObjectSlot);
	}

	SceneTables::Columns SceneTables::ColumnsOf(std::uint32_t a_slot) const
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
		columns.boneOffset = boneOffset[a_slot];
		columns.boneRows = boneRows[a_slot];
		columns.shadowTechnique = shadowTechnique[a_slot];
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			columns.occlusionTechnique[v] = occlusionTechnique[v][a_slot];
		columns.streamRow = streamRow[a_slot];
		columns.sceneFlags = sceneFlags[a_slot];
		columns.skinPartitions = skinPartitions[a_slot];
		columns.skinLodPartitions = skinLodPartitions[a_slot];
		columns.shadowReject = shadowReject[a_slot];
		columns.resident = residentSlot[a_slot];
		return columns;
	}

	std::uint32_t SceneTables::CausesBetween(const Columns& a, const Columns& b)
	{
		auto same = [](const auto& a_left, const auto& a_right) { return std::memcmp(&a_left, &a_right, sizeof(a_left)) == 0; };
		std::uint32_t causes = 0;
		const auto& x = a.object;
		const auto& y = b.object;
		// Placement is FrameValues', not a column.
		if (x.flags != y.flags || x.materialIndex != y.materialIndex || x.pipelineIndex != y.pipelineIndex || a.draw.pipelineIndex != b.draw.pipelineIndex ||
			!same(a.fadeDistance, b.fadeDistance) || a.sceneFlags != b.sceneFlags || a.hasFadeNode != b.hasFadeNode)
			causes |= kChangeBindings;
		if (!same(a.ancestorValue, b.ancestorValue))
			causes |= kChangeAncestorValue;
		if (a.skinPartitions != b.skinPartitions || a.skinLodPartitions != b.skinLodPartitions || a.boneOffset != b.boneOffset || a.boneRows != b.boneRows)
			causes |= kChangeSkin;
		if (a.extraOffset != b.extraOffset || !same(a.extras, b.extras))
			causes |= kChangeExtras;
		if (a.shadowTechnique != b.shadowTechnique || a.shadowReject != b.shadowReject || a.occlusionTechnique != b.occlusionTechnique || a.shadowDiffuse != b.shadowDiffuse ||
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

	std::uint32_t SceneTables::PlaceBones(std::uint32_t a_slot, std::uint32_t a_rows)
	{
		if (a_rows && boneRows[a_slot] == a_rows)
			return boneOffset[a_slot];
		FreeBones(a_slot);
		std::uint32_t offset;
		auto run = std::ranges::find_if(boneFree, [&](const auto& a_free) { return a_free.second >= a_rows; });
		if (run != boneFree.end()) {
			offset = run->first;
			const std::uint32_t rest = run->second - a_rows;
			boneFree.erase(run);
			if (rest)
				boneFree.emplace(offset + a_rows, rest);
		} else {
			offset = boneTop;
			boneTop += a_rows;
			// FrameValues' palettes grow with it. No block moves.
			if (boneTop > boneCapacity)
				boneCapacity = (boneTop + kBoneGrowRows - 1) / kBoneGrowRows * kBoneGrowRows;
		}
		boneOffset[a_slot] = offset;
		boneRows[a_slot] = a_rows;
		boneGeneration[a_slot] = ++ownerSerial;
		return offset;
	}

	void SceneTables::ReturnBones(std::uint32_t a_offset, std::uint32_t a_rows)
	{
		if (!a_rows)
			return;
		auto [at, inserted] = boneFree.emplace(a_offset, a_rows);
		if (!inserted)
			return;  // already free: a reset table's retirement after its clear
		if (auto next = std::next(at); next != boneFree.end() && at->first + at->second == next->first) {
			at->second += next->second;
			boneFree.erase(next);
		}
		if (at != boneFree.begin()) {
			if (auto previous = std::prev(at); previous->first + previous->second == at->first) {
				previous->second += at->second;
				boneFree.erase(at);
				at = previous;
			}
		}
		if (at->first + at->second == boneTop) {
			boneTop = at->first;
			boneFree.erase(at);
		}
	}

	void SceneTables::FreeBones(std::uint32_t a_slot)
	{
		if (a_slot >= boneRows.size())
			return;
		if (boneRows[a_slot]) {
			Retire(kRetiredBones, boneOffset[a_slot], boneRows[a_slot]);
			releasedBlocks.push_back({ boneOffset[a_slot], boneRows[a_slot], boneGeneration[a_slot] });
		}
		boneOffset[a_slot] = 0;
		boneRows[a_slot] = 0;
		boneGeneration[a_slot] = 0;
	}

	void SceneTables::ResetObject(std::uint32_t a_slot)
	{
		SetClassMembers(a_slot, Api::EntryClass::None, 0, 0);
		const auto before = ColumnsOf(a_slot);
		FreeExtras(a_slot);
		FreeBones(a_slot);
		objects[a_slot] = FreeObjectRecord();
		objectGeometry[a_slot] = nullptr;
		// The set is applied once a frame, so a slot freed after it must leave every phase now. The shadow builds read setPhases.
		if (a_slot < setPhases.size() && setPhases[a_slot]) {
			setPhases[a_slot] = 0;
			NotePublished(a_slot);
		}
		objectIdentity[a_slot] = 0;
		objectGroup[a_slot] = 0;
		// The slot's next occupant is a new owner.
		releasedSlots.push_back({ a_slot, 0, slotGeneration[a_slot] });
		slotGeneration[a_slot] = ++ownerSerial;
		ancestorValue[a_slot] = ObjectAncestorValue{};
		skinPartitions[a_slot] = 0;
		skinLodPartitions[a_slot] = 0;
		draws[a_slot] = DrawSequence{};
		shadowTechnique[a_slot] = 0;
		shadowReject[a_slot] = 0;
		for (auto& column : occlusionTechnique)
			column[a_slot] = 0;
		listedRoot[a_slot] = nullptr;
		hasFadeNode[a_slot] = 0;
		fadeDistance[a_slot] = 0.0f;
		residentSlot[a_slot] = 0;
		ClearStreamRow(a_slot);
		shadowDiffuse[a_slot] = nullptr;
		shadowMaterial[a_slot] = nullptr;
		objectSeen[a_slot] = 0;
		sceneFlags[a_slot] = FreeObjectRecord().flags;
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
		layerBase[a_slot] = kNoObjectSlot;
		layerOf[a_slot] = kNoObjectSlot;
		NoteWrite(a_slot, before);
	}

	void SceneTables::SetStreamRow(std::uint32_t a_slot, Api::VertexStreamRow a_row)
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
		} else if (const auto& held = streamRows[index]; held.source != a_row.source || held.first != a_row.first) {
			streamRowsReleased.emplace_back(held.source, held.first);
		}
		streamRows[index] = std::move(a_row);
	}

	void SceneTables::ClearStreamRow(std::uint32_t a_slot)
	{
		auto& index = streamRow[a_slot];
		if (index == kNoStreamRow)
			return;
		auto& row = streamRows[index];
		streamRowsReleased.emplace_back(row.source, row.first);
		row = {};
		Retire(kRetiredStreamRow, index);
		index = kNoStreamRow;
	}

	void SceneTables::ClearFrame()
	{
		// Every walk refills these lists and rewrites the slots' offsets into them.
		for (auto& members : classMembers)
			members.objects.clear();
		shadowTextureSet.clear();
		shadowTextureSeen.clear();
		shadowKeysUsed.clear();
		for (auto& keys : occlusionKeysUsed)
			keys.clear();
	}

	void SceneTables::Clear()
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
		GeometryColumns(clear);
		PipelineColumns(clear);
		MaterialColumns(clear);
		geometrySlots.Clear();
		pipelineSlots.Clear();
		materialSlots.Clear();
		usedMaterialBits.clear();
		usedPipelineBits.clear();
		shadowTextureChanges.clear();
		objects.clear();
		setPhases.clear();
		objectGeometry.clear();
		objectIdentity.clear();
		objectGroup.clear();
		geometries.clear();
		geometryLog.Invalidate();
		++geometryShapes;
		pipelines.clear();
		materials.clear();
		materialVersion.clear();
		pipelineBindingVersion.clear();
		ancestorValue.clear();
		families.Clear();
		for (auto& members : classMembers)
			members.objects.clear();
		skinPartitions.clear();
		skinLodPartitions.clear();
		geometryTemplate.clear();
		techniqueKeys.clear();
		techniqueRow.clear();
		techniqueConstants.clear();
		NoteConstantsWrite();
		permutations.clear();
		NotePipelinesWrite();
		draws.clear();
		rangeOrdinal.clear();
		rangeCount = {};
		boneOffset.clear();
		boneRows.clear();
		slotGeneration.clear();
		boneGeneration.clear();
		boneFree.clear();
		boneTop = 0;
		boneCapacity = 0;
		extraRows.clear();
		extraOffset.clear();
		extraFree.clear();
		shadowTechnique.clear();
		shadowReject.clear();
		for (auto& column : occlusionTechnique)
			column.clear();
		listedRoot.clear();
		hasFadeNode.clear();
		fadeDistance.clear();
		residentSlot.clear();
		InvalidateChangeLog();
		streamRows.clear();
		streamRowFree.clear();
		streamRowsReleased.clear();
		streamRow.clear();
		shadowDiffuse.clear();
		shadowMaterial.clear();
		shadowTextureSet.clear();
		shadowTextureSeen.clear();
		shadowKeysUsed.clear();
		for (auto& keys : occlusionKeysUsed)
			keys.clear();
		objectSeen.clear();
		sceneFlags.clear();
		layerBase.clear();
		layerOf.clear();
		objectFree.clear();
		liveObjects = 0;
		retiring.clear();
		objectsRetiring = 0;
		++slotEpoch;
	}

	void SceneTables::MarkMaterialUsed(std::uint32_t a_slot)
	{
		if (usedMaterialBits.size() <= a_slot / 64)
			usedMaterialBits.resize(a_slot / 64 + 1, 0);
		usedMaterialBits[a_slot / 64] |= 1ull << (a_slot % 64);
	}

	void SceneTables::MarkPipelineUsed(std::uint32_t a_slot)
	{
		if (usedPipelineBits.size() <= a_slot / 64)
			usedPipelineBits.resize(a_slot / 64 + 1, 0);
		usedPipelineBits[a_slot / 64] |= 1ull << (a_slot % 64);
	}
}
