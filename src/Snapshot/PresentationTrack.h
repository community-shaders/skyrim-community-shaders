#pragma once

#include "Snapshot/PresentationClock.h"
#include "Snapshot/Presented.h"

#include <cstdint>
#include <span>
#include <vector>

namespace Snapshot
{
	/**
	* @brief Keyed values blended to presentation time on the render side (presentation interpolation, phase 4): Light Limit Fix's
	* captured lights, Grass Collision's bodies. Each key is a Snapshot::Presented. The rules are the rows' (DCLF FrameValues'
	* BlendDrawn), so a light or a body and the row it rides on blend with the same pair and alpha:
	* - Each key holds up to three timed samples on its clock (Main or Lane). A same-time sample replaces the newest.
	* - A render takes the pair whose start is at or before the clock's presentation time and lerps it element-wise by Frame::Alpha.
	* - A point that moved more than 1024 units between two samples, a changed width or clock, or a time going back starts the key
	*   again from the new sample (it draws the newest).
	* - An epoch change (a cut, a teleport, a load, a pause) keeps only each key's newest sample.
	* - A key not fed by the newest sample set leaves.
	* Render owner. A frame with Motion Interpolation off (Frame::enabled false) holds nothing.
	*/
	class PresentationTrack
	{
	public:
		using Clock = PresentationClock::Clock;

		/**
		* @brief Once a render or more, before Evaluate: takes the render's presentation values (PresentationClock::Current, after the
		* frame camera's take). An epoch change collapses every key to its newest sample; a frame with interpolation off drops every key.
		* Calling it again in the same render is harmless.
		*/
		void BeginRender(const PresentationClock::Frame& a_frame);

		/**
		* @brief Starts the sample set of capture a_id. False when a_id was the last set fed, or the render's frame has interpolation off:
		* the caller skips feeding.
		*/
		bool BeginFeed(std::uint64_t a_id);
		/**
		* @brief a_key's sample at a_time on a_clock (source seconds; 0 means unknown, and the key leaves). a_stride is the floats a point:
		* each point's first three are a position, for the jump test.
		*/
		void Feed(std::uint64_t a_key, Clock a_clock, double a_time, std::span<const float> a_value, std::uint32_t a_stride = 3);
		/** @brief Ends the set BeginFeed started: keys it did not feed leave. */
		void EndFeed();

		/**
		* @brief a_key's value at this render's presentation time into a_out (the key's width). False when there is no blend for it (no
		* key, one sample, a width mismatch, an inactive frame, or the pair at its newest sample): the caller keeps its newest value.
		*/
		bool Evaluate(std::uint64_t a_key, std::span<float> a_out);

		/** @brief Drops every key. */
		void Clear();

		/** @brief Keys held, and Evaluate calls that blended since the last take (for a stats line). */
		std::size_t Size() const { return entries.size(); }
		std::uint64_t TakeBlended() { return std::exchange(blended, 0); }

	private:
		/** @brief A key's values: element-wise lerp; a point (the first three floats of each stride) that moved more than 1024 units breaks. */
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
		std::uint64_t lastSet = 0, sets = 0;
		bool feeding = false;
		std::uint64_t blended = 0;
		std::vector<float> scratch;
	};
}
