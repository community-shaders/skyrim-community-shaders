// A row that a shading value names lies inside every scene that can still draw it, and a slot without a row gets one from the next scene.
#include "Check.h"
#include "SceneRenderer/Extensions/NamedRows.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <random>
#include <vector>

namespace
{
	using SceneRenderer::Api::NamedRows;

	/** @brief The first scene is made for the demand before any capture, and a jump past it is served by one more scene. */
	void Jump()
	{
		NamedRows rows;
		rows.Begin(1, 0, 0);
		Require(!rows.Take(7) && !rows.Take(7) && rows.Refused() == 1, "no scene, no row, and one key counts once");
		Require(rows.Demand() == NamedRows::kFirstDemand, "a small need keeps the first demand");
		std::uint32_t room = rows.Demand();
		constexpr std::uint32_t kSlots = 300;
		std::uint32_t given = 0;
		for (std::uint64_t sample = 2; sample <= 3; ++sample) {
			rows.Begin(sample, sample - 1, room);
			for (std::uint32_t key = given; key < kSlots; ++key)
				if (const auto row = rows.Take(key)) {
					Require(*row == ++given && *row < room, "rows follow each other from 1, inside the scene");
				}
			room = rows.Demand();
		}
		Require(given == kSlots && !rows.Refused(), "the next scene has a row for every slot that waited");
	}

	/** @brief A released row is given out again once the uploads draw values that do not name it, and not before. */
	void Reuse()
	{
		NamedRows rows;
		rows.Begin(1, 0, 3);
		Require(rows.Take(1) == 1u && rows.Take(2) == 2u, "two rows");
		rows.Release(1);
		rows.Begin(2, 1, 3);
		Require(!rows.Take(3), "an upload may still draw sample 1, which named the row");
		rows.Begin(3, 2, 3);
		Require(rows.Take(3) == 1u && rows.Rows() == 3 && !rows.Free(), "reused, so the table does not grow");
	}

	/** @brief Scenes arrive late and some are skipped. Each is made for a demand posted earlier. */
	void LateScenes()
	{
		std::mt19937 random(5);
		NamedRows rows;
		std::vector<std::uint32_t> scenes{ rows.Demand() };  // the demands scenes were made for, in order
		std::size_t adopted = 0;
		std::map<std::uint32_t, std::uint32_t> held;  // key -> row
		std::uint32_t nextKey = 0;
		for (std::uint64_t sample = 1; sample < 4000; ++sample) {
			rows.Begin(sample, sample > 3 ? sample - 3 : 0, scenes[adopted]);
			while (!held.empty() && random() % 3 == 0) {
				rows.Release(held.begin()->second);
				held.erase(held.begin());
			}
			for (std::uint32_t i = random() % 6; i; --i) {
				const auto row = rows.Take(++nextKey);
				if (!row)
					continue;
				held.emplace(nextKey, *row);
				Require(std::ranges::all_of(scenes.begin() + static_cast<std::ptrdiff_t>(adopted), scenes.end(), [&](std::uint32_t a_rows) { return *row < a_rows; }),
					"the adopted scene and every later one hold the row");
			}
			const auto demand = rows.Demand();
			Require(demand >= scenes.back() && demand >= rows.Rows() + rows.Refused(), "the demand covers what is wanted and never falls");
			if (random() % 2)
				scenes.push_back(demand);
			if (random() % 3 == 0)
				adopted += random() % (scenes.size() - adopted);
			std::vector<std::uint32_t> used;
			for (const auto& [key, row] : held)
				used.push_back(row);
			std::ranges::sort(used);
			Require(std::ranges::adjacent_find(used) == used.end() && (used.empty() || used.front()), "each row has one owner, and row 0 none");
		}
	}
}

int main()
{
	Jump();
	Reuse();
	LateScenes();
}
