#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>

// What decides a texture's window, as pure functions.
namespace TextureStreaming::Policy
{
	inline constexpr std::uint32_t kNoWindow = ~0u;
	inline constexpr std::uint32_t kAbsentSide = 32;  // Lighting takes a texture with a side of this or less as absent (skin extras, hair flow)

	/** @brief Whether a window may start at a mip: a block-compressed texture's top level has sides of whole blocks. */
	inline bool TopAllowed(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_mip)
	{
		return std::max(a_width >> a_mip, 1u) % 4 == 0 && std::max(a_height >> a_mip, 1u) % 4 == 0;
	}

	/**
	 * @brief Whether a block-compressed file can have windows at all: whole blocks at its own size, which its description names, and no more
	 * mips than its size has.
	 */
	inline bool FileStreams(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_mips)
	{
		return TopAllowed(a_width, a_height, 0) && a_mips <= static_cast<std::uint32_t>(std::bit_width(std::max(a_width, a_height)));
	}

	/** @brief The first mip whose largest side is within a_baseSize, or the coarsest the texture allows. No side may shrink to kAbsentSide. */
	inline std::uint32_t BaseTop(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_mips, std::uint32_t a_baseSize)
	{
		std::uint32_t top = 0;
		for (std::uint32_t mip = 0; mip < a_mips; ++mip) {
			const std::uint32_t width = std::max(a_width >> mip, 1u), height = std::max(a_height >> mip, 1u);
			if (!TopAllowed(a_width, a_height, mip) || (std::min(width, height) <= kAbsentSide && std::min(a_width, a_height) > kAbsentSide))
				break;
			top = mip;
			if (std::max(width, height) <= a_baseSize)
				break;
		}
		return top;
	}

	/**
	 * @brief The window top a footprint asks for: log2 of the UV one screen pixel covers. The mip that gives one texel per pixel is
	 * log2(largest side) + footprint, rounded to the finer one.
	 */
	inline std::uint32_t TopForFootprint(std::uint32_t a_largestSide, float a_footprintLog2, std::uint32_t a_baseTop)
	{
		const float mip = std::log2(static_cast<float>(std::max(a_largestSide, 1u))) + a_footprintLog2;
		if (!(mip > 0.0f))
			return 0;
		return std::min(static_cast<std::uint32_t>(mip), a_baseTop);
	}

	/**
	 * @brief Assumes one UV repeat across the object's diameter. a_pixelsPerRadian is screen height / (2 tan(vertical fov / 2)). The near side
	 * counts, never closer than a tenth of the radius. a_scale above 1 asks for finer mips.
	 */
	inline float FootprintForDistance(float a_distance, float a_radius, float a_pixelsPerRadian, float a_scale)
	{
		const float radius = std::max(a_radius, 1.0f);
		const float nearSide = std::max(a_distance - radius, radius * 0.1f);
		return std::log2(nearSide / (a_pixelsPerRadian * 2.0f * radius * std::max(a_scale, 0.01f)));
	}

	/** @brief FootprintForDistance for an object seen from a_radii of its bounding radii away. */
	inline float FootprintAtRadii(float a_radii, float a_pixelsPerRadian, float a_scale)
	{
		return std::log2(a_radii / (a_pixelsPerRadian * 2.0f * std::max(a_scale, 0.01f)));
	}

	/** @brief The sphere then says nothing of how far the surface is. */
	inline bool InsideSphere(float a_distance, float a_radius) { return a_distance < a_radius; }

	inline constexpr std::uint32_t kSettleTicks = 1;         // an upgrade's demand holds this long first
	inline constexpr std::uint32_t kUrgentMips = 3;          // this far short of what is wanted: at once
	inline constexpr std::uint32_t kDowngradeSlackMips = 2;  // this much finer than wanted before a downgrade is considered
	inline constexpr std::uint32_t kDowngradeTicks = 20;     // and for this long (about 5 s at 4 Hz)

	// Everything else in the process comes off the shared target (Vram/Target.h) first, and what is left is the windows' allowance.
	inline constexpr float kQualityFloor = 0.10f;       // share of the budget the windows keep when the rest alone is at the target
	inline constexpr float kPullbackStep = 0.25f;       // in mips: a texture crosses a whole mip at its own point, so small steps change the total smoothly
	inline constexpr std::uint32_t kPullbackSteps = 4;  // steps a tick while over the allowance (a mip a tick)
	inline constexpr float kMaxVisibleOffset = 6.0f;    // the setting's limit: about 1/4096 of a texture's bytes
	inline constexpr float kMaxPullback = 12.0f;        // more than any texture's chain: everything at its base
	inline constexpr float kRelaxMargin = 0.95f;        // a step back must fit this share of the allowance, or it would be taken again at once
	inline constexpr std::uint32_t kRelaxTicks = 20;    // and fit for this long (about 5 s) before the first step back

	/** @brief In bytes (Vram/Target.h). */
	struct Room
	{
		std::uint64_t budget = 0;   // the driver's, or a test's
		std::uint64_t aim = 0;      // where use settles
		std::uint64_t highest = 0;  // the most use may reach for the quality floor's sake
		std::uint64_t cap = 0;      // the setting's own limit, 0 without one
	};

	/**
	 * @brief What the windows may take, when everything else takes a_other. Up to the aim, and never less than the quality floor as long as
	 * that fits under the highest share: when the rest alone is at the target, giving up every texture would not bring use under it.
	 */
	inline std::uint64_t Allowance(const Room& a_room, std::uint64_t a_other)
	{
		const auto left = [&](std::uint64_t a_limit) {
			const auto limit = a_room.cap ? std::min(a_room.cap, a_limit) : a_limit;
			return limit > a_other ? limit - a_other : 0;
		};
		const auto floor = static_cast<std::uint64_t>(static_cast<double>(a_room.budget) * kQualityFloor);
		return std::max(left(a_room.aim), std::min(left(a_room.highest), floor));
	}

	/** @brief In mips, added to the footprint, so coarser. */
	struct Pullback
	{
		float distance = 0.0f;  // of what only distance asks for: surfaces out of view
		float visible = 0.0f;   // of what is on screen: only once every distance demand is at its base, and within the setting's offset
		std::uint32_t relaxTicks = 0;
	};

	/**
	 * @brief One tick of the controller. a_cost(distance, visible) is the bytes the windows take at that pull-back, which never rises as either
	 * does. Over a_allowance, distance steps first, then what is on screen, by a_maxVisible mips at most. Under it, it steps back after a wait if
	 * that still fits with a margin. It reads computed sizes, not measured VRAM, so it doesn't wind up while the windows catch up.
	 */
	template <class Cost>
	void StepPullback(Pullback& a_pullback, std::uint64_t a_allowance, float a_maxVisible, const Cost& a_cost)
	{
		a_pullback.visible = std::min(a_pullback.visible, a_maxVisible);
		if (a_cost(a_pullback.distance, a_pullback.visible) > a_allowance) {
			a_pullback.relaxTicks = 0;
			// No distance demand can make it fit: no need to walk through the steps that change nothing.
			if (a_cost(kMaxPullback, a_pullback.visible) > a_allowance)
				a_pullback.distance = kMaxPullback;
			for (std::uint32_t step = 0; step < kPullbackSteps && a_cost(a_pullback.distance, a_pullback.visible) > a_allowance; ++step) {
				if (a_pullback.distance < kMaxPullback)
					a_pullback.distance += kPullbackStep;
				else if (a_pullback.visible < a_maxVisible)
					a_pullback.visible = std::min(a_pullback.visible + kPullbackStep, a_maxVisible);
				else
					break;
			}
			return;
		}
		auto next = a_pullback;
		if (next.visible > 0.0f)
			next.visible = std::max(next.visible - kPullbackStep, 0.0f);
		else if (next.distance > 0.0f)
			next.distance -= kPullbackStep;
		else
			return;
		if (static_cast<float>(a_cost(next.distance, next.visible)) > static_cast<float>(a_allowance) * kRelaxMargin) {
			a_pullback.relaxTicks = 0;
			return;
		}
		// After the wait, a step a tick: most steps back through a large pull-back change nothing.
		if (++a_pullback.relaxTicks > kRelaxTicks) {
			next.relaxTicks = a_pullback.relaxTicks;
			a_pullback = next;
		}
	}

	/** @brief A pinned texture never goes back to a coarser window: its holders draw only with the full one, and a coarser one may arrive late. */
	inline bool Shows(bool a_pinned, std::uint32_t a_residentTop, std::uint32_t a_top)
	{
		return !a_pinned || a_residentTop == kNoWindow || a_top < a_residentTop;
	}

	enum class Action : std::uint8_t
	{
		None,
		Upgrade,
		Downgrade
	};

	struct Pace
	{
		std::uint32_t upgradeTicks = 0;    // ticks the wanted window has been finer than the resident one
		std::uint32_t downgradeTicks = 0;  // ticks the resident window has been finer than wanted by the slack
	};

	/** @brief Advances a_pace. A texture without a window (a_residentTop kNoWindow) waits for a base request instead. */
	inline Action Decide(std::uint32_t a_residentTop, std::uint32_t a_wantedTop, Pace& a_pace)
	{
		if (a_residentTop == kNoWindow)
			return Action::None;
		if (a_wantedTop < a_residentTop) {
			a_pace.downgradeTicks = 0;
			if (a_residentTop - a_wantedTop < kUrgentMips && a_pace.upgradeTicks < kSettleTicks) {
				++a_pace.upgradeTicks;
				return Action::None;
			}
			a_pace.upgradeTicks = 0;
			return Action::Upgrade;
		}
		a_pace.upgradeTicks = 0;
		if (a_wantedTop < a_residentTop + kDowngradeSlackMips) {
			a_pace.downgradeTicks = 0;
			return Action::None;
		}
		if (++a_pace.downgradeTicks < kDowngradeTicks)
			return Action::None;
		a_pace.downgradeTicks = 0;
		return Action::Downgrade;
	}

	enum class LoadFailure : std::uint8_t
	{
		File,   // it could not be read: another process holds it, or it is broken for good
		Window  // no memory or no descriptor slot, which come back as others let go
	};

	// The failed reads after which a file counts as broken, and the failures after which nobody waits for a texture's full window any longer.
	inline constexpr std::uint32_t kMaxLoadTries = 4;
	// The next try comes this long after the first failure, and each further failure doubles the wait, up to about 4 minutes.
	inline constexpr std::int64_t kFirstLoadWaitMs = 1000;
	inline constexpr std::uint32_t kLoadWaitDoublings = 8;

	/** @brief A texture's loads that failed in a row. Any thread. Times are the steady clock's, in ms. */
	class FailedLoads
	{
	public:
		/** @return How many there are now. */
		std::uint32_t Add(LoadFailure a_failure, std::int64_t a_now)
		{
			if (a_failure == LoadFailure::File)
				unreadable.fetch_add(1, std::memory_order_relaxed);
			const auto failures = count.fetch_add(1, std::memory_order_acq_rel) + 1;
			nextTry.store(a_now + (kFirstLoadWaitMs << (std::min)(failures - 1, kLoadWaitDoublings)), std::memory_order_relaxed);
			return failures;
		}
		/** @brief A window is shown, which ends the row. Returns whether there was one. */
		bool End()
		{
			unreadable.store(0, std::memory_order_relaxed);
			nextTry.store(0, std::memory_order_relaxed);
			return count.exchange(0, std::memory_order_acq_rel) != 0;
		}
		std::uint32_t Count() const { return count.load(std::memory_order_relaxed); }
		/** @brief The file is taken as broken. A lack of room never comes to this. It is still tried, since a sync tool or a scanner can hold a file for long. */
		bool GaveUp() const { return unreadable.load(std::memory_order_relaxed) >= kMaxLoadTries; }
		/** @brief Whoever waits for a window should go on with what there is. */
		bool StopWaiting() const { return Count() >= kMaxLoadTries; }
		/** @brief Until the next try. */
		bool Waits(std::int64_t a_now) const { return a_now < nextTry.load(std::memory_order_relaxed); }

	private:
		std::atomic<std::uint32_t> count{ 0 }, unreadable{ 0 };
		std::atomic<std::int64_t> nextTry{ 0 };
	};
}
