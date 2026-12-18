// EntrySpaceTable's reset and snapshot publication. Coordinator thread.

#include "SceneRenderer/Scene/Coordinator/EntrySpaceTable.h"
#include "Utils/Zones.h"

#include "SceneRenderer/Runtime/SceneScheduler.h"

#include <algorithm>
#include <atomic>
#include <numeric>
#include <Tracy/Tracy.hpp>

namespace SceneRenderer::Scene
{
	namespace
	{
		// A reader behind these bounds is brought up index by index.
		constexpr std::size_t kMaxLogEntries = 1u << 16;
		constexpr std::size_t kMaxRuns = 64;

		/** @brief The table's arrays, or a published snapshot's with the same layout. */
		struct CandidateRows
		{
			const std::vector<const RE::NiAVObject*>& nodes;
			const std::vector<std::uint32_t>& version;
			const std::vector<std::vector<std::uint32_t>>& geometries;
			const std::vector<const RE::BSGeometry*>& geometryNodes;
			const std::vector<std::uint32_t>& geometryEntry;
			const std::vector<std::int32_t>& geometrySlot;
			const std::vector<std::uint8_t>& geometryVerdicts;
			const std::vector<std::shared_ptr<const EntryCutPlan>>& plans;
		};

		/**
		 * @brief Each index lets go first, since a geometry index can pass from one entry to another among them. A rewrite under the
		 * same root writes rows, not maps.
		 */
		void BringUp(EntrySpace& a_s, const CandidateRows& a_rows, const std::vector<std::uint32_t>& a_moved, std::uint64_t& a_kept)
		{
			auto& s = a_s;
			const std::uint32_t capacity = static_cast<std::uint32_t>(a_rows.nodes.size());
			const std::uint32_t geometryCapacity = static_cast<std::uint32_t>(a_rows.geometryNodes.size());
			const std::uint32_t span = std::max(capacity, s.Capacity());
			s.entryNodes.resize(span, nullptr);
			s.entryVersion.resize(span, 0);
			s.entryGeometries.resize(span);
			s.entryPlans.resize(span);
			s.geometryNodes.resize(std::max(geometryCapacity, s.GeometryCapacity()), nullptr);
			s.geometryEntry.resize(s.geometryNodes.size(), EntrySpace::kNone);
			s.geometrySlot.resize(s.geometryNodes.size(), -1);
			s.geometryVerdicts.resize(s.geometryNodes.size(), 0);
			for (const std::uint32_t e : a_moved) {
				const auto* root = e < capacity ? a_rows.nodes[e] : nullptr;
				const bool same = root && s.entryNodes[e] == root;
				if (!same)
					if (const auto* old = s.entryNodes[e])
						s.entries.erase(old);
				for (const std::uint32_t g : s.entryGeometries[e]) {
					if (g >= s.geometryNodes.size() || s.geometryEntry[g] != e)
						continue;
					if (g < geometryCapacity && a_rows.geometryEntry[g] == e && a_rows.geometryNodes[g] == s.geometryNodes[g])
						continue;  // stays: the same geometry, the same entry's
					if (const auto it = s.geometries.find(s.geometryNodes[g]); it != s.geometries.end() && it->second == g)
						s.geometries.erase(it);
					s.geometryNodes[g] = nullptr;
					s.geometryEntry[g] = EntrySpace::kNone;
				}
				if (same) {
					++a_kept;
					continue;
				}
				s.entryNodes[e] = nullptr;
			}
			for (const std::uint32_t e : a_moved) {
				s.entryVersion[e] = e < capacity ? a_rows.version[e] : 0u;
				const auto* root = e < capacity ? a_rows.nodes[e] : nullptr;
				s.entryPlans[e] = e < capacity ? a_rows.plans[e] : nullptr;
				if (!root) {
					s.entryGeometries[e].clear();
					continue;
				}
				if (s.entryNodes[e] != root) {
					s.entryNodes[e] = root;
					s.entries.insert_or_assign(root, e);
				}
				s.entryGeometries[e] = a_rows.geometries[e];
				for (const std::uint32_t g : a_rows.geometries[e]) {
					const bool listed = s.geometryNodes[g] == a_rows.geometryNodes[g] && s.geometryEntry[g] == e;
					s.geometryNodes[g] = a_rows.geometryNodes[g];
					s.geometryEntry[g] = e;
					s.geometrySlot[g] = a_rows.geometrySlot[g];
					s.geometryVerdicts[g] = a_rows.geometryVerdicts[g];
					if (!listed)
						s.geometries.insert_or_assign(a_rows.geometryNodes[g], g);
				}
			}
			s.entryNodes.resize(capacity);
			s.entryVersion.resize(capacity);
			s.entryGeometries.resize(capacity);
			s.entryPlans.resize(capacity);
			s.geometryNodes.resize(geometryCapacity);
			s.geometryEntry.resize(geometryCapacity);
			s.geometrySlot.resize(geometryCapacity);
			s.geometryVerdicts.resize(geometryCapacity);
		}

		/**
		 * @brief Runs on the preparation pool, and nothing else writes a_spare meanwhile. Free indices are included, since a version
		 * moves when its index is freed.
		 */
		void CatchUpSpare(EntrySpace& a_spare, const EntrySpace& a_source, Scene::EntrySpaceTable::PoolTraits::Spare& a_state)
		{
			DCLF_ZONE("CS.DCLF.Scene.EntryCandidates.Spare");
			const auto& s = a_spare;
			const std::uint32_t span = std::max(s.Capacity(), a_source.Capacity());
			auto differs = [&](std::uint32_t e) {
				return (e < s.Capacity() ? s.entryVersion[e] : 0u) != (e < a_source.Capacity() ? a_source.entryVersion[e] : 0u);
			};
			std::vector<std::uint32_t> moved;
			if (a_source.changes && a_source.changes->Reaches(a_state.log, a_state.generation)) {
				for (const auto& run : a_source.changes->runs)
					if (run->generation > a_state.generation)
						moved.insert(moved.end(), run->entries.begin(), run->entries.end());
				std::sort(moved.begin(), moved.end());
				moved.erase(std::unique(moved.begin(), moved.end()), moved.end());
				std::erase_if(moved, [&](std::uint32_t e) { return e >= span || !differs(e); });
			} else {
				for (std::uint32_t e = 0; e < span; ++e)
					if (differs(e))
						moved.push_back(e);
			}
			std::uint64_t kept = 0;
			BringUp(a_spare,
				CandidateRows{ a_source.entryNodes, a_source.entryVersion, a_source.entryGeometries, a_source.geometryNodes, a_source.geometryEntry, a_source.geometrySlot,
					a_source.geometryVerdicts, a_source.entryPlans },
				moved, kept);
			a_state.log = a_source.changes ? a_source.changes->log : 0;
			a_state.generation = a_source.generation;
			a_state.caughtUp = static_cast<std::uint32_t>(moved.size());
		}
	}

	void EntrySpaceTable::PoolTraits::CatchUp(EntrySpace& a_spare, const EntrySpace& a_source, Spare& a_state)
	{
		CatchUpSpare(a_spare, a_source, a_state);
	}

	std::uint64_t EntrySpaceTable::NextLogId()
	{
		static std::atomic<std::uint64_t> ids{ 0 };
		return ids.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	void EntrySpaceTable::Reset(std::uint32_t& a_versions)
	{
		released.clear();
		for (std::uint32_t e = 0; e < nodes.size(); ++e)
			version[e] = ++a_versions;
		index.clear();
		std::fill(nodes.begin(), nodes.end(), nullptr);
		for (auto& entry : geometries)
			entry.clear();
		for (auto& plan : plans)
			plan.reset();
		free.resize(nodes.size());
		std::iota(free.rbegin(), free.rend(), 0u);
		geometryIndex.clear();
		std::fill(geometryNodes.begin(), geometryNodes.end(), nullptr);
		std::fill(geometryEntry.begin(), geometryEntry.end(), EntrySpace::kNone);
		geometryFree.resize(geometryNodes.size());
		std::iota(geometryFree.rbegin(), geometryFree.rend(), 0u);
		// No reader chains across a reset.
		log.Invalidate();
		logId = NextLogId();
		changed = true;
	}

	std::shared_ptr<const EntrySpace> EntrySpaceTable::Publish(std::uint32_t& a_generation, std::uint64_t a_publication,
		const std::function<RE::NiPointer<RE::NiAVObject>(const RE::NiAVObject*)>& a_ownedRoot)
	{
		DCLF_ZONE("CS.DCLF.Scene.EntryCandidates.Snapshot");
		// The free pooled snapshot with the least of the log to read, else a new one.
		const auto taken = pool.Take([this](const Pool::Entry& a_entry) { return Reach(a_entry); });
		const std::size_t at = taken.index;
		poolGrowths += taken.grew;
		NoteFinished(taken.finished);
		auto& pooled = pool[at];
		spareEntries += std::exchange(pooled.spare->caughtUp, 0u);
		const std::shared_ptr<EntrySpace> snapshot = pooled.snapshot;
		auto& cursor = pooled.payload;
		auto& s = *snapshot;
		const std::uint32_t capacity = static_cast<std::uint32_t>(nodes.size());
		const std::uint32_t span = std::max(capacity, s.Capacity());
		// Every index when the cursor is not readable.
		std::vector<std::uint32_t> moved;
		auto differs = [&](std::uint32_t e) { return (e < s.Capacity() ? s.entryVersion[e] : 0u) != (e < capacity ? version[e] : 0u); };
		if (cursor.Continues(log, 0)) {
			marks.resize(std::max<std::size_t>(marks.size(), span), 0);
			const auto unread = cursor.Unread(log);
			for (const std::uint32_t e : unread)
				if (e < span && !std::exchange(marks[e], std::uint8_t{ 1 }) && differs(e))
					moved.push_back(e);
			for (const std::uint32_t e : unread)
				if (e < span)
					marks[e] = 0;
		} else {
			for (std::uint32_t e = 0; e < span; ++e)
				if (differs(e))
					moved.push_back(e);
			++wholeCatchUps;
		}
		entriesCaughtUp += moved.size();
		BringUp(s, CandidateRows{ nodes, version, geometries, geometryNodes, geometryEntry, geometrySlot, geometryVerdicts, plans }, moved, entriesKept);
		if (owned.size() < capacity)
			owned.resize(capacity);
		for (const std::uint32_t e : moved) {
			if (e >= owned.size())
				continue;
			const auto* root = e < capacity ? nodes[e] : nullptr;
			if (owned[e].get() == root)
				continue;
			if (owned[e])
				retiredRoots.emplace_back(std::move(owned[e]));
			owned[e] = root ? a_ownedRoot(root) : nullptr;
		}
		for (std::size_t e = capacity; e < owned.size(); ++e)
			if (owned[e])
				retiredRoots.emplace_back(std::move(owned[e]));
		owned.resize(capacity);
		s.generation = ++a_generation;
		s.publication = a_publication;
		cursor.Restart(0);
		cursor.Advance(log);

		// The first publication, or one after a Reset, starts the log at this generation.
		auto next = std::make_shared<EntrySpaceChanges>();
		next->log = logId;
		next->generation = s.generation;
		if (changes && changes->log == logId && log.Readable(published)) {
			auto run = std::make_shared<EntrySpaceChanges::Run>();
			run->generation = s.generation;
			marks.resize(std::max<std::size_t>(marks.size(), capacity), 0);
			for (const std::uint32_t e : log.From(published))
				if (e < capacity && !std::exchange(marks[e], std::uint8_t{ 1 }))
					run->entries.push_back(e);
			for (const std::uint32_t e : run->entries)
				marks[e] = 0;
			std::sort(run->entries.begin(), run->entries.end());
			next->floor = changes->floor;
			std::size_t total = run->entries.size(), from = 0;
			for (std::size_t k = changes->runs.size(); k-- > 0;) {
				if (changes->runs.size() - k >= kMaxRuns || total + changes->runs[k]->entries.size() > kMaxLogEntries) {
					from = k + 1;
					next->floor = changes->runs[k]->generation;
					break;
				}
				total += changes->runs[k]->entries.size();
			}
			next->runs.reserve(changes->runs.size() - from + 1);
			next->runs.insert(next->runs.end(), changes->runs.begin() + std::ptrdiff_t(from), changes->runs.end());
			next->runs.push_back(std::move(run));
		} else {
			next->floor = s.generation;
		}
		published = log.End();
		changes = next;
		s.changes = std::move(next);
		pooled.spare->log = logId;
		pooled.spare->generation = s.generation;
		// One behind the bound is brought up whole.
		std::uint64_t oldest = log.End();
		for (const auto& p : pool)
			if (p.payload.Continues(log, 0))
				oldest = std::min(oldest, p.payload.position);
		if (const auto drop = static_cast<std::size_t>(oldest - log.base)) {
			log.entries.erase(log.entries.begin(), log.entries.begin() + std::ptrdiff_t(drop));
			log.base = oldest;
		}
		log.Trim(kMaxLogEntries);
		last = snapshot;
		changed = false;
		++snapshots;
		DispatchSpare(at);
		TrimPool();
		return snapshot;
	}

	void EntrySpaceTable::TrimPool()
	{
		poolTrimmed += pool.Trim(kFreeSpares, [this](const Pool::Entry& a_entry) { return Reach(a_entry); });
	}

	void EntrySpaceTable::NoteFinished(Pool::Finished a_finished)
	{
		sparesRunByLane += a_finished == Pool::Finished::RunHere;
		sparesWaited += a_finished == Pool::Finished::Waited;
	}

	void EntrySpaceTable::DispatchSpare(std::size_t a_published)
	{
		// Caught up on the pool while the lane goes on, so the next publication reads one run on the lane.
		const auto spare = pool.DispatchSpare(
			a_published, last, true, [this](const Pool::Entry& a_entry) { return std::optional<std::uint64_t>(Reach(a_entry)); },
			[this](Pool::Entry& a_entry, PoolTraits::Spare& a_next) {
				// Parity keeps weak references by generation, so no reader's earlier generation may name it while the pool writes it.
				a_entry.snapshot->generation = 0;
				a_entry.payload.Restart(0);
				a_entry.payload.Advance(log);
				a_next.log = a_entry.spare->log;
				a_next.generation = a_entry.spare->generation;
			},
			[](std::function<void()> a_job) {
				return ::RenderGraph::Frame::SharedExecutor().Dispatch(SceneScheduler::Scope(), ::RenderGraph::Frame::Executor::Preparation,
					org::async::TaskDispatch::Cpu, "DCLF candidate spare", [job = std::move(a_job)](const auto&) { job(); });
			});
		poolGrowths += spare && spare->grew;
		++spareCatchUps;
	}
}
