#include "Utils/SwitchRegistry.h"

#include "Utils/SwitchTable.h"

#include <algorithm>
#include <mutex>
#include <set>
#include <string>

namespace SwitchRegistry
{
	namespace
	{
		static_assert([] {
			for (std::size_t i = 1; i < std::size(kSwitches); ++i)
				if (!(kSwitches[i - 1].name < kSwitches[i].name))
					return false;
			return true;
		}(),
			"kSwitches is in alphabetical order, each name once");
		static_assert(std::ranges::none_of(kSwitches, [](const Row& a_row) { return a_row.kind == Kind::Other; }), "every row of kSwitches names its kind");

		std::mutex readMutex;
		std::set<std::string, std::less<>> readNames;
	}

	const Row* Find(std::string_view a_name)
	{
		const auto* end = std::end(kSwitches);
		const auto* row = std::lower_bound(std::begin(kSwitches), end, a_name, [](const Row& a_row, std::string_view a_wanted) { return a_row.name < a_wanted; });
		return row != end && row->name == a_name ? row : nullptr;
	}

	bool Known(std::string_view a_name)
	{
		return Find(a_name) || std::ranges::any_of(kPrefixes, [&](std::string_view a_prefix) { return a_name.starts_with(a_prefix) && a_name.size() > a_prefix.size(); });
	}

	void NoteRead(std::string_view a_name)
	{
		{
			std::scoped_lock lock(readMutex);
			if (!readNames.emplace(a_name).second)
				return;
		}
		if (!Known(a_name))
			logger::warn("[Switches] {} was read but the switch table does not list it (src/Utils/SwitchTable.h)", a_name);
	}
}
