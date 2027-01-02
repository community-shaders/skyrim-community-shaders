#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "Snapshot/Holders.h"

#include <ORGModuleServices/Async/PinnedVersions.h>
#include <ORGModuleServices/Async/TripleSlots.h>
#include <ankerl/unordered_dense.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace DCLF::Features
{
	struct NoState
	{};

	/**
	 * @brief The state of the geometries a palette rows class draws, by address, copied where the engine writes it. The class's producer follows
	 * geometries and reads their newest copies. The engine's update writes them, on any thread. Neither side waits, and no engine reference is held.
	 * @tparam Slot one copy.
	 * @tparam WriterState what the writers keep between the copies of one geometry.
	 * @tparam ReaderState likewise the producer.
	 */
	template <class Slot, class WriterState, class ReaderState = NoState>
	class KeyedSnapshots
	{
	public:
		class Record
		{
		public:
			WriterState writer;
			ReaderState reader;
			std::uint64_t taken = 0;  // the producer's: the copies it took. 0: there is none yet

		private:
			friend KeyedSnapshots;
			std::array<Slot, 3> slots;
			org::async::TripleSlots handover;
			// Whoever raises it from 0 is the writer until it is 0 again, and also takes the copies asked for meanwhile. So none is lost and no
			// thread waits.
			std::atomic<std::uint32_t> captures{ 0 };
		};

		KeyedSnapshots() = default;
		KeyedSnapshots(const KeyedSnapshots&) = delete;
		KeyedSnapshots& operator=(const KeyedSnapshots&) = delete;

		/**
		 * @brief Any thread, after the engine wrote a_key's state. False when nobody follows a_key.
		 * @param a_fill (Slot&, WriterState&) -> std::optional<std::uint32_t>: copies the state and returns the copy's note for Take, or nothing
		 * when the last copy still stands.
		 */
		template <class Fill>
		bool Write(const void* a_key, Fill&& a_fill)
		{
			const auto version = table.Read();
			if (!version)
				return false;
			const auto found = version->find(a_key);
			if (found == version->end())
				return false;
			Record& record = *found->second;
			if (record.captures.fetch_add(1, std::memory_order_acq_rel))
				return true;
			for (std::uint32_t asked = 1, done = 0; asked; done = asked, asked = record.captures.fetch_sub(done, std::memory_order_acq_rel) - done)
				if (const std::optional<std::uint32_t> note = a_fill(record.slots[record.handover.WriteSlot()], record.writer))
					record.handover.Publish(*note);
			return true;
		}

		/** @brief Producer. The writers see it from the run's end. Null without a key. */
		Record* Follow(const void* a_key)
		{
			if (!a_key)
				return nullptr;
			auto& entry = records[a_key];
			if (!entry.record) {
				entry.record = std::make_unique<Record>();
				changed = true;
			}
			entry.listedRun = run + 1;
			return entry.record.get();
		}

		/** @brief Producer, one thread per record. The newest copy whose note a_fits accepts, else the one before, or null before the first. */
		template <class Fits>
		const Slot* Take(Record& a_record, Fits&& a_fits)
		{
			if (a_record.handover.TakeIf(a_fits) == org::async::TripleSlots::Taken::Newest)
				++a_record.taken;
			return a_record.taken ? &a_record.slots[a_record.handover.ReadSlot()] : nullptr;
		}
		const Slot* Take(Record& a_record)
		{
			return Take(a_record, [](std::uint32_t) { return true; });
		}

		/** @brief Producer, after its items. */
		void EndRun()
		{
			++run;
			Retiree gone;
			for (auto it = records.begin(); it != records.end();) {
				if (run - it->second.listedRun > kKeptRuns) {
					gone.records.push_back(std::move(it->second.record));
					it = records.erase(it);
					changed = true;
				} else {
					++it;
				}
			}
			if (std::exchange(changed, false)) {
				auto next = std::make_unique<Table>();
				next->reserve(records.size());
				for (const auto& [key, entry] : records)
					next->emplace(key, entry.record.get());
				const auto epoch = table.Publish(next.get());
				gone.table = std::exchange(current, std::move(next));
				retired.Add(epoch, std::move(gone));
			}
			retired.Collect([](Retiree&&) {});
			followed.store(static_cast<std::uint32_t>(records.size()), std::memory_order_relaxed);
			waiting.store(static_cast<std::uint32_t>(retired.Size()), std::memory_order_relaxed);
		}

		/** @brief At the last run's end. Any thread. */
		std::uint32_t Followed() const { return followed.load(std::memory_order_relaxed); }
		std::uint32_t Waiting() const { return waiting.load(std::memory_order_relaxed); }

	private:
		// A geometry that is not listed for this many runs is followed no longer. One that comes back sooner keeps its copy.
		static constexpr std::uint32_t kKeptRuns = 8;

		using Table = ankerl::unordered_dense::map<const void*, Record*>;
		struct Entry
		{
			std::unique_ptr<Record> record;
			std::uint32_t listedRun = 0;
		};
		/** @brief A replaced table, and the records that only it and those before it name. */
		struct Retiree
		{
			std::unique_ptr<const Table> table;
			std::vector<std::unique_ptr<Record>> records;
		};

		org::async::PinnedVersion<Table> table;
		// The producer's.
		std::unique_ptr<const Table> current;
		ankerl::unordered_dense::map<const void*, Entry> records;
		org::async::Retired<Retiree> retired;
		std::uint32_t run = 0;
		bool changed = false;
		std::atomic<std::uint32_t> followed{ 0 }, waiting{ 0 };
	};

	/** @brief A rows class's beginRun and endRun over its snapshots. An item's state is its record. */
	template <auto& kSnapshots>
	void BeginSnapshotRun(const Api::PaletteRowsRun& a_run)
	{
		for (auto& item : a_run.items)
			item.state = kSnapshots.Follow(item.geometry);
	}
	template <auto& kSnapshots>
	void EndSnapshotRun(const Api::PaletteRowsRun&)
	{
		kSnapshots.EndRun();
	}

	/** @brief Start-up. The names are literals. */
	template <auto& kSnapshots>
	bool RegisterSnapshotHolders(const char* a_records, const char* a_retired)
	{
		namespace Holders = Snapshot::Holders;
		Holders::Register({ .name = a_records,
			.bound = Holders::Bound::Process,
			.side = Holders::Side::Any,
			.count = [] { return Holders::Count{ .items = kSnapshots.Followed() }; },
			.limit = "the systems listed in the last 8 runs: an unlisted one is dropped after them; out of the world, at the next world's first runs",
			.varies = "the systems the last runs listed",
			.holds = "a followed particle system's record (keys and values, no references), as the last run left them" });
		Holders::Register({ .name = a_retired,
			.bound = Holders::Bound::Frame,
			.side = Holders::Side::Any,
			.count = [] { return Holders::Count{ .items = kSnapshots.Waiting() }; },
			.holds = "a replaced table, with the records dropped from it, that a writer may still read, as the last run left them" });
		return true;
	}
}
