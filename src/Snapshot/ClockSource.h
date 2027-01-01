#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Snapshot::PresentationClock
{
	/** @brief Maps one source's time to wall time from arrivals (PresentationClock.h). Render owner. */
	struct Source
	{
		// A gap longer than this between two samples (a hitch, a pause the events missed) re-anchors the clock.
		static constexpr double kGap = 0.25;
		// The period's bounds: 1000 to 10 samples a second.
		static constexpr double kMinPeriod = 0.001, kMaxPeriod = 0.1;
		// How fast the offset follows arrivals, and how fast the jitter margin forgets a late sample (per sample).
		static constexpr double kOffsetGain = 0.05, kMarginDecay = 0.97;
		// D rises fast (a late sample would stall the blend) and falls slowly (per render).
		static constexpr double kDelayRise = 0.25, kDelayFall = 0.02;
		// A floor on the margin: the capture-to-publish and publish-to-adopt hop.
		static constexpr double kMinMargin = 0.0005;

		bool have = false;
		double newest = 0.0, previous = 0.0;  // source times of the last two samples
		double offset = 0.0;                  // wall = source + offset
		double period = 1.0 / 60.0;
		double margin = kMinMargin;
		double delay = 1.0 / 60.0 + kMinMargin;
		bool settle = true;  // the next render takes the target delay at once
		std::uint64_t samples = 0, anchors = 0, lateRenders = 0;

		double Target() const { return period + (std::min)(margin, period); }

		void Reset()
		{
			have = false;
			settle = true;
		}

		/** @brief a_source seconds, arrived at a_arrival (wall seconds), a_steps source steps after the last one. */
		void Feed(double a_source, double a_arrival, std::uint64_t a_steps)
		{
			if (have && a_source <= newest)
				return;
			++samples;
			const double lateness = a_arrival - (a_source + offset);
			if (!have || a_source - newest > kGap * (std::max<std::uint64_t>)(a_steps, 1) || std::abs(lateness) > kGap) {
				offset = a_arrival - a_source;
				previous = newest = a_source;
				have = true;
				settle = true;
				++anchors;
				return;
			}
			const double step = (a_source - newest) / static_cast<double>((std::max<std::uint64_t>)(a_steps, 1));
			period += (std::clamp(step, kMinPeriod, kMaxPeriod) - period) * 0.1;
			offset += lateness * kOffsetGain;
			margin = (std::max)({ lateness - lateness * kOffsetGain, margin * kMarginDecay, kMinMargin });
			previous = newest;
			newest = a_source;
		}

		void Ease()
		{
			const double target = Target();
			if (settle) {
				delay = target;
				settle = false;
			} else
				delay += (target - delay) * (target > delay ? kDelayRise : kDelayFall);
		}
	};
}
