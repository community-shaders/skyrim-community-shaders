// A presentation clock's source (Snapshot/ClockSource.h), fed with even, late, skipped and missing samples.
#include "Check.h"
#include "Snapshot/ClockSource.h"

#include <cmath>

using Snapshot::PresentationClock::Source;

namespace
{
	constexpr double kStep = 1.0 / 120.0;
	constexpr double kHop = 0.002;  // from a sample's time to its arrival

	bool Near(double a_value, double a_expected, double a_within) { return std::abs(a_value - a_expected) <= a_within; }

	/** Feeds a_count even samples after a_time and returns the last one's time. */
	double FeedEven(Source& a_source, double a_time, int a_count)
	{
		for (int i = 0; i < a_count; ++i) {
			a_time += kStep;
			a_source.Feed(a_time, a_time + kHop, 1);
			a_source.Ease();
		}
		return a_time;
	}

	/** The time shown stays between the last two samples, and never runs back. */
	void EvenSamples()
	{
		Source source;
		double time = FeedEven(source, 100.0, 1000);
		Require(source.anchors == 1, "even samples anchor the clock once");
		Require(Near(source.period, kStep, 1e-6), "the period is the samples'");
		Require(Near(source.delay, kStep + Source::kMinMargin, 1e-4), "the delay settles at one period and the smallest margin");
		double shown = 0.0;
		for (int i = 0; i < 100; ++i) {
			time = FeedEven(source, time, 1);
			for (int render = 0; render < 4; ++render) {
				source.Ease();
				const double present = time + kHop + kStep * render / 4.0 - source.delay - source.offset;
				Require(present >= shown, "the time shown runs back");
				Require(present <= source.newest && present >= source.previous - 2.0 * Source::kMinMargin, "the time shown is not between the last two samples");
				shown = present;
			}
		}
	}

	void LateSample()
	{
		Source source;
		double time = FeedEven(source, 100.0, 1000);
		const double before = source.delay;
		time += kStep;
		source.Feed(time, time + kHop + 0.005, 1);
		for (int i = 0; i < 20; ++i)
			source.Ease();
		Require(source.anchors == 1, "a late sample does not anchor the clock again");
		Require(source.delay > before + 0.003, "a late sample raises the delay soon");
		FeedEven(source, time, 2000);
		Require(Near(source.delay, before, 1e-4), "the delay falls back once samples come in time");
	}

	void SkippedSnapshots()
	{
		Source source;
		double time = FeedEven(source, 100.0, 1000);
		const double before = source.period;
		// The render side adopted every third one.
		for (int i = 0; i < 50; ++i) {
			time += 3.0 * kStep;
			source.Feed(time, time + kHop, 3);
		}
		Require(Near(source.period, before, 1e-6), "skipped samples change the period");
	}

	void Gaps()
	{
		Source source;
		double time = FeedEven(source, 100.0, 1000);
		const auto samples = source.samples;
		source.Feed(time, time + 1.0, 1);
		source.Feed(time - kStep, time + 1.0, 1);
		Require(source.samples == samples && source.newest == time, "a sample that is not newer counts");
		time += 1.0;
		source.Feed(time, time + kHop, 1);
		Require(source.anchors == 2 && source.previous == source.newest, "a long gap starts the clock again");
		source.Reset();
		source.Feed(time + kStep, time + kStep + 0.010, 1);
		source.Ease();
		Require(source.anchors == 3 && Near(source.offset, 0.010, 1e-9) && source.delay == source.Target(), "a reset takes the next sample's arrival and the target delay at once");
	}
}

int main()
{
	EvenSamples();
	LateSample();
	SkippedSnapshots();
	Gaps();
}
