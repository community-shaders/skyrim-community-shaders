// A geometry slot freed and given to another mesh can get the old index buffer's address back from the device. A view set resolved
// against the old mesh must not draw from the slot's new pool range then.

#include "SceneRenderer/Render/Direct/IndexContents.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>

namespace
{
	constexpr std::uint32_t kNoRange = ~0u;

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "IndexContentsTests: %s\n", a_what);
		std::abort();
	}

	struct Geometry
	{
		std::uint64_t indexAddress = 0, indexContents = 0;
	};

	struct Range
	{
		std::uint64_t address = 0, contents = 0;
	};

	struct Pool
	{
		std::vector<Range> ranges;
		std::vector<std::uint32_t> firsts;

		explicit Pool(const std::vector<Geometry>& a_tables)
		{
			for (std::size_t g = 0; g < a_tables.size(); ++g) {
				ranges.push_back({ a_tables[g].indexAddress, a_tables[g].indexContents });
				firsts.push_back(a_tables[g].indexContents ? static_cast<std::uint32_t>(g) * 100 : kNoRange);
			}
		}
	};

	std::uint32_t Firsts(const std::vector<Geometry>& a_set, const std::vector<Geometry>& a_pool, std::vector<std::uint32_t>& a_out)
	{
		const Pool pool(a_pool);
		const auto resolved = SceneRenderer::Direct::IndexContentsOf(a_set);
		return SceneRenderer::Direct::CurrentFirsts(std::span<const std::uint64_t>(resolved), std::span<const Range>(pool.ranges),
			std::span<const std::uint32_t>(pool.firsts), kNoRange, a_out);
	}
}

int main()
{
	const std::vector<Geometry> before{ { 0x1000, 1 }, { 0x2000, 2 }, {} };
	std::vector<std::uint32_t> firsts;

	Require(Firsts(before, before, firsts) == 0, "a set resolved against the pool's own tables has no stale slot");
	Require(firsts == std::vector<std::uint32_t>{ 0, 100, kNoRange }, "its slots draw from their ranges, and a slot without indices draws nothing");

	auto after = before;
	after[1] = { 0x2000, 3 };
	after.push_back({ 0x4000, 4 });
	Require(Firsts(before, after, firsts) == 1, "another mesh at the old address is told apart");
	Require(firsts == std::vector<std::uint32_t>{ 0, kNoRange, kNoRange, kNoRange }, "the old set's draw waits, and a slot it never knew draws nothing");

	Require(Firsts(after, after, firsts) == 0 && firsts[1] == 100, "a set resolved against the new mesh draws it");
	return 0;
}
