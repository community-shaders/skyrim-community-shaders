#pragma once

// The properties whose materials a plugin goes on storing into (Api/MaterialWrites.h, BeginRepeatedWriter).

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer::MaterialWrites
{
	/** @brief A material's and its property's hashes at the last comparison. */
	struct ValuesSeen
	{
		std::uint64_t material = 0;
		std::uint64_t property = 0;
		bool operator==(const ValuesSeen&) const = default;
	};

	/** @brief One thread. */
	template <class Held>
	class FollowedWrites
	{
	public:
		/** @brief The writer gave a_property a material, and the scene work was sent a_seen. */
		void Follow(Held a_property, const ValuesSeen& a_seen)
		{
			const auto it = std::ranges::find(entries, a_property, &Entry::property);
			if (it != entries.end())
				it->seen = a_seen;
			else
				entries.push_back({ std::move(a_property), a_seen });
		}

		/**
		 * @brief After the writer ran: a property that only this list still holds (a_unused) goes to a_drop, and one whose a_read differs from
		 * what was last seen goes to a_moved(property, before, now).
		 */
		template <class Unused, class Read, class Moved, class Drop>
		void Compare(Unused&& a_unused, Read&& a_read, Moved&& a_moved, Drop&& a_drop)
		{
			DropUnused(a_unused, a_drop);
			for (auto& entry : entries) {
				const ValuesSeen now = a_read(entry.property);
				if (now != entry.seen) {
					a_moved(entry.property, entry.seen, now);
					entry.seen = now;
				}
			}
		}

		template <class Unused, class Drop>
		void DropUnused(Unused&& a_unused, Drop&& a_drop)
		{
			std::erase_if(entries, [&](Entry& a_entry) {
				if (!a_unused(a_entry.property))
					return false;
				a_drop(std::move(a_entry.property));
				return true;
			});
		}

		std::size_t Size() const { return entries.size(); }

	private:
		struct Entry
		{
			Held property;
			ValuesSeen seen;
		};
		std::vector<Entry> entries;
	};
}
