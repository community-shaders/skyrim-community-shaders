// How the scene's tables grow and shrink: a new size leaves room before the next change in either direction, so a need that comes and goes
// does not resize again and again, and a table that has no room for a second version stays as it is.
#include "Check.h"
#include "SceneRenderer/Render/Resources/IndexRanges.h"
#include "SceneRenderer/Render/Resources/TableSizes.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <vector>

namespace
{
	using namespace SceneRenderer::Draws;
	using namespace SceneRenderer::Draws::TableSizes;

	void Sizes()
	{
		for (const Rule& rule : { kIndexPool, kGrassInstances, kPosedFoliage }) {
			for (std::uint64_t need = 4096; need < (1ull << 32); need = need * 3 + 1) {
				const auto held = rule.Fresh(need);
				Require(held >= need, "a new table holds its need");
				Require(!rule.Low(held, need), "a new table is not at once too large");
				const auto low = held / 100 * rule.shrinkAtPercent;
				Require(rule.Low(held, low), "a table is too large at its line");
				Require(rule.Fresh(low) < held, "a shrink makes the table smaller");
				Require(!rule.Low(rule.Fresh(low), low), "a shrunk table does not shrink again for the same need");
			}
			Require(!rule.Low(rule.least, 0), "a table at its least size stays");
		}
	}

	// The need has the slack for fragmentation already.
	void IndexPoolSizes()
	{
		constexpr std::uint64_t live = 60'000'000;
		const auto held = kIndexPool.Fresh(PoolSlack(live));
		Require(held <= live * 127 / 100, "a new pool is about a quarter larger than what it holds");
		Require(PoolSlack(live * 111 / 100) <= held, "a pool holds a tenth more indices without growing");
		Require(!kIndexPool.Low(held, PoolSlack(live * 60 / 100)), "a pool keeps its size when two fifths of its indices leave");
		Require(kIndexPool.Low(held, PoolSlack(live * 50 / 100)), "a pool is too large when half leave");
	}

	void Asks()
	{
		Require(Ask(1000, 400, false) == 1000, "without permission the table keeps its size");
		Require(Ask(1000, 1400, false) == 1400, "growth needs no permission");
		Require(Ask(1000, 400, true) == 400, "with permission the need is asked for");
		Require(Fits(60, 100, 40), "what just fits fits");
		Require(!Fits(60, 100, 41), "one byte more does not");
		Require(!Fits(101, 100, 0), "nothing fits past the limit");
	}

	constexpr auto kShrink = ShrinkAt(kShrinkAtPercent);
	using org::services::GrowthPolicy;
	constexpr std::array kGrowths{ GrowthPolicy::Doubling(), GrowthPolicy::Doubling(64), GrowthPolicy::Headroom(0), GrowthPolicy::Headroom(0, 256),
		GrowthPolicy::Headroom(25, 64), GrowthPolicy::Headroom(25, 1024) };

	/** @brief One buffer under the scene's rule. */
	void SceneRule()
	{
		std::mt19937 random(11);
		for (const auto& growth : kGrowths) {
			for (std::uint32_t need = 1; need < 6'000; ++need) {
				std::uint32_t capacity = 0;
				Require(FitOne(capacity, need, growth, kShrink) && capacity >= need, "a buffer grows to its need");
				Require(!FitOne(capacity, need, growth, kShrink), "the need that grew a buffer does not shrink it");
				std::uint32_t moves = 0;
				capacity = need * 3;
				for (std::uint32_t i = 0; i < 20; ++i)
					moves += FitOne(capacity, need + (i & 1), growth, kShrink);
				Require(moves <= 2, "a need that moves over one step does not resize again and again");
			}
			std::uint32_t capacity = 0, need = 5'000, resizedAt = 0;
			for (std::uint32_t i = 0; i < 200'000; ++i) {
				const auto step = static_cast<std::int64_t>(random() % 601) - 300;
				need = static_cast<std::uint32_t>(std::clamp<std::int64_t>(need + step, 1, 30'000));
				const auto before = capacity;
				if (!FitOne(capacity, need, growth, kShrink))
					continue;
				Require(capacity >= need, "a resized buffer holds its need");
				Require(capacity > before || std::uint64_t(need) * 5 < std::uint64_t(resizedAt) * 4, "a shrink comes only after the need fell by a fifth");
				resizedAt = need;
			}
		}
		std::uint32_t capacity = 1'000;
		Require(!FitOne(capacity, 1, GrowthPolicy::Doubling(), org::services::ShrinkPolicy::Never()) && capacity == 1'000, "grow-only");
		Require(FitOne(capacity, 0, GrowthPolicy::Doubling(), kShrink) && !capacity, "no need leaves none");
	}

	/** @brief A buffer of ranges: single ranges only grow, and all shrink together. */
	void Ranges()
	{
		constexpr auto growth = GrowthPolicy::Doubling();
		std::vector<std::uint32_t> capacities(3), needs{ 100, 3, 0 };
		Require(FitRanges(capacities, needs, growth, kShrink) && capacities == std::vector<std::uint32_t>{ 128, 4, 0 }, "each range grows for its need");
		Require(!FitRanges(capacities, needs, growth, kShrink), "the same needs move nothing");
		needs = { 100, 0, 1 };
		Require(FitRanges(capacities, needs, growth, kShrink) && capacities == std::vector<std::uint32_t>{ 128, 4, 1 }, "an empty range keeps its room");
		for (std::uint32_t i = 0; i < 10; ++i) {
			needs = { 100 + (i & 1), i & 1 ? 4u : 0u, i & 1 };
			Require(!FitRanges(capacities, needs, growth, kShrink), "small ranges that fill and empty move nothing");
		}
		needs = { 20, 0, 1 };
		Require(!FitRanges(capacities, needs, growth, org::services::ShrinkPolicy::Never()), "grow-only");
		Require(FitRanges(capacities, needs, growth, kShrink) && capacities == std::vector<std::uint32_t>{ 32, 0, 1 }, "all are laid out anew when the needs together are low");
		Require(!FitRanges(capacities, needs, growth, kShrink), "and stay for the same needs");
	}

	void PoseSizes()
	{
		constexpr std::uint32_t most = 32'768;
		Require(PoseGroupsFor(0, most) == kPoseGroupStep, "no foliage keeps one step");
		Require(PoseGroupsFor(1'638, most) == 2'048 && PoseGroupsFor(1'640, most) == 4'096, "a quarter more, in steps");
		Require(PoseGroupsFor(30'000, most) == most && PoseGroupsFor(~0u, most) == most, "never past the most");
		Require(PoseGroupsFor(500, 1'000) == 1'000, "nor when the most is below a step");
	}

	void PoseDemands()
	{
		constexpr std::uint32_t most = 32'768;
		const auto fits = [](std::uint32_t) { return true; };
		const auto full = [](std::uint32_t) { return false; };
		PoseDemand demand;
		Require(!demand.Note(100, 0, most, fits), "a small demand moves nothing");
		Require(!demand.Note(20'000, 0, most, fits) && !demand.Note(100, 0, most, fits), "one frame's spike moves nothing");
		Require(!demand.Note(5'000, 0, most, fits), "the first frame of a new demand waits for a second");
		Require(!demand.Note(5'000, 0, most, full) && demand.groups == kPoseGroupStep, "without room the size stays");
		Require(demand.Note(5'000, 0, most, fits) && demand.groups == 8'192, "the next frame asks again");
		Require(!demand.Note(7'000, 0, most, fits) && !demand.Note(7'000, 0, most, fits), "the room above the need is there to be used");
		Require(!demand.Note(0, 0, most, fits) && demand.groups == 8'192, "looking away keeps the size");
		Require(!demand.Note(0, 1, most, fits) && !demand.Note(0, 1, most, fits) && demand.groups == 8'192, "a load keeps what the last place used");
		Require(!demand.Note(100, 1, most, fits), "nothing shrinks between loads");
		Require(!demand.Note(0, 2, most, full) && !demand.Note(0, 2, most, full) && demand.groups == 8'192, "without room it does not shrink");
		Require(!demand.Note(5'000, 3, most, fits) && !demand.Note(5'000, 3, most, fits), "a new place that wants the size keeps it");
		Require(!demand.Note(0, 4, most, fits) && !demand.Note(0, 4, most, fits), "so does one after it");
		Require(!demand.Note(0, 5, most, fits) && demand.Note(0, 5, most, fits) && demand.groups == kPoseGroupStep, "the second place with little foliage shrinks");
		Require(!demand.Note(5'000, 6, most, fits) && demand.Note(5'000, 6, most, fits) && demand.groups == 8'192, "foliage again");
		Require(!demand.Note(0, 7, most, fits) && !demand.Note(0, 7, most, fits) && !demand.Note(0, 8, most, fits), "a load, and another");
		Require(!demand.Note(0, 8, most, full) && demand.Note(0, 8, most, fits) && demand.groups == kPoseGroupStep, "a shrink without room is asked for again");
	}
}

int main()
{
	Sizes();
	IndexPoolSizes();
	Asks();
	SceneRule();
	Ranges();
	PoseSizes();
	PoseDemands();
}
