#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndexReport.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace DCLF::ScenePublish
{
	using KeySet = ankerl::unordered_dense::set<const void*>;

	/** @brief Which dirty keys a drain takes. */
	enum class Drain : std::uint8_t
	{
		Fade,     // a take's: the fade-dirty keys
		Changed,  // the composer's: every other record change
		All       // the seal's: both
	};

	/**
	* @brief The scene index's records of one kind (SceneIndex.h), by key, in shards. A record exists only while the family watches its
	* key (Watch), so the events of the rest of the scene cost a lookup. A write applies when its order is newer and marks the key dirty
	* for the next compose.
	*/
	template <class V>
	class Records
	{
	public:
		struct Record
		{
			V values;
			std::uint64_t seq = 0;    // the newest write's order (0: none yet)
			std::uint64_t kept = 0;   // the newest kept set that watched it
			bool world = false;       // seeded at an in-world attach and not detached since: kept from a prune
			std::uint32_t users = 0;  // in-world geometries that use it (a shared property or alpha): the world's while any does
		};

		/** @brief a_order numbers the writes. a_wake is called when a key goes on the changed list; null: no dirty keys are kept. */
		Records(std::atomic<std::uint64_t>& a_order, void (*a_wake)()) :
			order(a_order), wake(a_wake) {}

		/** @brief Makes the record exist. True when it is new. */
		bool Watch(const void* a_key, std::uint64_t a_kept)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			auto [it, added] = shard.map.try_emplace(a_key);
			it->second.kept = (std::max)(it->second.kept, a_kept);
			if (added)
				shard.departed.insert(a_key);
			return added;
		}

		/** @brief a_write(values) when the key is watched and a_seq newer than the record's. a_fade marks it fade-dirty. */
		template <class F>
		bool Write(const void* a_key, std::uint64_t a_seq, F&& a_write, bool a_fade = false)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end() || it->second.seq > a_seq)
				return false;
			it->second.seq = a_seq;
			if (!a_write(it->second.values))
				return true;
			Mark(shard, a_key, a_fade);
			return true;
		}

		/**
		* @brief a_write(values) when the key is watched and the world's, under the record's lock, with neither an order nor a compose
		* mark: for values no compose reads, which a_write reads live itself. Only the world's: a record kept past its object may name
		* an address the engine reuses for one it is still constructing.
		*/
		template <class F>
		bool TouchWorld(const void* a_key, F&& a_write)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end() || !it->second.world)
				return false;
			a_write(it->second.values);
			return true;
		}

		/**
		* @brief a_write(values) when the key is watched, under the record's lock and newest by definition: for a value a_write reads live
		* itself, so two publishers of one value write in the order they read it.
		*/
		template <class F>
		bool Refresh(const void* a_key, F&& a_write, bool a_fade = false)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end())
				return false;
			it->second.seq = order.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (a_write(it->second.values))
				Mark(shard, a_key, a_fade);
			return true;
		}

		/** @brief Marks a watched record seeded at an attach (true) or left with the world (false). */
		void SetWorld(const void* a_key, bool a_world)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_key); it != shard.map.end())
				MarkWorld(shard, it, a_world);
		}

		/** @brief One more in-world geometry uses a_key (watched): it is the world's. */
		void AddUser(const void* a_key)
		{
			if (!a_key)
				return;
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_key); it != shard.map.end()) {
				++it->second.users;
				MarkWorld(shard, it, true);
			}
		}

		/** @brief One in-world geometry less uses a_key. True when none does any more: it is no longer the world's. */
		bool RemoveUser(const void* a_key)
		{
			if (!a_key)
				return false;
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end())
				return false;
			if (it->second.users && --it->second.users)
				return false;
			MarkWorld(shard, it, false);
			return true;
		}

		/** @brief Drops a_key's record when no kept set watched it. True when it went. */
		bool DropUnkept(const void* a_key)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end() || it->second.kept)
				return false;
			Erase(shard, it);
			return true;
		}

		/**
		* @brief a_key's record leaves the world: no longer the world's, and dropped when no kept set watched it. True, with its values in
		* a_out, when it was the world's and written. Under one lock: an in-world detach leaves thousands of records at once.
		*/
		bool Leave(const void* a_key, V& a_out)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end())
				return false;
			const bool was = it->second.world && it->second.seq;
			if (was)
				a_out = it->second.values;
			MarkWorld(shard, it, false);
			if (!it->second.kept)
				Erase(shard, it);
			return was;
		}

		/** @brief Whether a_key's record is the world's (seeded at an in-world attach, not detached since). */
		bool IsWorld(const void* a_key)
		{
			auto& shard = ShardOf(a_key);
			const std::shared_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			return it != shard.map.end() && it->second.world;
		}

		bool Watched(const void* a_key)
		{
			auto& shard = ShardOf(a_key);
			const std::shared_lock lock(shard.lock);
			return shard.map.contains(a_key);
		}

		/** @brief The record's values. False when not watched or never written. */
		bool Get(const void* a_key, V& a_out)
		{
			auto& shard = ShardOf(a_key);
			const std::shared_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end() || !it->second.seq)
				return false;
			a_out = it->second.values;
			return true;
		}

		/** @brief Takes the dirty keys a_drain names. Only the shards marked since the last drain are locked. */
		void TakeDirty(std::vector<const void*>& a_out, Drain a_drain)
		{
			const std::uint32_t mask = (a_drain != Drain::Changed ? fadeMask.exchange(0, std::memory_order_acq_rel) : 0u) |
			                           (a_drain != Drain::Fade ? dirtyMask.exchange(0, std::memory_order_acq_rel) : 0u);
			for (std::uint32_t bits = mask; bits; bits &= bits - 1) {
				auto& shard = shards[std::countr_zero(bits)];
				const std::scoped_lock lock(shard.lock);
				if (a_drain != Drain::Changed) {
					a_out.insert(a_out.end(), shard.fadeDirty.begin(), shard.fadeDirty.end());
					shard.fadeDirty.clear();
				}
				if (a_drain != Drain::Fade) {
					a_out.insert(a_out.end(), shard.dirty.begin(), shard.dirty.end());
					shard.dirty.clear();
				}
			}
		}

		/** @brief The keys of the records that are not the world's, for a prune to look at. */
		void Departed(std::vector<const void*>& a_out)
		{
			for (auto& shard : shards) {
				const std::shared_lock lock(shard.lock);
				a_out.insert(a_out.end(), shard.departed.begin(), shard.departed.end());
			}
		}

		/** @brief Drops a_key's record when it is not the world's and no kept set from a_version on watched it. True when it went. */
		bool DropOlder(const void* a_key, std::uint64_t a_version)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.map.find(a_key);
			if (it == shard.map.end() || it->second.kept >= a_version || it->second.world)
				return false;
			Erase(shard, it);
			return true;
		}

		std::size_t Size()
		{
			std::size_t size = 0;
			for (auto& shard : shards) {
				const std::scoped_lock lock(shard.lock);
				size += shard.map.size();
			}
			return size;
		}

		/** @brief Every record, copied a shard at a time (the index checks'). */
		ankerl::unordered_dense::map<const void*, Record> Copy()
		{
			ankerl::unordered_dense::map<const void*, Record> out;
			for (auto& shard : shards) {
				const std::shared_lock lock(shard.lock);
				for (const auto& [key, record] : shard.map)
					out.emplace(key, record);
			}
			return out;
		}

		/** @brief Whether the departed keys are the records that are not the world's (the index checks'). */
		void CheckDeparted(IndexReport& a_report, const char* a_what)
		{
			for (auto& shard : shards) {
				const std::shared_lock lock(shard.lock);
				a_report.Departed(a_what, shard.map, shard.departed);
			}
		}

	private:
		struct Shard
		{
			std::shared_mutex lock;  // the seal's parallel compose reads shared
			ankerl::unordered_dense::map<const void*, Record> map;
			std::vector<const void*> dirty, fadeDirty;
			KeySet departed;  // the records that are not the world's: what a prune looks at
		};
		using Entry = typename ankerl::unordered_dense::map<const void*, Record>::iterator;
		/** @brief The shard's lock held, as for Erase. */
		static void MarkWorld(Shard& a_shard, Entry a_it, bool a_world)
		{
			if (a_it->second.world == a_world)
				return;
			a_it->second.world = a_world;
			if (a_world)
				a_shard.departed.erase(a_it->first);
			else
				a_shard.departed.insert(a_it->first);
		}
		static void Erase(Shard& a_shard, Entry a_it)
		{
			a_shard.departed.erase(a_it->first);
			a_shard.map.erase(a_it);
		}
		Shard& ShardOf(const void* a_key) { return shards[(reinterpret_cast<std::uintptr_t>(a_key) >> 5) % shards.size()]; }
		/** @brief a_key goes on its shard's dirty list (the shard's lock held) and the shard is marked; a changed key wakes the composer. */
		void Mark(Shard& a_shard, const void* a_key, bool a_fade)
		{
			if (!wake)
				return;
			(a_fade ? a_shard.fadeDirty : a_shard.dirty).push_back(a_key);
			const auto bit = 1u << static_cast<std::uint32_t>(&a_shard - shards.data());
			if (a_fade) {
				fadeMask.fetch_or(bit, std::memory_order_acq_rel);
				return;
			}
			dirtyMask.fetch_or(bit, std::memory_order_acq_rel);
			wake();
		}
		std::atomic<std::uint64_t>& order;
		void (*wake)() = nullptr;
		std::array<Shard, 32> shards;
		// Shards with fade-dirty or changed keys since the last drain. A bit is set after the key is listed, and a drain clears it before
		// it locks the shard, so a key listed after the drain's lock keeps its bit.
		std::atomic<std::uint32_t> fadeMask{ 0 }, dirtyMask{ 0 };
	};
}
