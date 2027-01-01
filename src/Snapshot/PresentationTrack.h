#pragma once

#include "Snapshot/PresentationClock.h"
#include "Snapshot/Presented.h"

#include <cstdint>
#include <span>
#include <vector>

namespace Snapshot
{
	/**
	 * @brief Keyed values blended to presentation time on the render side: Light Limit Fix's lights, Grass Collision's bodies. The rules are those of
	 * DCLF's rows (FrameValues' BlendDrawn), so a light or a body and the row it rides on blend alike. Render owner.
	 * - A jump, a changed width or clock, or a time going back starts the key again from the new sample.
	 * - An epoch change (a cut, a teleport, a load, a pause) keeps only each key's newest sample.
	 */
	class PresentationTrack
	{
	public:
		using Clock = PresentationClock::Clock;

		/**
		 * @brief Before a render's Evaluate. True when capture a_id is new: the caller then feeds its samples and calls EndFeed. False when they were
		 * fed already or nothing blends.
		 */
		bool Begin(std::uint64_t a_id);
		/**
		 * @brief a_time is in source seconds; 0 means unknown, and the key leaves. a_stride is the floats a point: each point's first three are a position,
		 * for the jump test.
		 */
		void Feed(std::uint64_t a_key, Clock a_clock, double a_time, std::span<const float> a_value, std::uint32_t a_stride = 3);
		/** @brief Keys not fed since Begin leave. */
		void EndFeed();

		/** @brief a_key's value at this render's presentation time. False when nothing is blended: the caller keeps its newest value. */
		bool Evaluate(std::uint64_t a_key, std::span<float> a_out);

		/** @brief As of Begin. */
		bool Enabled() const { return frame.enabled; }

	private:
		struct Traits
		{
			std::uint32_t stride = 3;
			static void Lerp(const std::vector<float>& a_a, const std::vector<float>& a_b, float a_t, std::vector<float>& a_out);
			bool Discontinuous(const std::vector<float>& a_a, const std::vector<float>& a_b) const;
		};
		struct Entry
		{
			Clock clock = Clock::Main;
			std::uint32_t width = 0;
			std::uint64_t fed = 0;  // the sample set that last fed it
			Presented<std::vector<float>, Traits> samples;
		};

		ankerl::unordered_dense::map<std::uint64_t, Entry> entries;
		PresentationClock::Frame frame{};
		std::uint64_t epoch = 0;
		std::uint64_t lastSet = ~0ull;  // the capture fed last
		std::uint64_t sets = 0;
		bool feeding = false;
		std::vector<float> scratch;
	};
}
