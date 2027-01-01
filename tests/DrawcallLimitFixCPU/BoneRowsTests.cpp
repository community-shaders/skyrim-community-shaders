// The skeleton rows: the tables follow the blocks up and down, no block lies past them, and a need that comes and goes does not resize
// again and again.
#include "Check.h"
#include "SceneRenderer/Scene/Model/BoneRows.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>

#include <cstdint>
#include <random>
#include <utility>
#include <vector>

namespace
{
	using namespace SceneRenderer::BoneRows;

	void Sizes()
	{
		Require(Capacity(0, 0) == 0, "no rows need no table");
		Require(Capacity(0, 1) == kStep, "the first block takes a step");
		Require(Capacity(kStep, kStep) == kStep, "a full table is large enough");
		Require(Capacity(kStep, kStep + 1) == 2 * kStep, "one row more takes the next step");
		Require(Capacity(kStep, 0) == kStep, "one step stays");
		Require(Capacity(8 * kStep, 4 * kStep + 1) == 8 * kStep, "above half the size stays");
		Require(Capacity(8 * kStep, 4 * kStep) == 4 * kStep, "at half it shrinks to the need");
		Require(Capacity(2048 * kStep, 0) == kStep, "an empty table shrinks to one step");
		for (std::uint32_t held = kStep; held < (1u << 24); held *= 2)
			for (std::uint32_t top = 0; top <= held; top += held / 16) {
				const auto next = Capacity(held, top);
				Require(next >= top && next <= held, "a table with room only shrinks, and never below its blocks");
				Require(Capacity(next, top) == next, "the same need does not resize twice");
			}
	}

	// Blocks come and go as actors and effects do, then nearly all leave.
	void Blocks()
	{
		std::mt19937 random(7);
		org::buffers::FreeRuns free;
		std::uint32_t top = 0, held = 0, most = 0;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> blocks;
		const auto fit = [&] {
			held = Capacity(held, top);
			Require(held >= top, "no block lies past the table");
			most = held > most ? held : most;
		};
		const auto leave = [&](std::size_t a_at) {
			const auto block = blocks[a_at];
			blocks[a_at] = blocks.back();
			blocks.pop_back();
			Require(org::buffers::ReturnRange(free, top, block.first, block.second), "a block returns once");
			fit();
		};
		for (int step = 0; step < 20'000; ++step) {
			if (blocks.size() < 200 || (blocks.size() < 600 && random() % 2)) {
				const std::uint32_t rows = random() % 20 ? 3 * (1 + random() % 128) : 5 * 2048;
				blocks.emplace_back(org::buffers::AllocateRange(free, top, rows), rows);
				fit();
			} else {
				leave(random() % blocks.size());
			}
		}
		Require(most > 32 * kStep, "the table grew");
		while (!blocks.empty())
			leave(random() % blocks.size());
		Require(top == 0 && free.empty() && held == kStep, "with every block gone one step is left");
	}
}

int main()
{
	Sizes();
	Blocks();
}
