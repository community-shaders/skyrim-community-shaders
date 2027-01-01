// The names of who keeps an old scene version: counts through copies and moves, versions left behind, and records in use.
#include "Check.h"
#include "Snapshot/VersionHolds.h"

#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace VH = Snapshot::VersionHolds;

namespace
{
	struct Version
	{
		VH::Record* holds = nullptr;
	};
	VH::Record* HoldsOf(const Version& a_version) { return a_version.holds; }

	std::shared_ptr<const Version> Make(VH::Table& a_table, std::uint64_t a_version)
	{
		return std::make_shared<const Version>(a_table.Begin(a_version));
	}

	void CountsFollowTheMember()
	{
		auto& table = *new VH::Table();
		const auto version = Make(table, 7);
		const auto& record = *version->holds;
		{
			VH::Held<Version, "first"> first = version;
			VH::Held<Version, "second"> second = first;
			auto copy = second;
			Check(VH::Describe(record) == "first x1, second x2", "each copy counts under its own site");
			first = nullptr;
			Check(VH::Describe(record) == "second x2", "an emptied member leaves");
			const auto moved = std::move(copy);
			Check(VH::Describe(record) == "second x2", "a move changes nothing");
			second = Make(table, 8);
			Check(record.Total() == 1, "assigning another version lets go of this one");
			const auto taken = VH::Held<Version, "third">(version).Take();
			Check(taken == version && record.Total() == 1, "a taken pointer is not counted");
		}
		Check(VH::Describe(record) == "no named holder" && version.use_count() == 1, "all gone");
	}

	void NoVersionIsFine()
	{
		const VH::Held<Version, "first"> held = std::make_shared<const Version>();
		const auto copy = held;
		Check(held && copy.get() == held.get(), "an object of no version is held without a count");
	}

	void TheOldestIsNamed()
	{
		auto& table = *new VH::Table();
		VH::Held<Version, "leak"> leak = Make(table, 100);
		Check(!table.LeftBehind().second, "a new version is not left behind");
		// Many more versions than records: the leaked one keeps its own.
		for (std::uint64_t v = 101; v < 100 + 4 * VH::kRecords; ++v) {
			const VH::Held<Version, "frame"> frame = Make(table, v);
			Check(frame->holds && frame->holds != leak->holds, "a held record is not given away");
		}
		const auto [count, oldest] = table.LeftBehind();
		Check(count == 1 && oldest && oldest->version == 100, "the leaked version is the one left behind");
		const auto text = VH::DescribeOldest(table);
		Check(text.starts_with("version 100, made ") && text.ends_with(" s ago, held by: leak x1"), "the report names it");
		leak.reset();
		Check(!table.LeftBehind().second && VH::DescribeOldest(table).empty(), "and then none is");
	}

	void FullTable()
	{
		auto& table = *new VH::Table();
		std::vector<VH::Held<Version, "leak">> leaks;
		for (std::uint64_t v = 1; v <= VH::kRecords; ++v)
			leaks.emplace_back(Make(table, v));
		Check(!table.Begin(VH::kRecords + 1), "with every record held, a version is not followed");
		leaks.erase(leaks.begin());
		Check(table.Begin(VH::kRecords + 2) != nullptr, "a freed record is used again");
	}

	void Threads()
	{
		auto& table = *new VH::Table();
		const auto version = Make(table, 1);
		{
			std::vector<std::jthread> threads;
			for (int t = 0; t < 4; ++t)
				threads.emplace_back([&] {
					for (int i = 0; i < 20000; ++i) {
						const VH::Held<Version, "first"> held = version;
						const VH::Held<Version, "second"> other = held;
					}
				});
		}
		Check(version->holds->Total() == 0, "counts from many threads come back to zero");
	}
}

int main()
{
	CountsFollowTheMember();
	NoVersionIsFine();
	TheOldestIsNamed();
	FullTable();
	Threads();
	return failures ? 1 : 0;
}
