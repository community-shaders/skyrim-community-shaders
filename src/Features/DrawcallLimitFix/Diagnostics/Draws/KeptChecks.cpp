// Kept stores against a rebuild from the tables, each check on its store's thread, and the shading rows' sampling (set parity).

#include "DrawsState.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Observers.h"
#include "SceneRenderer/Observe/DrawEvents.h"

namespace DCLF::Diagnostics
{
	namespace
	{
		/** @brief One buffer's uploaded rows against the view they were sent from. a_first gets the first difference. */
		bool CompareExtras(const std::vector<float>& a_mirror, const ExtrasOut& a_out, const SceneTables* a_tables, std::string* a_first)
		{
			const std::uint32_t rows = a_out.Rows();
			// A freed block's rows are neither read nor journalled, so only blocks a live object owns are compared.
			std::vector<std::uint8_t> owned;
			if (a_tables) {
				owned.assign((std::size_t(rows) + kExtraRows - 1) / kExtraRows, 0);
				for (const std::uint32_t offset : a_tables->extraOffset)
					if (offset != kNoExtraRows && offset / kExtraRows < owned.size())
						owned[offset / kExtraRows] = 1;
			}
			for (std::uint32_t row = 0; row < rows; ++row) {
				const float* u = &a_mirror[std::size_t(row) * 4];
				const float* t = a_out.Row(row);
				if (std::memcmp(u, t, 16) == 0)
					continue;
				if (!owned.empty() && !owned[row / kExtraRows])
					continue;
				if (a_first)
					*a_first = fmt::format("row {} of {} (version {}): uploaded ({} {} {} {}), tables ({} {} {} {})", row, rows, a_out.ContentEpoch(), u[0], u[1], u[2], u[3],
						t[0], t[1], t[2], t[3]);
				return false;
			}
			return true;
		}
	}

	void CheckExtras(const ExtrasSent& a_sent)
	{
		// The same delta, written over a mirror of the predecessor. One that missed a change differs. The predecessor's mirror
		// stays, since a failed build is made again from it.
		auto& kept = DrawsState::Get().kept;
		auto& mirrors = kept.extrasMirrors;
		std::vector<float> mirror;
		if (const auto it = mirrors.find(a_sent.previous); a_sent.previous && it != mirrors.end())
			mirror = it->second;
		mirror.resize(std::max(mirror.size(), std::size_t(a_sent.rows.Rows()) * 4), 0.0f);
		a_sent.rows.Emit(a_sent.from, [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { std::memcpy(mirror.data() + a_offset / sizeof(float), a_data, a_bytes); });
		std::string first;
		const bool same = CompareExtras(mirror, a_sent.rows, a_sent.tables, kept.extras.mismatches ? nullptr : &first);
		kept.extras.Check(same, [&] { return fmt::format("extras version {}: {}", a_sent.version, first); });
		kept.extras.Report("kept extras rows");
		std::erase_if(mirrors, [&](const auto& a_entry) { return a_entry.first != a_sent.previous; });
		mirrors[a_sent.version] = std::move(mirror);
	}

	void CheckObjectRecords(const StoreUpdated<Draws::ObjectRecordStore>& a_updated)
	{
		if (!ParityDue(a_updated.frame))
			return;
		const auto& a_tables = a_updated.tables;
		auto& parity = DrawsState::Get().kept.objects;
		BindlessObject fresh;
		const auto& records = a_updated.store.records.Get();
		const std::size_t count = a_tables.objects.size();
		for (std::size_t r = 0; r < count; ++r) {
			BuildObjectRecord(a_tables, static_cast<std::uint32_t>(r), fresh);
			parity.Check(std::memcmp(&fresh, &records[r], sizeof(fresh)) == 0, [&] {
				const auto* geometry = r < a_tables.objectGeometry.size() ? a_tables.objectGeometry[r] : nullptr;
				return fmt::format("record {} '{}'", r, GeometryName(geometry));
			});
		}
		parity.Report("kept object records");
	}

	void CheckGeometryDraws(const StoreUpdated<Draws::GeometryStore>& a_updated)
	{
		if (!ParityDue(a_updated.frame))
			return;
		const auto& a_tables = a_updated.tables;
		const std::size_t count = a_tables.geometries.size();
		const auto& packed = a_updated.store.packed.Get();
		std::size_t differs = count;
		for (std::size_t g = 0; g < count && differs == count; ++g) {
			const GeometryDraw fresh = PackGeometryDraw(a_tables, static_cast<std::uint32_t>(g), count);
			if (std::memcmp(&fresh, &packed[g], sizeof(fresh)) != 0)
				differs = g;
		}
		auto& parity = DrawsState::Get().kept.geometry;
		parity.Check(differs == count, [&] { return fmt::format("slot {}", differs); });
		parity.Report("kept geometry table");
	}

	void CheckDrawBound(const StoreUpdated<Draws::DrawBoundStore>& a_updated)
	{
		if (!ParityDue(a_updated.frame))
			return;
		const auto& s = a_updated.store;
		Draws::DrawBoundStore fresh;
		UpdateDrawBound(fresh, a_updated.tables, 0);
		const auto differs = [](std::size_t a_count, auto&& a_same) {
			std::size_t i = 0;
			while (i < a_count && a_same(i))
				++i;
			return i;
		};
		const std::size_t pipelines = std::max(s.perPipeline.size(), fresh.perPipeline.size());
		const std::size_t pipeline = differs(pipelines, [&](std::size_t p) { return s.PipelineDraws(p) == fresh.PipelineDraws(p); });
		const std::size_t mode = differs(kShadowModeCount, [&](std::size_t m) { return s.modeKeyDraws[m] == fresh.modeKeyDraws[m]; });
		auto& parity = DrawsState::Get().kept.drawBound;
		parity.Check(s.draws == fresh.draws && s.casterRows == fresh.casterRows && pipeline == pipelines && mode == kShadowModeCount, [&] {
			return pipeline < pipelines    ? fmt::format("pipeline slot {}: {} kept, {} fresh", pipeline, s.PipelineDraws(pipeline), fresh.PipelineDraws(pipeline)) :
			       mode < kShadowModeCount ? fmt::format("shadow mode {}: {} keys kept, {} fresh", mode, s.modeKeyDraws[mode].size(), fresh.modeKeyDraws[mode].size()) :
			                                 fmt::format("{} draws and {} caster rows kept, {} and {} fresh", s.draws, s.casterRows, fresh.draws, fresh.casterRows);
		});
		parity.Report("kept draw bound");
	}

	void CheckShadingSampled(const SceneTables& a_tables)
	{
		// A shading row is sampled once, when named. A row still zero at two checks of one object was never sampled and
		// draws with alpha 0. Frames whose rows are not done are skipped.
		const auto* shading = FrameValues::Get().ShadingIfDone();
		if (!shading)
			return;
		auto& parity = DrawsState::Get().shading;
		auto& before = DrawsState::Get().shadingUnsampledBefore;
		const std::size_t count = std::min({ a_tables.objects.size(), a_tables.residentSlot.size(), a_tables.objectIdentity.size() });
		before.resize(count, 0);
		for (std::uint32_t slot = 0; slot < count; ++slot) {
			const auto& object = a_tables.objects[slot];
			bool resident = a_tables.residentSlot[slot] && !(object.flags & (kObjectNoBindings | kObjectFree));
			// Water and particles have no shading of their own, so their sampled rows stay zero.
			if (resident && object.pipelineIndex < a_tables.pipelines.size()) {
				const auto family = KeyFamily(a_tables.pipelines[object.pipelineIndex].rasterFlags);
				resident = family != Api::ProgramFamily::Water && family != Api::ProgramFamily::ParticleShader;
			}
			const bool unsampled = resident && (slot >= shading->size() || (*shading)[slot].written == 0);
			if (resident)
				parity.Check(!unsampled || before[slot] != a_tables.objectIdentity[slot], [&] {
					const auto* geometry = slot < a_tables.objectGeometry.size() ? a_tables.objectGeometry[slot] : nullptr;
					return fmt::format("slot {} '{}' (flags {:08X})", slot, GeometryName(geometry), a_tables.objects[slot].flags);
				});
			before[slot] = unsampled ? a_tables.objectIdentity[slot] : 0;
		}
		parity.Report("sampled shading rows", "UNSAMPLED");
	}
}
