#pragma once

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer
{
	/**
	 * @brief Which geometries draw a mesh that another plugin released. A plugin that swaps a geometry's mesh stores the new one and
	 * then releases the old one, and no writer reports the store. So each geometry whose record still names a released mesh may have
	 * another one now. Meshes and geometries are keys, never read. One thread.
	 */
	class MeshHolders
	{
	public:
		/** @brief False until Start: a game without such a plugin keeps no list. */
		bool On() const { return on; }

		/** @brief Follows the geometries from now on. a_each calls its argument with every geometry known so far and its mesh. */
		template <class Each>
		void Start(Each&& a_each)
		{
			on = true;
			a_each([this](const void* a_geometry, const void* a_mesh) { Move(a_geometry, nullptr, a_mesh); });
		}

		/** @brief a_geometry's record names a_after now, not a_before. Null for none. */
		void Move(const void* a_geometry, const void* a_before, const void* a_after)
		{
			if (!on || a_before == a_after)
				return;
			if (const auto it = holders.find(a_before); a_before && it != holders.end()) {
				std::erase(it->second, a_geometry);
				if (it->second.empty())
					holders.erase(it);
			}
			if (!a_after)
				return;
			holders[a_after].push_back(a_geometry);
			// A capture that read the old mesh can arrive after the release.
			if (released.contains(a_after))
				named.push_back(a_geometry);
		}

		/** @brief A plugin released a_mesh, numbered a_sequence. */
		void Release(const void* a_mesh, std::uint64_t a_sequence)
		{
			auto& newest = released[a_mesh];
			newest = std::max(newest, a_sequence);
			if (const auto it = holders.find(a_mesh); it != holders.end())
				named.insert(named.end(), it->second.begin(), it->second.end());
		}

		/** @brief Everything numbered below a_settled has arrived, so no older capture names a mesh released before that. */
		void Settle(std::uint64_t a_settled)
		{
			if (!released.empty())
				std::erase_if(released, [a_settled](const auto& a_entry) { return a_entry.second < a_settled; });
		}

		/** @brief The geometries that named a released mesh since the last call, each once. Some may have left or been captured again since. */
		std::vector<const void*> Take()
		{
			std::ranges::sort(named);
			const auto repeated = std::ranges::unique(named);
			named.erase(repeated.begin(), repeated.end());
			return std::exchange(named, {});
		}

		std::size_t Meshes() const { return holders.size(); }
		std::size_t Released() const { return released.size(); }

	private:
		bool on = false;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> holders;  // by mesh
		ankerl::unordered_dense::map<const void*, std::uint64_t> released;            // the newest release of each mesh
		std::vector<const void*> named;
	};
}
