#pragma once

// How big the scene's growable tables are made, and when they get smaller.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include <ORGModuleServices/ElasticCapacity.h>
#include <ORGModuleServices/GrowthPolicy.h>

namespace SceneRenderer::Draws::TableSizes
{
	/** @brief Whether a_need is at most a_percent of a_held. */
	constexpr bool Low(std::uint64_t a_held, std::uint64_t a_need, std::uint32_t a_percent)
	{
		return a_need <= a_held / 100 * a_percent + a_held % 100 * a_percent / 100;
	}

	/**
	 * @brief The rule of every buffer of the scene's set, decided at each seal from that scene's need alone: too small grows, and a need of at
	 * most this many percent of the capacity shrinks to the size a new buffer would get.
	 *
	 * A resize for the need n, up or down, makes less than 2n units (doubling, or a headroom below 100 %) or the policy's least, which never
	 * shrinks. So n is more than half of what it made, and the same need cannot shrink it. The next shrink needs at most 40 % of it, which is
	 * less than 0.8 n: between two resizes that end in a shrink the need falls by more than a fifth. A need that moves over one step
	 * therefore resizes at most twice.
	 */
	inline constexpr std::uint32_t kShrinkAtPercent = 40;
	constexpr org::services::ShrinkPolicy ShrinkAt(std::uint32_t a_percent) { return org::services::ShrinkPolicy::WhenBelow(a_percent, std::chrono::milliseconds{ 0 }, 1); }

	/** @brief One capacity by the rule. A need of 0 leaves none. Returns whether it moved. */
	inline bool FitOne(std::uint32_t& a_capacity, std::uint64_t a_need, const org::services::GrowthPolicy& a_growth, const org::services::ShrinkPolicy& a_shrink)
	{
		org::services::ShrinkWindow window;  // the rule decides at once, so nothing is kept
		return org::services::FitCapacity(a_capacity, window, a_need, a_growth, a_shrink);
	}

	/**
	 * @brief The rule for a buffer laid out in ranges: a range grows for its own need, and all are laid out anew when their needs together are
	 * low. So a small range that empties and fills moves nothing. Returns whether a range moved.
	 */
	inline bool FitRanges(std::span<std::uint32_t> a_capacities, std::span<const std::uint32_t> a_needs, const org::services::GrowthPolicy& a_growth,
		const org::services::ShrinkPolicy& a_shrink)
	{
		bool moved = false;
		std::uint64_t held = 0, need = 0;
		for (std::size_t i = 0; i < a_capacities.size(); ++i) {
			if (a_needs[i] > a_capacities[i]) {
				a_capacities[i] = a_growth.NextAs(a_capacities[i], a_needs[i]);
				moved = true;
			}
			held += a_capacities[i];
			need += a_needs[i];
		}
		if (!a_shrink.Shrinks() || !Low(held, need, a_shrink.usedPercent))
			return moved;
		for (std::size_t i = 0; i < a_capacities.size(); ++i) {
			const std::uint32_t fresh = a_needs[i] ? a_growth.NextAs(0u, a_needs[i]) : 0u;
			moved |= std::exchange(a_capacities[i], fresh) != fresh;
		}
		return moved;
	}

	/** @brief A new version holds the need and headroomPercent more. */
	struct Rule
	{
		std::uint32_t headroomPercent = 0;
		std::uint64_t least = 1;
		std::uint32_t shrinkAtPercent = 0;  // the need, in percent of the capacity, at which the table may shrink

		constexpr org::services::GrowthPolicy Growth() const { return org::services::GrowthPolicy::Headroom(headroomPercent, least); }
		constexpr org::services::ShrinkPolicy Shrink() const { return ShrinkAt(shrinkAtPercent); }
		constexpr std::uint64_t Fresh(std::uint64_t a_need) const { return Growth().Next(0, a_need); }
		/** @brief Whether a table of a_held units may shrink to fit a_need. */
		constexpr bool Low(std::uint64_t a_held, std::uint64_t a_need) const
		{
			return TableSizes::Low(a_held, a_need, shrinkAtPercent) && Fresh(a_need) < a_held;
		}
	};

	/** @brief What to require of a table. At least what it holds keeps the version. */
	constexpr std::uint64_t Ask(std::uint64_t a_held, std::uint64_t a_need, bool a_mayShrink)
	{
		return a_mayShrink ? a_need : std::max(a_held, a_need);
	}

	/** @brief Whether a_bytes fit beside a_used, for a table's second version while the first is still read. */
	constexpr bool Fits(std::uint64_t a_used, std::uint64_t a_most, std::uint64_t a_bytes)
	{
		return a_used <= a_most && a_bytes <= a_most - a_used;
	}

	/**
	 * @brief The index pool, in 16-bit indices. The need already has PoolSlack, so a new pool is about a quarter larger than its contents. The
	 * largest table, so it gives memory back earlier than the others. Its headroom is small, so half still leaves a wide gap: the need has
	 * to fall by more than two fifths after a growth. A resize copies the whole pool on the GPU.
	 */
	inline constexpr Rule kIndexPool{ .headroomPercent = 12, .least = 2, .shrinkAtPercent = 50 };

	/** @brief The grass instance tables, in instance slots. They shrink only when their owner's event allows it (Ask). */
	inline constexpr Rule kGrassInstances{ .headroomPercent = 25, .least = 1024, .shrinkAtPercent = 60 };

	/** @brief Pose groups of the posed foliage vertices come in steps of this many. a_most is the largest number a shader may use. */
	inline constexpr std::uint32_t kPoseGroupStep = 2048;
	constexpr std::uint32_t PoseGroupsFor(std::uint32_t a_wanted, std::uint32_t a_most)
	{
		// A quarter more, so that turning the camera does not pass the size at once.
		const std::uint64_t room = std::uint64_t(a_wanted) + a_wanted / 4;
		return static_cast<std::uint32_t>(std::min<std::uint64_t>(std::max<std::uint64_t>((room + kPoseGroupStep - 1) / kPoseGroupStep, 1) * kPoseGroupStep, a_most));
	}

	/** @brief Asked for in PoseGroupsFor's sizes, so it needs no headroom. */
	inline constexpr Rule kPosedFoliage{ .headroomPercent = 0, .least = 1, .shrinkAtPercent = 75 };

	/** @brief The pose groups to hold. Grows when the frames' wants come near the size, and shrinks after a load. */
	struct PoseDemand
	{
		std::uint32_t groups = kPoseGroupStep;
		std::uint32_t last = 0;  // what the frame before wanted
		std::uint32_t peak = 0;  // the most wanted since the last load began
		std::uint64_t load = 0;  // the load epoch of `peak`
		std::uint32_t left = 0;  // the peak of the place before
		bool arrived = false;    // from the first frame after a load until its size is decided

		/**
		 * @brief Takes what a frame wanted and returns whether the size moved. After a camera cut one frame has no depth to hide objects with
		 * and wants far too much, so only what two frames in a row wanted counts. a_fits(groups) says whether a new size fits beside the
		 * present one. If not, the next frame asks again.
		 */
		template <class FitsIn>
		constexpr bool Note(std::uint32_t a_wanted, std::uint64_t a_load, std::uint32_t a_most, FitsIn&& a_fits)
		{
			const std::uint32_t steady = std::min(a_wanted, std::exchange(last, a_wanted));
			std::uint32_t target = PoseGroupsFor(steady, a_most);
			bool move = steady > groups - groups / 8 && target > groups;
			if (load != a_load) {
				// The frame before was of the old place. The next one is the second here, and decides.
				load = a_load;
				left = std::exchange(peak, 0);
				arrived = true;
				return false;
			}
			if (arrived) {
				target = std::max(target, PoseGroupsFor(left, a_most));
				move = move || target <= groups / 4 * 3;
			}
			peak = std::max(peak, steady);
			if (move && !a_fits(target))
				return false;
			arrived = false;
			if (!move)
				return false;
			groups = target;
			return true;
		}
	};
}
