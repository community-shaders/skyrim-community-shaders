#pragma once

#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Gpu/SceneWrites.h"
#include "Simulation/Publication.h"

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
 * The object records on their way from the write hooks to the step's table. No engine types: a geometry is a key.
 *
 * Most writers find what the one before found, and such a record isn't sent. Reads have an order (ReadOrders), and the table keeps the
 * highest, so the last record sent has the newest value. That holds only if it reaches every reader the left-out one would have reached:
 * - Takes between seals get only the main thread's records, so one of the main thread's never stands on another's.
 * - A geometry that left the index loses its records. If it comes back, its serial is another one.
 * - A read is noted only once its record is in the list, so whoever finds it there is in time for the same seal.
 */
namespace SceneRenderer::WriterPublish
{
	struct ObjectRecord
	{
		float transform[28]{};
		std::uint64_t seq = 0;      // the publish, across all objects: whether it is older than a removal
		std::uint32_t order = 0;    // the read, of this geometry: the highest is the newest
		PlacementRows::Turn turn;   // under billboards. transform then holds the unturned values
		bool drawnIsWorld = false;  // LOD: the draw's previous world is the current one
		// Main for a main-thread write in a pass that runs no lane step, else Lane (projectiles and the sync point included).
		Simulation::Publication::Clock clock = Simulation::Publication::Clock::Lane;
	};

	struct ObjectTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Objects;
		using Records = ankerl::unordered_dense::map<const RE::BSGeometry*, ObjectRecord>;
		using Removed = ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint64_t>;
		std::shared_ptr<const Records> sealed;   // as of the last seal
		std::shared_ptr<const Records> main;     // the main thread's since then (projectiles)
		std::shared_ptr<const Removed> removed;  // no longer drawn since the last seal, with the publish order then
		std::uint64_t version = 0;
		std::uint64_t after = 0;                                            // the version this one was made from
		std::shared_ptr<const std::vector<const RE::BSGeometry*>> changed;  // since `after`

		const ObjectRecord* Find(const RE::BSGeometry* a_geometry) const
		{
			const ObjectRecord* best = nullptr;
			for (const auto* map : { sealed.get(), main.get() })
				if (map)
					if (const auto it = map->find(a_geometry); it != map->end() && (!best || best->order < it->second.order))
						best = &it->second;
			// Its older records may name another object at a reused address.
			if (best && removed && !removed->empty())
				if (const auto it = removed->find(a_geometry); it != removed->end() && best->seq <= it->second)
					return nullptr;
			return best;
		}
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
		struct Sent
		{
			const RE::BSGeometry* geometry = nullptr;
			ObjectRecord record;
			std::uint64_t hash = 0;
		};

		struct Counts
		{
			std::atomic<std::uint64_t> sent{ 0 }, leftOut{ 0 };
		};

		// ---- Any thread ----

		/** @brief With the index held, before any read: a geometry that leaves the index later gets a number no lower, one that came back before a lower one. */
		std::uint64_t NextPublish() { return published.fetch_add(1, std::memory_order_acq_rel) + 1; }
		/** @brief With the index held for a change: what a removal is as old as. */
		std::uint64_t LastPublish() const { return published.load(std::memory_order_acquire); }

		/** @brief After the engine's write and before the read. */
		std::uint32_t NextRead(const RE::BSGeometry* a_geometry) { return orders.Next(a_geometry, 0); }

		/** @brief Puts a_record in a_sent unless the read before it found the same. a_serial: which stay in the index this is. */
		void Found(const RE::BSGeometry* a_geometry, const ObjectRecord& a_record, std::uint64_t a_serial, bool a_main, std::vector<Sent>& a_sent)
		{
			const auto hash = HashOf(a_record, a_serial, a_main);
			if (orders.Follows(a_geometry, 0, a_record.order, hash)) {
				orders.Note(a_geometry, 0, a_record.order, hash);
				counts.leftOut.fetch_add(1, std::memory_order_relaxed);
			} else
				a_sent.push_back({ a_geometry, a_record, hash });
		}

		/** @brief With the index still held, so the seal that applies a geometry's removal has every record from before it. */
		void Send(const std::vector<Sent>& a_sent, bool a_main)
		{
			if (a_sent.empty())
				return;
			{
				const std::scoped_lock guard(lock);
				auto& to = a_main ? pending.main : pending.lane;
				std::ranges::copy_if(a_sent, std::back_inserter(to), [&](const Sent& a_record) { return a_record.record.seq > clearedAt; });
			}
			// Only now that the list has them: whoever finds the same from here on sends nothing.
			for (const auto& sent : a_sent)
				orders.Note(sent.geometry, 0, sent.record.order, sent.hash);
			counts.sent.fetch_add(a_sent.size(), std::memory_order_relaxed);
		}

		/** @brief The next seal drops its records up to a_seq, the newest publish when it left the index. */
		void Remove(const RE::BSGeometry* a_geometry, std::uint64_t a_seq)
		{
			const std::scoped_lock guard(lock);
			pending.removed.emplace_back(a_geometry, a_seq);
		}

		/** @brief Drops every record. One up to a_seq that is sent later is too late. */
		void Clear(std::uint64_t a_seq)
		{
			const std::scoped_lock guard(lock);
			pending = {};
			pending.cleared = true;
			clearedAt = a_seq;
		}

		// ---- Main thread ----

		const std::shared_ptr<const ObjectTable>& Table() const { return table; }

		/** @brief The family's take. Between seals it copies only the main thread's records and the removals. A seal folds everything into the sealed map. */
		std::shared_ptr<const ObjectTable> Take(bool a_seal)
		{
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
				for (const auto& [geometry, record] : *old->main)
					if (auto& slot = (*sealed)[geometry]; slot.order < record.order)
						slot = record;
				main = std::make_shared<ObjectTable::Records>();
			} else
				main = std::make_shared<ObjectTable::Records>(*old->main);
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
				                  PlacementRows::SameTurn(slot.turn, record.turn) && slot.drawnIsWorld == record.drawnIsWorld;
				slot = record;
				if (!same)
					changed->push_back(geometry);
			}
			if (a_seal) {
				// A geometry FrameValues no longer draws leaves the map, unless a record published after its removal names it again.
				for (const auto& [geometry, seq] : *gone)
					if (const auto it = sealed->find(geometry); it != sealed->end() && it->second.seq <= seq)
						sealed->erase(it);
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
				std::uint8_t drawnIsWorld, clock, main, unused[5];
			} all{};
			static_assert(sizeof(all) == 128);  // no padding: its bytes are hashed
			std::memcpy(all.transform, a_record.transform, sizeof(all.transform));
			all.serial = a_serial;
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
		std::uint64_t clearedAt = 0;  // the newest publish at the last Clear
		std::atomic<std::uint64_t> published{ 0 };
		// Far more slots than there are movers: one that another geometry shares sends every record.
		ScenePublish::ReadOrders<1u << 16, 1> orders;

		// The table the last take made, and the version counter. Main thread.
		std::shared_ptr<const ObjectTable> table;
		std::uint64_t version = 0;
	};
}
