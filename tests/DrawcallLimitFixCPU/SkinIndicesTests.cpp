// A skin's merged index list (SkinIndices.h) against the engine's rule applied to each partition on its own, over random skins.

#include "SceneRenderer/EngineAccess/SkinIndices.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace SceneRenderer::SkinIndices;

namespace
{
	void Check(bool a_ok, const char* a_what)
	{
		if (a_ok)
			return;
		std::printf("FAILED: %s\n", a_what);
		std::exit(1);
	}

	struct Partition
	{
		std::vector<std::uint16_t> indices;
		std::uint8_t lodByte = 0;
	};
	using Triangles = std::vector<std::array<std::uint16_t, 3>>;

	void Add(Triangles& a_out, std::span<const std::uint16_t> a_indices)
	{
		for (std::size_t i = 0; i + 2 < a_indices.size(); i += 3)
			a_out.push_back({ a_indices[i], a_indices[i + 1], a_indices[i + 2] });
	}

	/** @brief The engine's rule: a partition is drawn at a level when it is shown and the engine's table is set for its byte there. */
	Triangles EngineDraws(const std::vector<Partition>& a_skin, const std::vector<std::uint8_t>& a_shown, std::uint32_t a_level)
	{
		Triangles out;
		for (std::size_t i = 0; i < a_skin.size(); ++i)
			if ((i >= a_shown.size() || a_shown[i]) && kLodTable[a_level * 3 + a_skin[i].lodByte])
				Add(out, a_skin[i].indices);
		return out;
	}

	Triangles Sorted(Triangles a_triangles)
	{
		std::ranges::sort(a_triangles);
		return a_triangles;
	}
}

int main()
{
	std::mt19937 random(7);
	const auto below = [&](std::uint32_t a_end) { return static_cast<std::uint32_t>(random() % a_end); };
	std::uint32_t skins = 0, crossings = 0;
	for (; skins < 20000; ++skins) {
		// Ordinary skins have byte 0 everywhere. Bytes past 2 have a meaning only where the engine reads its table at level 3.
		const std::uint32_t bytes = std::array{ 1u, 3u, 15u }[skins % 3];
		std::vector<Partition> skin(1 + below(40));
		std::uint16_t next = 0;
		for (auto& partition : skin) {
			partition.lodByte = static_cast<std::uint8_t>(below(bytes));
			partition.indices.resize(std::size_t(below(6)) * 3);
			for (auto& index : partition.indices)
				index = next++;  // each triangle is told apart
		}
		std::vector<std::uint8_t> shown(below(4) == 0 ? below(static_cast<std::uint32_t>(skin.size()) + 1) : skin.size());
		for (auto& flag : shown)
			flag = below(4) != 0;

		const auto part = [&](std::size_t a_part) { return Part{ skin[a_part].indices, skin[a_part].lodByte }; };
		const auto ends = EndsOf(skin.size(), part, shown);
		const auto list = Merge(skin.size(), part, shown);
		Check(ends[0] <= ends[1] && ends[1] <= ends[2] && ends[2] == list.size(), "the levels are prefixes of the list");
		const std::span<const std::uint16_t> indices(list);
		const auto drawn = [&](std::uint32_t a_begin, std::uint32_t a_end) {
			Triangles out;
			Add(out, indices.subspan(a_begin, a_end - a_begin));
			return out;
		};
		Check(Sorted(drawn(0, ends[2])) == Sorted(EngineDraws(skin, shown, 3)), "the list draws what the engine draws without LOD");
		if (bytes == 1)
			Check(drawn(0, ends[2]) == EngineDraws(skin, shown, 3), "a skin without LOD keeps the engine's order");
		if (bytes > 3)
			continue;
		Check(EngineDraws(skin, shown, 0).empty(), "level 0 draws nothing");
		for (std::uint32_t level = 1; level <= 3; ++level) {
			const std::uint32_t begin = level > 1 ? ends[level - 2] : 0;
			const auto lower = Sorted(EngineDraws(skin, shown, level - 1)), upper = Sorted(EngineDraws(skin, shown, level));
			Check(Sorted(drawn(0, ends[level - 1])) == upper, "a level's prefix draws what the engine draws there");
			Triangles copy;
			std::ranges::set_difference(upper, lower, std::back_inserter(copy));
			Check(Sorted(drawn(begin, ends[level - 1])) == copy, "the cross-fade copy draws what the next level adds");
			crossings += !copy.empty();
		}
	}
	Check(crossings > 1000, "the skins cross levels");
	std::printf("SkinIndices: %u skins agree with the engine's rule\n", skins);
	return 0;
}
