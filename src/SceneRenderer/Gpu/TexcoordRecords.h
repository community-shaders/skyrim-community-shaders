#pragma once

// The two TexcoordOffset buffers of each material DCLF holds, as their writers published them. No engine types: the CPU tests compile it.

#include "SceneRenderer/EngineAccess/Capture/PushStack.h"

#include <ankerl/unordered_dense.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>

namespace SceneRenderer
{
	/**
	 * @brief The engine's texture coordinate controllers write into buffer (index ^ flip mode), which readers read after the next flip. A record
	 * keeps both buffers and the flip count it was published under. A reader that captured the index at a flip count takes the newest
	 * record at or before it, so it is right even while the next step's controllers write. Two records are kept for a reader one flip behind.
	 *
	 * A history lives while DCLF holds a reference on the material, so its address names no other one.
	 *
	 * A follower keeps the values it read. It reads a material again only after a write, and until the material is at rest.
	 */
	class TexcoordRecords
	{
	public:
		using Value = std::array<float, 4>;  // offset x, y, scale x, y

		struct Record
		{
			std::uint64_t flips = 0;  // 0 for no record
			std::array<Value, 2> values{};

			bool AtRest() const { return std::memcmp(&values[0], &values[1], sizeof(Value)) == 0; }
		};

		enum class Read : std::uint8_t
		{
			NotHeld,
			Moving,  // the next flip can name another value
			AtRest   // the same value until the next write
		};

		/** @brief Who keeps values. Each is one thread at a time, and hears of every write itself. */
		enum class Follower : std::uint8_t
		{
			MainRows,
			ShadowRows,
			kCount
		};

		/** @brief a_read gives the material's Record. It runs under the history's lock, so a later read never ends up under an earlier one. */
		template <class ReadFn>
		void Hold(const void* a_material, ReadFn&& a_read)
		{
			auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			auto& history = shard.materials[a_material];
			if (++history.references == 1) {
				history.newest = a_read();
				NoteWritten(history, a_material);
			}
		}

		/** @brief Without a history nobody reads the material, and Hold reads what this write left. */
		template <class ReadFn>
		void Publish(const void* a_material, ReadFn&& a_read)
		{
			auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			const auto it = shard.materials.find(a_material);
			if (it == shard.materials.end())
				return;
			auto& history = it->second;
			const Record record = a_read();
			auto& newest = history.newest;
			const bool same = std::memcmp(newest.values.data(), record.values.data(), sizeof(record.values)) == 0;
			if (same && (newest.flips == record.flips || record.AtRest()))
				return;
			// Another component's controller in the same step only completes the newest record.
			if (newest.flips != record.flips)
				history.older = newest;
			newest = record;
			NoteWritten(history, a_material);
		}

		void Release(const void* a_material)
		{
			auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			if (const auto it = shard.materials.find(a_material); it != shard.materials.end() && --it->second.references == 0) {
				// A follower that keeps the material finds no history then.
				NoteWritten(it->second, a_material);
				shard.materials.erase(it);
			}
		}

		/** @brief Buffer a_buffer for a reader that captured it at a_flips. False without a history. */
		bool At(const void* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, Value& a_out) const
		{
			const auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			return At(shard, a_material, a_buffer, a_flips, a_out);
		}

		enum class Tried : std::uint8_t
		{
			Read,
			Busy,  // a writer holds the record now
			NotHeld
		};
		/** @brief At for the render thread, which never waits for a writer. a_out is written only for Read. */
		Tried TryAt(const void* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, Value& a_out) const
		{
			const auto& shard = ShardOf(a_material);
			std::unique_lock guard(shard.lock, std::try_to_lock);
			if (!guard)
				return Tried::Busy;
			return At(shard, a_material, a_buffer, a_flips, a_out) ? Tried::Read : Tried::NotHeld;
		}

		/** @brief Lets a follower ask for news without a read. A write counted here is found by a later TakeWritten and Follow. */
		std::uint64_t Writes() const { return writes.load(std::memory_order_acquire); }

		/** @brief Visits the histories started, written or ended since a_follower last read them, some twice. */
		template <class Visit>
		void TakeWritten(Follower a_follower, Visit&& a_visit)
		{
			written[std::to_underlying(a_follower)].Drain([&](const void*&& a_material) { a_visit(a_material); });
		}

		/** @brief A follower's At. After Moving it must read the material again at its next step, since no write names it before that. */
		Read Follow(Follower a_follower, const void* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, Value& a_out)
		{
			auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			if (!At(shard, a_material, a_buffer, a_flips, a_out))
				return Read::NotHeld;
			auto& history = shard.materials.find(a_material)->second;
			const bool moving = history.newest.flips > a_flips || !history.newest.AtRest();
			history.noted[std::to_underlying(a_follower)] = moving;
			return moving ? Read::Moving : Read::AtRest;
		}

		/** @brief a_follower no longer reads the material, so its next write names it again. */
		void Forget(Follower a_follower, const void* a_material)
		{
			auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			if (const auto it = shard.materials.find(a_material); it != shard.materials.end())
				it->second.noted[std::to_underlying(a_follower)] = false;
		}

		/** @brief For a check of what a_follower kept. False without a history, or when it will read the material again anyway. */
		bool AtForCheck(Follower a_follower, const void* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, Value& a_out) const
		{
			const auto& shard = ShardOf(a_material);
			std::scoped_lock guard(shard.lock);
			const auto it = shard.materials.find(a_material);
			return it != shard.materials.end() && !it->second.noted[std::to_underlying(a_follower)] && At(shard, a_material, a_buffer, a_flips, a_out);
		}

		std::uint64_t TooNew() const { return tooNew.load(std::memory_order_relaxed); }
		std::uint64_t Missing() const { return missing.load(std::memory_order_relaxed); }

	private:
		static constexpr std::size_t kFollowers = static_cast<std::size_t>(Follower::kCount);
		struct History
		{
			Record newest, older;
			std::uint32_t references = 0;
			std::array<bool, kFollowers> noted{};  // in written, or read at the follower's next step
		};
		struct Shard
		{
			mutable std::mutex lock;
			ankerl::unordered_dense::map<const void*, History> materials;
		};
		static constexpr std::size_t kShards = 64;

		static std::size_t ShardIndex(const void* a_material) { return (reinterpret_cast<std::uintptr_t>(a_material) >> 6) % kShards; }
		Shard& ShardOf(const void* a_material) { return shards[ShardIndex(a_material)]; }
		const Shard& ShardOf(const void* a_material) const { return shards[ShardIndex(a_material)]; }

		/** @brief Under the shard's lock, after the write, so whoever takes the note finds the record. */
		void NoteWritten(History& a_history, const void* a_material)
		{
			for (std::size_t f = 0; f < kFollowers; ++f)
				if (!std::exchange(a_history.noted[f], true))
					written[f].Push(a_material);
			writes.fetch_add(1, std::memory_order_release);
		}

		/** @brief Under the shard's lock. */
		bool At(const Shard& a_shard, const void* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, Value& a_out) const
		{
			const auto it = a_shard.materials.find(a_material);
			if (it == a_shard.materials.end()) {
				missing.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			const auto& history = it->second;
			const Record* record = &history.newest;
			if (history.newest.flips > a_flips) {
				if (history.older.flips)
					record = &history.older;
				if (record->flips > a_flips)
					tooNew.fetch_add(1, std::memory_order_relaxed);
			}
			a_out = record->values[a_buffer & 1];
			return true;
		}

		std::array<Shard, kShards> shards;
		std::array<PushStack<const void*>, kFollowers> written;
		std::atomic<std::uint64_t> writes{ 0 };
		// Reads behind both records, and of materials with no history.
		mutable std::atomic<std::uint64_t> tooNew{ 0 }, missing{ 0 };
	};
}
