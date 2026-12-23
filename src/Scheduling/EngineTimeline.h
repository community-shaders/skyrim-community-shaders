#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// The arithmetic behind the engine trace's report: intervals only, nothing of the game (tests/EngineWaits).

namespace Scheduling::EngineTimeline
{
	inline constexpr std::size_t kNone = static_cast<std::size_t>(-1);

	/** @brief A point on a thread's time: the clock and the thread's cycles then. */
	struct Point
	{
		std::int64_t time = 0;
		std::uint64_t cycles = 0;
	};
	struct Span
	{
		Point start, end;
	};

	/**
	* @brief Cuts one thread's time between the first and the last of a_cuts into pieces, each owned by the innermost span open then.
	*
	* a_emit(interval, span or kNone, start, end) is called in the order of time, and the pieces of an interval add up to it exactly.
	* a_cuts must rise. A span that ends after the one around it is cut there.
	*/
	template <class F>
	void Flatten(std::span<const Span> a_spans, std::span<const Point> a_cuts, F&& a_emit)
	{
		if (a_cuts.size() < 2)
			return;
		std::vector<std::size_t> order(a_spans.size());
		for (std::size_t i = 0; i < order.size(); ++i)
			order[i] = i;
		// Outer first. Of two equal ones the later row is the outer: a span's row is written when it ends.
		std::ranges::sort(order, [&](std::size_t a, std::size_t b) {
			const auto &left = a_spans[a], &right = a_spans[b];
			if (left.start.time != right.start.time)
				return left.start.time < right.start.time;
			if (left.end.time != right.end.time)
				return left.end.time > right.end.time;
			return a > b;
		});
		std::size_t interval = 0;
		auto at = a_cuts.front();
		const auto advance = [&](const Point& a_to, std::size_t a_span) {
			while (interval + 1 < a_cuts.size() && at.time < a_to.time) {
				const auto& cut = a_cuts[interval + 1];
				const auto& to = cut.time <= a_to.time ? cut : a_to;
				a_emit(interval, a_span, at, to);
				at = to;
				if (at.time >= cut.time)
					++interval;
			}
		};
		std::vector<std::size_t> open;
		const auto owner = [&] { return open.empty() ? kNone : open.back(); };
		const auto closeUntil = [&](std::int64_t a_time) {
			while (!open.empty() && a_spans[open.back()].end.time <= a_time) {
				advance(a_spans[open.back()].end, open.back());
				open.pop_back();
			}
		};
		for (const auto index : order) {
			closeUntil(a_spans[index].start.time);
			advance(a_spans[index].start, owner());
			open.push_back(index);
		}
		while (!open.empty()) {
			advance(a_spans[open.back()].end, open.back());
			open.pop_back();
		}
		advance(a_cuts.back(), kNone);
	}

	struct Run
	{
		std::int64_t start = 0, end = 0;  // start < end
	};

	/** @brief What a piece of a chain is when it is no run's. */
	inline constexpr std::size_t kWakeUp = static_cast<std::size_t>(-2);   // from the last run's end to the end of the wait
	inline constexpr std::size_t kBetween = static_cast<std::size_t>(-3);  // between two runs, or before the first

	/**
	* @brief What held a wait from a_from to a_to, read backwards: the run that ended last, then the one that ended last before that began, and
	* so on. a_emit(run, kWakeUp or kBetween, length), and the lengths add up to the wait. a_runs is sorted by its end.
	*/
	template <class F>
	void Chain(std::span<const Run> a_runs, std::int64_t a_from, std::int64_t a_to, F&& a_emit)
	{
		auto gap = kWakeUp;
		for (auto at = a_to; at > a_from;) {
			const auto after = std::ranges::upper_bound(a_runs, at, {}, &Run::end);
			const auto index = static_cast<std::size_t>(after - a_runs.begin());
			if (!index || a_runs[index - 1].end <= a_from) {
				a_emit(gap, at - a_from);
				return;
			}
			const auto& run = a_runs[index - 1];
			if (run.end < at)
				a_emit(gap, at - run.end);
			const auto start = std::max(run.start, a_from);
			a_emit(index - 1, run.end - start);
			at = start;
			gap = kBetween;
		}
	}

	/** @brief The part of a_start to a_end that lies in a_from to a_to. */
	inline std::int64_t Overlap(std::int64_t a_start, std::int64_t a_end, std::int64_t a_from, std::int64_t a_to)
	{
		return std::max<std::int64_t>(0, std::min(a_end, a_to) - std::max(a_start, a_from));
	}

	/** @brief The place of a share (0.95) in a_count sorted values. */
	inline std::size_t Rank(std::size_t a_count, double a_share)
	{
		return a_count ? std::min(a_count - 1, static_cast<std::size_t>(a_share * static_cast<double>(a_count))) : 0;
	}
}
