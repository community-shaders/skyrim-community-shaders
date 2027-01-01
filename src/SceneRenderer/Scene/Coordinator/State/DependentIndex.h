#pragma once

// The entries listed under a key, for an event on the key to find.

#include <cassert>

namespace SceneRenderer::Scene
{
	/**
	 * @brief A listing carries the epoch of the index it was made in, so Clear ends them all without resetting an entry. Keys are never
	 * dereferenced. The scene lane writes it, and the pool may read it meanwhile when nothing is listed.
	 */
	class DependentIndex
	{
	public:
		struct Listing
		{
			const void* key = nullptr;
			std::uint32_t epoch = 0;  // no index has this epoch
		};

		std::uint32_t Epoch() const { return epoch; }
		bool Current(const Listing& a_listing) const { return a_listing.epoch == epoch; }

		/** @brief Replaces the listing's key. A null key only takes it out. */
		void Set(Listing& a_listing, const void* a_key, RE::BSGeometry* a_geometry)
		{
			if (a_listing.key == a_key && Current(a_listing))
				return;
			if (a_listing.key && Current(a_listing))
				Remove(a_listing.key, a_geometry);
			if (a_key)
				Add(a_key, a_geometry);
			a_listing = { a_key, epoch };
		}

		/** @brief For an entry that keeps its key or keys itself. */
		void Add(const void* a_key, RE::BSGeometry* a_geometry)
		{
			auto& list = byKey[a_key];
			const bool added = positions.try_emplace(Position{ a_key, a_geometry }, static_cast<std::uint32_t>(list.size())).second;
			assert(added);
			if (added)
				list.push_back(a_geometry);
		}

		/** @brief Swaps the last entry in. */
		void Remove(const void* a_key, RE::BSGeometry* a_geometry)
		{
			const auto at = positions.find(Position{ a_key, a_geometry });
			const auto it = byKey.find(a_key);
			if (at == positions.end() || it == byKey.end())
				return;
			auto& list = it->second;
			const std::uint32_t index = at->second;
			positions.erase(at);
			assert(index < list.size() && list[index] == a_geometry);
			if (index + 1 != list.size()) {
				list[index] = list.back();
				positions.insert_or_assign(Position{ a_key, list[index] }, index);
			}
			list.pop_back();
			if (list.empty())
				byKey.erase(it);
		}

		void Clear()
		{
			byKey.clear();
			positions.clear();
			++epoch;
		}

		const std::vector<RE::BSGeometry*>* Find(const void* a_key) const
		{
			const auto it = byKey.find(a_key);
			return it != byKey.end() ? &it->second : nullptr;
		}
		const ankerl::unordered_dense::map<const void*, std::vector<RE::BSGeometry*>>& Lists() const { return byKey; }
		bool Contains(const void* a_key, const RE::BSGeometry* a_geometry) const { return positions.contains(Position{ a_key, a_geometry }); }
		template <class Visit>
		void ForEach(Visit&& a_visit) const
		{
			for (const auto& [position, index] : positions)
				a_visit(position.first, position.second);
		}

	private:
		using Position = std::pair<const void*, const RE::BSGeometry*>;
		ankerl::unordered_dense::map<const void*, std::vector<RE::BSGeometry*>> byKey;
		ankerl::unordered_dense::map<Position, std::uint32_t> positions;  // in its key's list
		std::uint32_t epoch = 1;
	};
}
