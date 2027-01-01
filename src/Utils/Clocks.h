#pragma once

#include <Windows.h>

#include <chrono>
#include <cstdint>

/** @brief The clocks CS times its own work with. Any thread. */
namespace Util
{
	inline std::int64_t ClockNs() noexcept
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	inline std::int64_t ClockTicks() noexcept
	{
		LARGE_INTEGER t{};
		::QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	/** @brief Milliseconds since Windows started, without the time it slept, so a sleep of the PC is not a stall. */
	inline std::uint64_t AwakeMs() noexcept
	{
		ULONGLONG ticks = 0;  // of 100 ns
		::QueryUnbiasedInterruptTime(&ticks);
		return ticks / 10'000;
	}

	/** @brief A span of ClockTicks in milliseconds. */
	inline double TicksToMs(std::int64_t a_ticks) noexcept
	{
		static const double msPerTick = [] {
			LARGE_INTEGER frequency{};
			::QueryPerformanceFrequency(&frequency);
			return 1000.0 / static_cast<double>(frequency.QuadPart);
		}();
		return static_cast<double>(a_ticks) * msPerTick;
	}

	/** @brief Sleeps the calling thread until a_deadline, to the precision of a spin. */
	void SleepUntil(std::chrono::steady_clock::time_point a_deadline);

	inline std::int64_t ThreadCycles() noexcept
	{
		ULONG64 cycles = 0;
		::QueryThreadCycleTime(::GetCurrentThread(), &cycles);
		return static_cast<std::int64_t>(cycles);
	}

	/** @brief A span of a thread's cycles (ThreadCycles) in milliseconds. */
	double CyclesToMs(std::int64_t a_cycles) noexcept;
}
