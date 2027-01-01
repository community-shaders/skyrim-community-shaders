#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer::Family
{
	/**
	 * @brief A draw family's program keys and programs, by what makes them, so that a draw skips describing its states and looking
	 * its program up. A frame uses a handful, so a search through all is enough. Render thread.
	 * @tparam Entry Has a member `inputs` with an equality.
	 * @tparam Capacity A full cache starts over, which costs its draws one lookup each.
	 */
	template <class Entry, std::size_t Capacity>
	class ProgramCache
	{
	public:
		/** @brief The entry of a_inputs, or null. Entries hold until a_epoch, the family's ProgramEpoch, moves. */
		const Entry* Find(std::uint64_t a_epoch, const decltype(Entry::inputs)& a_inputs)
		{
			if (std::exchange(epoch, a_epoch) != a_epoch)
				entries.clear();
			const auto found = std::ranges::find(entries, a_inputs, &Entry::inputs);
			return found != entries.end() ? &*found : nullptr;
		}

		/** @brief Keeps an entry that Find did not have. The reference holds until the next call. */
		const Entry& Add(Entry a_entry)
		{
			if (entries.size() >= Capacity)
				entries.clear();
			return entries.emplace_back(std::move(a_entry));
		}

	private:
		std::vector<Entry> entries;
		std::uint64_t epoch = 0;
	};
}
