#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <type_traits>

/** @brief Small helpers for diagnostic counters and timings. */
namespace Util
{
	/** @brief steady_clock (QPC) nanoseconds since its epoch. */
	inline std::uint64_t SteadyNowNs() noexcept
	{
		return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	/** @brief Raises a_max to a_value when a_value is larger. Relaxed; any thread. */
	template <class T>
	void AtomicMax(std::atomic<T>& a_max, std::type_identity_t<T> a_value) noexcept
	{
		for (auto most = a_max.load(std::memory_order_relaxed); a_value > most && !a_max.compare_exchange_weak(most, a_value, std::memory_order_relaxed);) {}
	}
}
