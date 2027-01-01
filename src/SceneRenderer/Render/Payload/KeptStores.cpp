// Brings the kept stores up to a frame's tables from their change logs. Snapshot builder.

#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/Zones.h"

#include <atomic>

namespace SceneRenderer::Draws
{
	namespace
	{
		constexpr std::size_t kRecordsGrain = 1024;
	}

	void UpdateExtras(ExtrasStore& a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation, ExtrasOut& a_out)
	{
		DCLF_ZONE("CS.DCLF.Build.UpdateExtras");
		a_out = {};
		a_out.extraRows = static_cast<std::uint32_t>(a_tables.extraRows.size() / 4);
		a_out.extras = a_tables.extraRows.data();
		auto& s = a_store;
		s.rows.BeginBuild(a_oldestContentEpoch);
		if (!s.cursor.Continues(a_tables.changeLog, a_generation)) {
			s.cursor.Restart(a_generation);
			s.rows.Resync();
		} else {
			for (const auto& change : s.cursor.Unread(a_tables.changeLog)) {
				const std::uint32_t o = change.slot;
				if ((change.causes & kChangeExtras) && o < a_tables.extraOffset.size() && a_tables.extraOffset[o] != kNoExtraRows)
					s.rows.MarkRange(a_tables.extraOffset[o], kExtraRows);
			}
		}
		s.cursor.Advance(a_tables.changeLog);
		a_out.changes = s.rows.Take();
	}

	void UpdateObjectRecords(ObjectRecordStore& a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation,
		std::uint32_t a_frame, ObjectRecordsOut& a_out)
	{
		DCLF_ZONE("CS.DCLF.Build.UpdateObjectRecords");
		const std::size_t count = a_tables.objects.size();
		auto& s = a_store;
		s.records.BeginBuild(a_oldestContentEpoch);
		TracyCZoneN(updateRecordsZone, "CS.DCLF.Build.Objects.ApplyChanges", true);
		if (!s.cursor.Continues(a_tables.changeLog, a_generation) || s.records.Size() > count) {
			// First build, new tables, or a store that fell behind the log.
			auto& records = s.records.Mutable();
			records.resize(count);
			s.records.PrepareWrites(0, count);
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Build.Objects.Resync", count, kRecordsGrain, [&](std::size_t a_begin, std::size_t a_end) {
				DCLF_ZONE("CS.DCLF.Build.Objects.ResyncShards");
				for (std::size_t r = a_begin; r < a_end; ++r)
					BuildObjectRecord(a_tables, static_cast<std::uint32_t>(r), records[r]);
			});
			s.records.Resync();
			s.cursor.Restart(a_generation);
		} else {
			if (s.records.Size() < count) {
				auto& records = s.records.Mutable();
				const auto first = records.size();
				records.resize(count);
				for (std::size_t r = first; r < count; ++r) {
					BuildObjectRecord(a_tables, static_cast<std::uint32_t>(r), records[r]);
					s.records.Mark(r);
				}
			}
			BindlessObject fresh;
			s.changedObjects.Clear();
			for (const auto& change : s.cursor.Unread(a_tables.changeLog)) {
				// Each event reads the final table row.
				if (!(change.causes & kObjectRecordCauses) || change.slot >= count || !s.changedObjects.Add(change.slot))
					continue;
				BuildObjectRecord(a_tables, change.slot, fresh);
				(void)s.records.Set(change.slot, fresh);
			}
		}
		s.cursor.Advance(a_tables.changeLog);
		TracyCZoneEnd(updateRecordsZone);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::StoreUpdated<ObjectRecordStore>{ s, a_tables, a_frame });
		{
			DCLF_ZONE("CS.DCLF.Build.Objects.Snapshot");
			a_out = s.records.View();
		}
	}

	namespace
	{
		/** @brief A slice that does not cover its draw reads zeros past it, and its objects collapse without a word. */
		void CheckSlices(const GeometryBuffers& a_geometry, std::size_t a_slot)
		{
			if (!a_geometry.vertexAddress || !a_geometry.indexAddress)
				return;
			const std::uint64_t vertexNeeded = std::uint64_t(a_geometry.vertexCount) * a_geometry.vertexStride;
			const std::uint64_t indexNeeded = (std::uint64_t(a_geometry.firstIndex) + a_geometry.indexCount) * sizeof(std::uint16_t);
			if (a_geometry.vertexBytes >= vertexNeeded && a_geometry.indexBytes >= indexNeeded)
				return;
			static std::atomic<std::uint32_t> logged{ 0 };
			if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::warn("[DCLF] geometry slot {} draws past its buffers: {} vertices x {} bytes need {}, the slice holds {}; indices to {} need {}, the slice holds {}",
					a_slot, a_geometry.vertexCount, a_geometry.vertexStride, vertexNeeded, a_geometry.vertexBytes, a_geometry.firstIndex + a_geometry.indexCount, indexNeeded,
					a_geometry.indexBytes);
		}
	}

	void UpdateGeometryDraws(GeometryStore& a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation,
		std::uint32_t a_frame, KeptView<GeometryDraw>& a_out)
	{
		DCLF_ZONE("CS.DCLF.Build.UpdateGeometryDraws");
		const std::size_t count = a_tables.geometries.size();
		auto pack = [&](std::size_t a_slot) {
			CheckSlices(a_tables.geometries[a_slot], a_slot);
			return PackGeometryDraw(a_tables, static_cast<std::uint32_t>(a_slot), count);
		};
		auto& s = a_store;
		s.packed.BeginBuild(a_oldestContentEpoch);
		if (!s.cursor.Continues(a_tables.geometryLog, a_generation) || s.packed.Size() > count) {
			auto& packed = s.packed.Mutable();
			packed.resize(count);
			for (std::size_t g = 0; g < count; ++g)
				packed[g] = pack(g);
			s.packed.Resync();
			s.cursor.Restart(a_generation);
		} else {
			if (s.packed.Size() < count) {
				auto& packed = s.packed.Mutable();
				const auto first = packed.size();
				packed.resize(count);
				for (std::size_t g = first; g < count; ++g) {
					packed[g] = pack(g);
					s.packed.Mark(g);
				}
			}
			for (const std::uint32_t g : s.cursor.Unread(a_tables.geometryLog))
				if (g < count)
					(void)s.packed.Set(g, pack(g));
		}
		s.cursor.Advance(a_tables.geometryLog);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::StoreUpdated<GeometryStore>{ s, a_tables, a_frame });
		a_out = s.packed.View();
	}
}
