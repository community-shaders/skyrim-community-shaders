// FrameValues: which drawn rows each upload changed (DrawnChanges.h).

#include "SceneRenderer/Gpu/FrameValuesImpl.h"

#include "Utils/Zones.h"

#include <algorithm>

namespace SceneRenderer
{
	bool DrawnChanges::Rows::Since(std::uint64_t a_first, std::uint64_t a_count, std::uint64_t a_upload) const
	{
		if (all > a_upload || a_first + a_count > held || a_first + a_count > changed.size())
			return true;
		std::uint32_t newest = 0;
		for (std::uint64_t i = a_first; i < a_first + a_count; ++i)
			newest = std::max(newest, changed[i]);
		return newest > a_upload;
	}

	void DrawnChanges::Rows::Mark(std::uint64_t a_first, std::uint64_t a_count, std::uint64_t a_upload)
	{
		const std::uint64_t end = std::min<std::uint64_t>(a_first + a_count, changed.size());
		for (std::uint64_t i = a_first; i < end; ++i)
			changed[i] = static_cast<std::uint32_t>(a_upload);
	}

	template <class Kept>
	void DrawnChanges::Rows::Follow(const Kept& a_rows, std::uint64_t a_upload)
	{
		changed.resize(a_rows.Size(), static_cast<std::uint32_t>(a_upload));
		// Without a journal to follow, any row may be another one than before.
		if (!journal)
			all = a_upload;
		else
			(void)a_rows.View().changes.ForEachRun(journal, a_rows.Size(), [&](std::uint64_t a_first, std::uint64_t a_count) { Mark(a_first, a_count, a_upload); });
		journal = a_rows.ContentEpoch();
	}

	const BindlessPlacement* DrawnChanges::Placement(std::uint32_t a_slot) const
	{
		return rows && a_slot < rows->size() ? &(*rows)[a_slot] : nullptr;
	}

	void FrameValues::Impl::FollowChanges(const Job& a_job)
	{
		if (!a_job.changesReady)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Changes");
		auto& c = drawnChanges;
		c.upload = a_job.seq;
		const auto units = [&](FrameValueBuffer a_buffer) { return a_job.targets[static_cast<std::size_t>(a_buffer)].units; };
		const bool late = a_job.latePlan != nullptr;
		c.placements.held = std::min(units(FrameValueBuffer::Placements), late ? units(FrameValueBuffer::PlacementsLate) : ~0ull);
		c.palettes.held = std::min(units(FrameValueBuffer::Palettes), late ? units(FrameValueBuffer::PalettesLate) : ~0ull);
		c.shading.held = units(FrameValueBuffer::Shading);
		c.placements.Follow(drawn.rows, a_job.seq);
		c.palettes.Follow(drawn.palettes, a_job.seq);
		c.shading.Follow(drawn.shading, a_job.seq);
		// The late poses replace these in this render only. The next upload marks them again.
		if (late) {
			for (const std::uint32_t slot : lateRows.placementSlots)
				c.placements.Mark(slot, 1, a_job.seq);
			for (const auto& [first, count] : lateRows.paletteRuns)
				c.palettes.Mark(first, count, a_job.seq);
		}
		c.rows = drawn.rows.Shared();
		a_job.changesReady->Open();
	}

	void FrameValues::Impl::LoseChanges(const Job& a_job)
	{
		if (!a_job.changesReady)
			return;
		// What this upload was to send reaches the GPU with a later one, so that one may change any row.
		auto& c = drawnChanges;
		c.placements.journal = c.palettes.journal = c.shading.journal = 0;
		if (a_job.changesReady->IsOpen())
			return;
		c.upload = a_job.seq;
		c.placements.all = c.palettes.all = c.shading.all = a_job.seq;
		c.rows = nullptr;
		a_job.changesReady->Open();
	}

	void FrameValues::AfterValues(std::function<void(const DrawnChanges&)> a_then)
	{
		auto& s = *impl;
		s.changesWanted = true;
		// The uploads follow the changes from the next one on. Until then any row may be a new one.
		static const DrawnChanges unknown;
		if (!s.kicked || !s.changesReady) {
			a_then(unknown);
			return;
		}
		s.changesReady->Then([&s, then = std::move(a_then)] { then(s.drawnChanges); });
	}
}
