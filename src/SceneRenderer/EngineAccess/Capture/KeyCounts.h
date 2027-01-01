#pragma once

// How often each key is listed, by any thread. No engine types: the CPU tests compile it.

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <ankerl/unordered_dense.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace SceneRenderer
{
	/**
	 * @brief A count for each key. Every change goes onto a list, newest first, which the owner folds into a table now and then (Fold). No
	 * locks: the table is a version that doesn't change, and it names the last change it has.
	 */
	template <class Points = org::async::NoPinStops>
	class KeyCounts
	{
	public:
		KeyCounts() { table.Publish(current); }
		KeyCounts(const KeyCounts&) = delete;
		KeyCounts& operator=(const KeyCounts&) = delete;

		/** @brief Any thread. Whether it is the first of a_key. */
		bool Add(const void* a_key) { return Change(a_key, 1) == 0; }
		/** @brief Any thread. Whether it was the last of a_key. Who takes one away added it before, so no other thread takes the same one. */
		bool Remove(const void* a_key) { return Has(a_key) && Change(a_key, -1) == 1; }
		/** @brief Any thread, for keys listed once or not at all. Whether it changed. Threads that set the same key at once don't add up. */
		bool Set(const void* a_key, bool a_listed)
		{
			const auto version = table.Read();
			std::unique_ptr<Entry> entry(new Entry{ a_key, a_listed ? 1 : -1, newest.load(std::memory_order_seq_cst) });
			do {
				Points::At();
				if ((Count(*version, entry->next, a_key) > 0) == a_listed)
					return false;
			} while (!newest.compare_exchange_weak(entry->next, entry.get(), std::memory_order_seq_cst, std::memory_order_seq_cst));
			(void)entry.release();
			return true;
		}
		/** @brief Any thread. */
		bool Has(const void* a_key) const
		{
			const auto version = table.Read();
			Points::At();
			// After the table: what it doesn't have is in the list from here.
			return Count(*version, newest.load(std::memory_order_seq_cst), a_key) > 0;
		}

		/** @brief The owner: what was changed goes into the table once it is more than a_most. */
		void Fold(std::size_t a_most)
		{
			retired.Collect([](Retiree&& a_one) { a_one.Free(); });
			const auto* from = newest.load(std::memory_order_acquire);
			std::size_t changes = 0;
			for (const auto* at = from; at != current->last; at = at->next)
				++changes;
			if (changes <= a_most)
				return;
			auto next = std::make_unique<Table>();
			next->counts = current->counts;
			for (const auto* at = from; at != current->last; at = at->next)
				if (const auto it = next->counts.try_emplace(at->key, 0).first; !(it->second += at->change))
					next->counts.erase(it);
			// It stays until the next one: a change pushed at its address would be taken for it.
			next->last = from;
			Points::At();
			const auto* before = current;
			current = next.release();
			retired.Add(table.Publish(current), { before, from->next });
		}

	private:
		struct Entry
		{
			const void* key;
			std::int32_t change;
			const Entry* next;
		};
		struct Table
		{
			ankerl::unordered_dense::map<const void*, std::int32_t> counts;
			const Entry* last = nullptr;  // the newest change that is in counts
		};
		/** @brief A table, and the changes from `from` on up to the last one it had. */
		struct Retiree
		{
			const Table* table;
			const Entry* from;
			void Free()
			{
				const auto* const last = table->last;
				for (const auto* at = from; at;) {
					const bool end = at == last;
					delete std::exchange(at, at->next);
					if (end)
						break;
				}
				delete table;
			}
		};

		static std::int32_t Count(const Table& a_table, const Entry* a_from, const void* a_key)
		{
			const auto it = a_table.counts.find(a_key);
			std::int32_t count = it != a_table.counts.end() ? it->second : 0;
			for (const auto* at = a_from; at != a_table.last; at = at->next)
				if (at->key == a_key)
					count += at->change;
			return count;
		}
		/** @brief a_key's count before this change. */
		std::int32_t Change(const void* a_key, std::int32_t a_change)
		{
			// The pin is there before the list is read, so no change it holds goes meanwhile.
			const auto version = table.Read();
			auto* entry = new Entry{ a_key, a_change, newest.load(std::memory_order_seq_cst) };
			while (!newest.compare_exchange_weak(entry->next, entry, std::memory_order_seq_cst, std::memory_order_seq_cst)) {}
			Points::At();
			return Count(*version, entry->next, a_key);
		}

		std::atomic<const Entry*> newest{ nullptr };
		const Table* current = new Table();  // the owner's
		org::async::PinnedVersion<Table, Points> table;
		org::async::Retired<Retiree, Points> retired;
	};
}
