#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/PlacementRows/BillboardRow.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneWrites.h"
#include "Simulation/Publication.h"
#include "Simulation/PublicationTimes.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace RE
{
	class BSGeometry;
}

/**
* The object records on their way from the write hooks to the step's table. No engine types and no engine reads: a geometry is a key.
*
* Most writers find what the writer before them found: the same geometry is published several times a step, and one at rest every step. Such a
* record isn't sent. Every read of a geometry has an order (ReadOrders), and the table keeps the record with the highest. Going back from the
* newest read, each one left out found what the one before it found, so the last record that was sent has the newest value.
*
* That holds only if the record it stands on reaches every reader that the left-out one would have reached:
* - A step's seal takes everybody's records, the takes between seals only the main thread's. So one of the main thread's never stands on another's.
* - A geometry that left the index loses its records, so one that came back never stands on a record from before. Its serial is another one.
* - A read is known to others only once its record is in the list. So whoever finds it there is in time for the same seal.
*/
namespace DCLF::WriterPublish
{
	/** @brief One geometry's published values. */
	struct ObjectRecord
	{
		float transform[28]{};           // BindlessPlacement's world, previousWorld and bound
		std::uint64_t seq = 0;           // the publish it is of, across all objects: whether it is older than a removal
		std::uint32_t order = 0;         // the read it is of, of this geometry: the highest is the newest
		PlacementRows::Turn turn;        // under billboards, whose unturned values transform holds then
		bool moving = false;             // world differs from the previous world the draw uses
		bool drawnIsWorld = false;       // the draw's previous world is the current one (LOD)
		// The rate its values step at: Main for a main-thread write in a pass that runs no lane step, Lane otherwise (the lane's jobs,
		// and the main thread's own lane work: projectiles, the sync point).
		Simulation::Publication::Clock clock = Simulation::Publication::Clock::Lane;
	};

	/** @brief The object family's table in a Simulation::Publication::Step. */
	struct ObjectTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Objects;
		using Records = ankerl::unordered_dense::map<const RE::BSGeometry*, ObjectRecord>;
		using Removed = ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint64_t>;
		std::shared_ptr<const Records> sealed;   // as of the last seal
		std::shared_ptr<const Records> main;     // the main thread's records since the last seal (projectiles)
		std::shared_ptr<const Removed> removed;  // geometries FrameValues stopped drawing since the last seal, with the publish order at removal
		std::uint64_t version = 0;               // one more for every table made
		std::uint64_t after = 0;                 // the version this table was made from
		std::shared_ptr<const std::vector<const RE::BSGeometry*>> changed;  // geometries whose record is new since `after`

		/** @brief a_geometry's newest record, or null. */
		const ObjectRecord* Find(const RE::BSGeometry* a_geometry) const
		{
			const ObjectRecord* best = nullptr;
			for (const auto* map : { sealed.get(), main.get() })
				if (map)
					if (const auto it = map->find(a_geometry); it != map->end() && (!best || best->order < it->second.order))
						best = &it->second;
			// A geometry FrameValues stopped drawing since the last seal: its older records may name another object at a reused address.
			if (best && removed && !removed->empty())
				if (const auto it = removed->find(a_geometry); it != removed->end() && best->seq <= it->second)
					return nullptr;
			return best;
		}
		/** @brief Calls a_visit(geometry) for every geometry with a record. */
		template <class F>
		void ForEach(F&& a_visit) const
		{
			for (const auto* map : { sealed.get(), main.get() })
				if (map)
					for (const auto& [geometry, record] : *map)
						a_visit(geometry);
		}
	};

	class ObjectRecords
	{
	public:
		/** @brief What one hook found and has to send. */
		struct Sent
		{
			const RE::BSGeometry* geometry = nullptr;
			ObjectRecord record;
			std::uint64_t hash = 0;
		};

		struct Counts
		{
			std::atomic<std::uint64_t> sent{ 0 }, leftOut{ 0 };
			std::atomic<std::uint64_t> takes{ 0 }, merged{ 0 }, mergedSame{ 0 }, copies{ 0 }, copiedRecords{ 0 }, removalsApplied{ 0 };
		};

		// ---- Any thread ----

		/**
		* @brief The number of a hook's publish. With the index held, after the look-up and before any read: a geometry that leaves the index later
		* gets a number that isn't lower, and one that came back before has a lower one.
		*/
		std::uint64_t NextPublish() { return published.fetch_add(1, std::memory_order_acq_rel) + 1; }
		/** @brief The newest publish. With the index held for a change: the one a removal is as old as. */
		std::uint64_t LastPublish() const { return published.load(std::memory_order_acquire); }

		/** @brief The order of a read of a_geometry that follows this call. After the engine's write. */
		std::uint32_t NextRead(const RE::BSGeometry* a_geometry) { return orders.Next(a_geometry, 0); }

		/**
		* @brief a_record is what the read numbered a_record.order found: into a_sent, unless the read before it found the same. a_serial: which stay of the
		* geometry in the index this is. a_main: on the main thread.
		*/
		void Found(const RE::BSGeometry* a_geometry, const ObjectRecord& a_record, std::uint64_t a_serial, bool a_main, std::vector<Sent>& a_sent)
		{
			const auto hash = HashOf(a_record, a_serial, a_main);
			if (orders.Follows(a_geometry, 0, a_record.order, hash)) {
				orders.Note(a_geometry, 0, a_record.order, hash);
				counts.leftOut.fetch_add(1, std::memory_order_relaxed);
			} else
				a_sent.push_back({ a_geometry, a_record, hash });
		}

		/** @brief Hands a hook's records over. */
		void Send(const std::vector<Sent>& a_sent, bool a_main)
		{
			if (a_sent.empty())
				return;
			namespace Times = Simulation::Publication::Times;
			{
				const auto guard = Times::Locked(Times::Lock::ObjectsPending, [&] { return std::unique_lock(lock); });
				auto& to = a_main ? pending.main : pending.lane;
				to.insert(to.end(), a_sent.begin(), a_sent.end());
			}
			// Not before the list has them: whoever finds the same from here on sends nothing.
			for (const auto& sent : a_sent)
				orders.Note(sent.geometry, 0, sent.record.order, sent.hash);
			counts.sent.fetch_add(a_sent.size(), std::memory_order_relaxed);
		}

		/** @brief a_geometry left the index when a_seq was the newest publish: the next seal drops its records up to that one. */
		void Remove(const RE::BSGeometry* a_geometry, std::uint64_t a_seq)
		{
			const std::scoped_lock guard(lock);
			pending.removed.emplace_back(a_geometry, a_seq);
		}

		void Clear()
		{
			const std::scoped_lock guard(lock);
			pending = {};
			pending.cleared = true;
		}

		// ---- Main thread ----

		const std::shared_ptr<const ObjectTable>& Table() const { return table; }

		/**
		* @brief The family's take (Simulation::Publication::Hooks). A take between seals copies only the main-thread map and the
		* removals; a seal folds the lane's records, the main map and the removals into the sealed map.
		*/
		std::shared_ptr<const ObjectTable> Take(bool a_seal)
		{
			namespace Times = Simulation::Publication::Times;
			Times::SealTime time(Times::SealPart::ObjectsTaken, a_seal);
			counts.takes.fetch_add(1, std::memory_order_relaxed);
			std::vector<Sent> merge;
			std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
			bool cleared = false;
			{
				const std::scoped_lock guard(lock);
				if (a_seal)
					merge.swap(pending.lane);
				removed.swap(pending.removed);
				merge.insert(merge.end(), pending.main.begin(), pending.main.end());
				pending.main.clear();
				cleared = std::exchange(pending.cleared, false);
			}
			if (!table || cleared) {
				auto empty = std::make_shared<ObjectTable>();
				empty->sealed = std::make_shared<const ObjectTable::Records>();
				empty->main = std::make_shared<const ObjectTable::Records>();
				empty->removed = std::make_shared<const ObjectTable::Removed>();
				empty->changed = std::make_shared<const std::vector<const RE::BSGeometry*>>();
				empty->after = table ? table->version : 0;
				empty->version = ++version;
				table = std::move(empty);
			}
			time.Enter(Times::SealPart::ObjectsCopied);
			const auto old = table;
			const bool fold = a_seal && (!old->main->empty() || !old->removed->empty());
			if (merge.empty() && removed.empty() && !fold)
				return table;
			auto changed = std::make_shared<std::vector<const RE::BSGeometry*>>();
			std::shared_ptr<ObjectTable::Records> sealed, main;
			auto gone = std::make_shared<ObjectTable::Removed>(*old->removed);
			if (a_seal) {
				// Lane records go straight into the sealed map; the main map and the removals since the last seal fold in.
				sealed = std::make_shared<ObjectTable::Records>(*old->sealed);
				counts.copies.fetch_add(1, std::memory_order_relaxed);
				counts.copiedRecords.fetch_add(sealed->size(), std::memory_order_relaxed);
				for (const auto& [geometry, record] : *old->main)
					if (auto& slot = (*sealed)[geometry]; slot.order < record.order)
						slot = record;
				main = std::make_shared<ObjectTable::Records>();
			} else
				main = std::make_shared<ObjectTable::Records>(*old->main);
			time.Enter(Times::SealPart::ObjectsMerged);
			for (const auto& [geometry, seq] : removed)
				if (auto& at = (*gone)[geometry]; at < seq)
					at = seq;
			auto& target = a_seal ? *sealed : *main;
			for (const auto& [geometry, record, hash] : merge) {
				auto& slot = target[geometry];
				if (slot.order > record.order)
					continue;
				// A record whose values the table has changes no row: its mover does not come due. No reader has those of a geometry that left.
				const auto left = gone->find(geometry);
				const bool same = slot.order && (left == gone->end() || slot.seq > left->second) && std::memcmp(slot.transform, record.transform, sizeof(record.transform)) == 0 &&
				                  PlacementRows::SameTurn(slot.turn, record.turn) && slot.moving == record.moving && slot.drawnIsWorld == record.drawnIsWorld;
				slot = record;
				counts.merged.fetch_add(1, std::memory_order_relaxed);
				if (same)
					counts.mergedSame.fetch_add(1, std::memory_order_relaxed);
				else
					changed->push_back(geometry);
			}
			time.Enter(Times::SealPart::ObjectsFinished);
			if (a_seal) {
				// A geometry FrameValues no longer draws leaves the map, unless a record published after its removal names it again.
				for (const auto& [geometry, seq] : *gone)
					if (const auto it = sealed->find(geometry); it != sealed->end() && it->second.seq <= seq) {
						sealed->erase(it);
						counts.removalsApplied.fetch_add(1, std::memory_order_relaxed);
					}
				gone->clear();
			}
			std::ranges::sort(*changed);
			changed->erase(std::ranges::unique(*changed).begin(), changed->end());
			auto made = std::make_shared<ObjectTable>();
			made->sealed = sealed ? std::shared_ptr<const ObjectTable::Records>(std::move(sealed)) : old->sealed;
			made->main = std::move(main);
			made->removed = std::move(gone);
			made->changed = std::move(changed);
			made->after = old->version;
			made->version = ++version;
			table = std::move(made);
			return table;
		}

		Counts counts;

	private:
		/** @brief All that a reader gets of a_record, and what decides whether the record reaches it. */
		static std::uint64_t HashOf(const ObjectRecord& a_record, std::uint64_t a_serial, bool a_main)
		{
			struct
			{
				float transform[28];
				std::uint64_t serial;
				std::uint8_t moving, drawnIsWorld, clock, main, unused[4];
			} all{};
			static_assert(sizeof(all) == 128);  // no padding: its bytes are hashed
			std::memcpy(all.transform, a_record.transform, sizeof(all.transform));
			all.serial = a_serial;
			all.moving = a_record.moving;
			all.drawnIsWorld = a_record.drawnIsWorld;
			all.clock = static_cast<std::uint8_t>(a_record.clock);
			all.main = a_main;
			const auto hash = [](const void* a_data, std::size_t a_bytes) { return ankerl::unordered_dense::hash<std::string_view>{}({ static_cast<const char*>(a_data), a_bytes }); };
			const auto of = hash(&all, sizeof(all));
			return a_record.turn ? of ^ std::rotl(hash(a_record.turn->data(), a_record.turn->size() * sizeof(PlacementRows::TurnRows::value_type)), 1) : of;
		}

		// Records published since the last take: the lane's (sealed at the sync point) and the main thread's (taken at every take).
		// Geometries FrameValues stopped drawing, with the publish order at their removal.
		struct Pending
		{
			std::vector<Sent> lane, main;
			std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
			bool cleared = false;
		};
		std::mutex lock;
		Pending pending;
		std::atomic<std::uint64_t> published{ 0 };
		// Far more slots than there are movers: one that another geometry shares sends every record.
		ScenePublish::ReadOrders<1u << 16, 1> orders;

		// The table the last take made, and the version counter. Main thread.
		std::shared_ptr<const ObjectTable> table;
		std::uint64_t version = 0;
	};
}
