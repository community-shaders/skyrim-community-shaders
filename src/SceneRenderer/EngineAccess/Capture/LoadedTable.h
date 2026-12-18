#pragma once

// The references' 3D that loader threads built and the main thread has not attached yet. No engine types: the CPU tests compile it.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace SceneRenderer
{
	/**
	 * @brief Entries by root, oldest first. An entry owns references on what it names, so a root in the table is never a reused address.
	 * Whoever takes an entry out owns it alone: an attach and an expiry at the same moment never both get it. Entries leave through
	 * the caller, because dropping one can run the engine's destructors.
	 */
	template <class Entry>
	class LoadedTable
	{
	public:
		using Owned = std::unique_ptr<Entry>;

		/** @brief a_expected entries are held without the map growing, which would keep an attach waiting. */
		explicit LoadedTable(std::size_t a_expected = 0) { entries.reserve(a_expected); }

		/** @brief Any thread. A finished entry. Returns the one it replaces, for a root built again. */
		[[nodiscard]] Owned Put(const void* a_root, Owned a_entry, std::uint64_t a_now, std::size_t a_bytes)
		{
			const std::scoped_lock guard(lock);
			Owned old = Remove(a_root);
			const auto order = next++;
			byAge.emplace(order, a_root);
			entries.emplace(a_root, Held{ std::move(a_entry), order, a_now, a_bytes });
			bytes += a_bytes;
			return old;
		}

		/** @brief Any thread. The root's entry, or null. a_waited takes the time spent on another thread's hold of the lock, 0 for none. */
		[[nodiscard]] Owned Take(const void* a_root, std::uint64_t* a_waited = nullptr)
		{
			std::unique_lock guard(lock, std::try_to_lock);
			if (!guard) {
				const auto start = std::chrono::steady_clock::now();
				guard.lock();
				if (a_waited)
					*a_waited = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
			}
			return Remove(a_root);
		}

		/** @brief Any thread. The entries put at or before a_before, then the oldest over either limit. */
		[[nodiscard]] std::vector<Owned> Expire(std::uint64_t a_before, std::size_t a_maxEntries, std::size_t a_maxBytes)
		{
			std::vector<Owned> out;
			const std::scoped_lock guard(lock);
			while (!byAge.empty()) {
				const void* root = byAge.begin()->second;
				if (entries.find(root)->second.put > a_before && entries.size() <= a_maxEntries && bytes <= a_maxBytes)
					break;
				out.push_back(Remove(root));
			}
			return out;
		}

		std::size_t Size() const
		{
			const std::scoped_lock guard(lock);
			return entries.size();
		}
		std::size_t Bytes() const
		{
			const std::scoped_lock guard(lock);
			return bytes;
		}

	private:
		struct Held
		{
			Owned entry;
			std::uint64_t order = 0, put = 0;
			std::size_t bytes = 0;
		};
		Owned Remove(const void* a_root)
		{
			const auto it = entries.find(a_root);
			if (it == entries.end())
				return nullptr;
			Owned entry = std::move(it->second.entry);
			byAge.erase(it->second.order);
			bytes -= it->second.bytes;
			entries.erase(it);
			return entry;
		}

		mutable std::mutex lock;
		std::unordered_map<const void*, Held> entries;
		std::map<std::uint64_t, const void*> byAge;
		std::uint64_t next = 0;
		std::size_t bytes = 0;
	};
}
