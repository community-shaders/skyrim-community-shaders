#include "Utils/Clocks.h"

#include <algorithm>
#include <intrin.h>

namespace Util
{
	namespace
	{
		// Both counters when the plugin was loaded.
		const std::int64_t g_loadTicks = ClockTicks();
		const std::uint64_t g_loadTsc = __rdtsc();
	}

	double CyclesToMs(std::int64_t a_cycles) noexcept
	{
		// Thread cycles count at the time stamp counter's rate, which is constant. The first call comes long enough after the load to
		// measure it well.
		static const double msPerCycle = TicksToMs(ClockTicks() - g_loadTicks) / static_cast<double>(__rdtsc() - g_loadTsc);
		return static_cast<double>(a_cycles) * msPerCycle;
	}

	void SleepUntil(std::chrono::steady_clock::time_point a_deadline)
	{
		using clock = std::chrono::steady_clock;
		// The timer may wake late by about a millisecond, more under Wine, so the last one is spun.
		constexpr auto kSpin = std::chrono::milliseconds(1);
		if (const auto left = a_deadline - clock::now(); left > kSpin) {
			// One per thread: a timer holds one due time.
			thread_local const winrt::handle timer{ ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) };
			LARGE_INTEGER due{};  // relative, in 100 ns units
			due.QuadPart = -(std::max<LONGLONG>)(1, std::chrono::duration_cast<std::chrono::nanoseconds>(left - kSpin).count() / 100);
			if (timer && ::SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE))
				::WaitForSingleObject(timer.get(), INFINITE);
		}
		while (clock::now() < a_deadline)
			YieldProcessor();
	}
}
