#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

/** @brief Values shown at presentation time. A render blends the pair of samples its presentation time falls in, and never extrapolates past the newest. */
namespace Snapshot
{
	/** @brief The first sample of the pair a_present falls in, or of the pair nearest to it. a_times ascend; a_count is at least 2. */
	inline std::size_t PairStart(const double* a_times, std::size_t a_count, double a_present)
	{
		std::size_t i = 0;
		while (i + 2 < a_count && a_times[i + 1] <= a_present)
			++i;
		return i;
	}

	/** @brief Clamped to [0, 1]. 1 when a_to is not after a_from. */
	inline float PairAlpha(double a_present, double a_from, double a_to)
	{
		if (!(a_to > a_from))
			return 1.0f;
		return static_cast<float>(std::clamp((a_present - a_from) / (a_to - a_from), 0.0, 1.0));
	}

	template <class T>
	struct LerpTraits
	{
		static void Lerp(const T& a_a, const T& a_b, float a_t, T& a_out) { a_out = a_a + (a_b - a_a) * a_t; }
		static bool Discontinuous(const T&, const T&) { return false; }
	};

	/** @brief A step back is a break: the clock was reset. */
	struct ClockTraits
	{
		static void Lerp(double a_a, double a_b, float a_t, double& a_out) { a_out = a_a + (a_b - a_a) * static_cast<double>(a_t); }
		static bool Discontinuous(double a_a, double a_b) { return a_b < a_a; }
	};

	/** @brief A value with a period of 1 (a texture offset that wraps), lerped the short way round, in the newest sample's turn. */
	struct WrappedTraits
	{
		static void Lerp(float a_a, float a_b, float a_t, float& a_out)
		{
			const float d = a_b - a_a;
			a_out = a_b - (d - std::round(d)) * (1.0f - a_t);
		}
		static bool Discontinuous(float, float) { return false; }
	};

	/** @brief Up to N timed samples, oldest first. A Traits object is held, so traits can carry state (a width, a stride). Owned by one thread. */
	template <class T, class Traits = LerpTraits<T>, std::size_t N = 3>
	class Presented
	{
		static_assert(N >= 2);

	public:
		/** @brief The same time again replaces the newest sample. A time before it, or a value discontinuous from it, starts again from this one. */
		void Push(double a_time, const T& a_value)
		{
			// A replacement is compared with the sample before the one it replaces, since a break can arrive this way too.
			if (count && a_time == time[count - 1])
				--count;
			if (count && (a_time < time[count - 1] || traits.Discontinuous(value[count - 1], a_value)))
				count = 0;
			if (count == N)
				Drop(1);
			time[count] = a_time;
			value[count] = a_value;
			++count;
		}

		/**
		 * @brief The value at a_present, or the newest one when not a_active. Older samples than the pair's go. True for the newest sample's value, false
		 * for a blend or without samples (a_out is untouched then). a_alpha gets the pair's factor, 1 for the newest.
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

		/** @brief Keeps only the newest sample. */
		void Collapse()
		{
			if (count > 1)
				Drop(count - 1);
		}

		void Clear() { count = 0; }

		std::size_t Count() const { return count; }
		const T& Newest() const { return value[count - 1]; }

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
	};
}
