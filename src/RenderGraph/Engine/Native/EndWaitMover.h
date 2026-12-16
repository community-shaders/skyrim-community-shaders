#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief How long to sleep before a frame so that a frame-rate limiter inside Renderer::End finds it already late.
	 *
	 * Limiters that other plugins put before the Present (SSE Display Tweaks) hold a frame that is already recorded, so what it shows
	 * ages by the wait. The same wait before the frame costs no latency. Nothing here knows the limiter or its rate: it is given the
	 * time from End's entry to CS's Present hook, and moves what reacts.
	 *
	 * That time may also be another plugin's work, which a later start does not shorten. So the sleep grows in trial steps, kept only
	 * when the wait shrinks in answer, and is checked the other way now and then: a shorter sleep must lengthen the wait, or it goes.
	 * Frames that reach the Present without a wait are late, and shorten it at once. A little wait is left on purpose: frame
	 * times vary, and a frame later than the limiter costs frame rate. All times are in milliseconds. One thread.
	 */
	class EndWaitMover
	{
	public:
		/** @brief The sleep before the next frame. */
		double SleepMs() const { return sleep; }

		/** @brief A frame's time from End's entry to the Present hook. */
		void OnFrame(double a_waitMs)
		{
			lateRun = a_waitMs < kLate ? lateRun + 1 : 0;
			if (lateRun >= kLateRun && sleep > 0.0) {
				sleep = (std::max)(0.0, sleep - (std::max)(0.25, 0.1 * sleep));
				trial = 0.0;
				Restart();
				return;
			}
			if (skip) {
				--skip;
				return;
			}
			waits[count++] = a_waitMs;
			if (count < waits.size())
				return;
			const auto middle = waits.begin() + waits.size() / 2;
			std::nth_element(waits.begin(), middle, waits.end());
			const double median = *middle;
			Restart();
			OnWindow(median);
		}

	private:
		static constexpr double kLate = 0.2;     // under this, nothing waited
		static constexpr int kLateRun = 3;       // frame times vary, so single late frames are normal
		static constexpr double kTarget = 0.6;   // the wait a step aims to leave
		static constexpr double kHigh = 1.0;     // over this, a longer sleep is tried
		static constexpr double kLow = 0.4;      // under this, the sleep is trimmed
		static constexpr double kAnswer = 0.4;   // the share of a step the wait must move by
		static constexpr double kMaxSleep = 40.0;
		static constexpr int kMinHold = 10;      // windows before another try after a failed one, doubled up to kMaxHold
		static constexpr int kMaxHold = 160;
		static constexpr int kCheckEvery = 20;   // windows between checks that the sleep still replaces a wait

		void Restart()
		{
			count = 0;
			skip = 2;  // the frames that still ran with the old sleep
		}

		void OnWindow(double a_median)
		{
			if (trial > 0.0) {
				if (before - a_median >= kAnswer * trial)
					hold = kMinHold;
				else {
					sleep = (std::max)(0.0, sleep - trial);
					held = hold;
					hold = (std::min)(kMaxHold, hold * 2);
					failedAt = before;
				}
				trial = 0.0;
				return;
			}
			if (trial < 0.0) {
				if (a_median - before >= kAnswer * -trial)
					sleep -= trial;
				else
					sleep *= 0.5;
				trial = 0.0;
				sinceCheck = 0;
				return;
			}
			if (held) {
				--held;
				if (a_median <= failedAt + 1.0)
					return;
				held = 0;  // a much longer wait than the one that did not react: something else
			}
			++sinceCheck;
			if (a_median > kHigh) {
				if (const double step = std::clamp(0.6 * (a_median - kTarget), 0.3, 4.0); sleep + step <= kMaxSleep)
					Try(a_median, step);
			} else if (a_median < kLow)
				sleep = (std::max)(0.0, sleep - 0.25);
			else if (sinceCheck >= kCheckEvery && sleep > 0.0)
				Try(a_median, -(std::min)(sleep, (std::max)(0.5, 0.25 * sleep)));
		}

		void Try(double a_median, double a_step)
		{
			before = a_median;
			trial = a_step;
			sleep += a_step;
		}

		std::array<double, 24> waits{};
		std::size_t count = 0;
		int skip = 0;
		int lateRun = 0;
		double sleep = 0.0;
		double trial = 0.0;     // the step being tried, negative for a check, 0 for none
		double before = 0.0;    // the median wait before it
		double failedAt = 0.0;  // the median wait a step last failed at
		int hold = kMinHold;
		int held = 0;
		int sinceCheck = 0;
	};
}
