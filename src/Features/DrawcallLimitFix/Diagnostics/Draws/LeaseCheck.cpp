// Whether every row that names static geometry lies in memory the same snapshot's leases keep. A row that does not would read another
// object's bytes once the old place is used again, which no validation layer sees. Every build but a release profile checks it.

#include "DrawsState.h"
#include "SceneRenderer/Observe/LeaseEvents.h"
#include "Observers.h"

#include "SceneRenderer/Render/Payload/KeptStores.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	namespace
	{
		void Report(const std::string& a_what)
		{
			logger::error("[DCLF] {}", a_what);
			if (::RenderGraph::Frame::Driver::MismatchFatal())
				::RenderGraph::Fatal("DCLF geometry leases", fmt::format("{}. Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_what));
		}
	}

	void CheckGeometryLeases(const GeometryPosted& a_posted)
	{
		const auto& streams = a_posted.streams;
		if (!streams.tables)
			return;
		const auto& tables = *streams.tables;
		// The snapshot builder's own. The changed slots are checked at once, and all of them now and then, for a slot that changed
		// without a note.
		static LogCursor cursor;
		static std::uint32_t posts = 0;
		const auto check = [&](std::size_t a_slot) {
			if (a_slot >= tables.geometries.size() || a_slot >= tables.geometryImports.size())
				return;
			const auto* at = streams.geometries.At(a_slot);
			if (!at)
				return;
			const auto& row = *at;
			const auto& record = tables.geometries[a_slot];
			const auto& import = tables.geometryImports[a_slot];
			const auto vertices = GpuResources::PlaceOf(import.vertexOwner), indices = GpuResources::PlaceOf(import.indexOwner);
			const char* outside = GeometryOutsideLease(row, record, vertices, indices);
			if (!outside)
				return;
			Report(fmt::format("geometry slot {}: {} lies outside its lease (row: vertices {}+{} for {} bytes, indices {:#x} for {} bytes, {} from {}; leased: "
							   "vertices {}+{} at {:#x} for {} bytes, indices {}+{} at {:#x} for {} bytes)",
				a_slot, outside, row.vertexBufferRef.viewSlot, row.vertexBufferRef.byteOffset, row.vertexBufferSize, row.indexBufferAddress, row.indexBufferSize,
				row.indexCount, row.firstIndex, vertices.ref.viewSlot, vertices.ref.byteOffset, vertices.address, vertices.size, indices.ref.viewSlot,
				indices.ref.byteOffset, indices.address, indices.size));
		};
		auto& counts = DrawsState::Get().leases;
		std::uint64_t rows = 0;
		if (cursor.Continues(tables.geometryLog, streams.generation) && ++posts % 60) {
			for (const std::uint32_t slot : cursor.Unread(tables.geometryLog)) {
				check(slot);
				++rows;
			}
		} else {
			rows = tables.geometries.size();
			for (std::size_t slot = 0; slot < tables.geometries.size(); ++slot)
				check(slot);
		}
		cursor.Restart(streams.generation);
		cursor.Advance(tables.geometryLog);
		counts.posts.fetch_add(1, std::memory_order_relaxed);
		counts.geometryRows.fetch_add(rows, std::memory_order_relaxed);
	}

	void CheckMeshLease(const MeshRowSent& a_sent)
	{
		DrawsState::Get().leases.meshRows.fetch_add(1, std::memory_order_relaxed);
		if (a_sent.outside)
			Report(fmt::format("{} mesh {}: {} lies outside its lease", a_sent.table, a_sent.slot, a_sent.outside));
	}
}
