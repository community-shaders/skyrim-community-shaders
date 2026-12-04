#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

/**
* @brief Values shown at presentation time (presentation interpolation; docs/development/plans/presinterp.md).
*
* One rule, written once: a value holds a few timed samples on one time axis (a presentation clock's source seconds, or game time).
* A render takes the pair whose start is at or before its presentation time and blends it by the factor the time gives. The factor is
* clamped to [0, 1], so nothing is extrapolated past the newest sample. A value a break separates from its last sample starts again
* from the new one, and so draws the newest.
*/
namespace Snapshot
{
	/**
	* @brief The pair rule: the index of the first sample of the pair a_present falls in. a_times ascend; a_count is at least 2. Before
	* the oldest sample it is the oldest pair; past the newest it is the newest pair.
	*/
	inline std::size_t PairStart(const double* a_times, std::size_t a_count, double a_present)
	{
		std::size_t i = 0;
		while (i + 2 < a_count && a_times[i + 1] <= a_present)
			++i;
		return i;
	}

	/** @brief The blend factor of a_present between a_from and a_to, clamped to [0, 1]. 1 when a_to is not after a_from. */
	inline float PairAlpha(double a_present, double a_from, double a_to)
	{
		if (!(a_to > a_from))
			return 1.0f;
		return static_cast<float>(std::clamp((a_present - a_from) / (a_to - a_from), 0.0, 1.0));
	}

	/** @brief Default traits: a component-wise lerp, and no break. */
	template <class T>
	struct LerpTraits
	{
		static void Lerp(const T& a_a, const T& a_b, float a_t, T& a_out) { a_out = a_a + (a_b - a_a) * a_t; }
		static bool Discontinuous(const T&, const T&) { return false; }
	};

	/**
	* @brief A clock value (a timer that only runs forward): lerped; a step back is a break (the clock was reset).
	*/
	struct ClockTraits
	{
		static void Lerp(double a_a, double a_b, float a_t, double& a_out) { a_out = a_a + (a_b - a_a) * static_cast<double>(a_t); }
		static bool Discontinuous(double a_a, double a_b) { return a_b < a_a; }
	};

	/**
	* @brief A value with a period of 1 (a texture offset that wraps): lerped the short way round, kept in the newest sample's turn.
	*/
	struct WrappedTraits
	{
		static void Lerp(float a_a, float a_b, float a_t, float& a_out)
		{
			const float d = a_b - a_a;
			a_out = a_b - (d - std::round(d)) * (1.0f - a_t);
		}
		static bool Discontinuous(float, float) { return false; }
	};

	/**
	* @brief A value shown at presentation time: up to N timed samples, oldest first, and the value the last render drew (the previous
	* value of motion vectors). Traits give Lerp(a, b, t, out) and Discontinuous(a, b). A Traits object is held, so traits can carry
	* state (a width, a stride). Owned by one thread.
	*/
	template <class T, class Traits = LerpTraits<T>, std::size_t N = 3>
	class Presented
	{
		static_assert(N >= 2);

	public:
		Presented() = default;
		explicit Presented(Traits a_traits) :
			traits(std::move(a_traits)) {}

		/**
		* @brief Adds a sample at a_time. The same time again replaces the newest (a later capture republished it). A time before the
		* newest, or a value the traits call discontinuous from the newest, starts again from this sample. The oldest goes when full.
		*/
		void Push(double a_time, const T& a_value)
		{
			if (count) {
				const double newest = time[count - 1];
				if (a_time == newest) {
					value[count - 1] = a_value;
					return;
				}
				if (a_time < newest || traits.Discontinuous(value[count - 1], a_value))
					count = 0;
			}
			if (count == N)
				Drop(1);
			time[count] = a_time;
			value[count] = a_value;
			++count;
		}

		/**
		* @brief The value at a_present into a_out. Samples before the pair a_present falls in go. Inactive (a_active false) or with one
		* sample, the newest. Returns true when a_out is the newest sample's value, false when it is a blend or there are no samples
		* (a_out untouched then; Count() tells them apart). a_alpha, when given, gets the pair's factor (1 for the newest).
		*/
		bool Evaluate(double a_present, bool a_active, T& a_out, float* a_alpha = nullptr)
		{
			if (a_alpha)
				*a_alpha = 1.0f;
			if (!count)
				return false;
			if (count < 2 || !a_active) {
				a_out = value[count - 1];
				return true;
			}
			if (const std::size_t i = PairStart(time.data(), count, a_present))
				Drop(i);
			const float alpha = PairAlpha(a_present, time[0], time[1]);
			if (a_alpha)
				*a_alpha = alpha;
			if (alpha >= 1.0f && count == 2) {
				a_out = value[1];
				return true;
			}
			traits.Lerp(value[0], value[1], alpha, a_out);
			return false;
		}

		/** @brief Keeps only the newest sample: a reset draws it from here. */
		void Collapse()
		{
			if (count > 1)
				Drop(count - 1);
		}

		void Clear()
		{
			count = 0;
			haveDrawn = false;
		}

		std::size_t Count() const { return count; }
		double NewestTime() const { return count ? time[count - 1] : 0.0; }
		const T& Newest() const { return value[count - 1]; }
		const T& Sample(std::size_t a_index) const { return value[a_index]; }
		double Time(std::size_t a_index) const { return time[a_index]; }

		/** @brief The value the last render drew: what motion vectors take as previous. */
		bool HasDrawn() const { return haveDrawn; }
		const T& Drawn() const { return drawn; }
		/** @brief Records what this render drew; returns the previous drawn value (a_value itself the first time). */
		T Draw(const T& a_value)
		{
			T previous = haveDrawn ? drawn : a_value;
			drawn = a_value;
			haveDrawn = true;
			return previous;
		}

		Traits traits{};

	private:
		void Drop(std::size_t a_first)
		{
			const std::size_t keep = count - a_first;
			// Swapped, not moved: a slot keeps its storage (a vector's capacity) for the next push.
			for (std::size_t k = 0; k < keep; ++k) {
				time[k] = time[k + a_first];
				std::swap(value[k], value[k + a_first]);
			}
			count = keep;
		}

		std::array<double, N> time{};
		std::array<T, N> value{};
		std::size_t count = 0;
		T drawn{};
		bool haveDrawn = false;
	};
}
