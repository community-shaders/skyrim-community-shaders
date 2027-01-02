#pragma once

#include "Utils/FileLane.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

// Advanced Skin's file work, off the game and render threads.
namespace SkinFiles
{
	/** @brief Any thread. */
	Util::FileLane& Lane();

	/** @brief Any thread. Counts the caches' finished loads, so who waits for one knows when to ask again. */
	std::uint64_t FinishedLoads();
	void NoteFinishedLoad();

	/** @brief What a_read makes of each file. One thread side owns a cache. */
	template <class T>
	class Cache
	{
	public:
		using Pointer = std::shared_ptr<const T>;

		explicit Cache(T (*a_read)(const std::string&)) :
			read(a_read) {}

		/**
		 * @brief The newest finished read of a_key, null before the first. Asks for a read when there is none since the last Reload, and
		 * sets a_waiting while one is under way.
		 */
		Pointer Find(const std::string& a_key, bool& a_waiting)
		{
			auto& entry = entries[a_key];
			if (entry.reloads != reloads) {
				entry.reloads = reloads;
				entry.next.Start(Lane(), [read = read, key = a_key] { return read(key); });
				// A job of its own, since the count must rise after the read is marked done.
				Lane().Post(&NoteFinishedLoad);
			}
			entry.asked = true;
			Adopt(entry);
			a_waiting |= entry.next.Pending();
			return entry.shown;
		}

		/** @brief Every file is read again when it is next asked for. The old result stays until the new one is there. */
		void Reload() { ++reloads; }

		/** @brief Drops the results nobody holds and nobody asked for since the last Prune. One still being read stays. */
		void Prune()
		{
			std::erase_if(entries, [](auto& a_item) {
				auto& entry = a_item.second;
				Adopt(entry);
				return !entry.next.Pending() && !std::exchange(entry.asked, false) && entry.shown.use_count() == 1;
			});
		}

	private:
		struct Entry
		{
			Util::FileRead<T> next;         // the newest read, until it is shown
			Pointer shown;                  // the newest finished read
			std::uint64_t reloads = ~0ull;  // the cache's when the newest read was asked for
			bool asked = false;             // since the last Prune
		};

		static void Adopt(Entry& a_entry)
		{
			if (auto value = a_entry.next.Take())
				a_entry.shown = std::make_shared<const T>(std::move(*value));
		}

		T (*read)(const std::string&);
		std::unordered_map<std::string, Entry> entries;
		std::uint64_t reloads = 0;
	};
}
