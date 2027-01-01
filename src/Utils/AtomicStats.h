#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace Util
{
	/** @brief Raises a_max to a_value when a_value is larger. Relaxed; any thread. */
	template <class T>
	void AtomicMax(std::atomic<T>& a_max, std::type_identity_t<T> a_value) noexcept
	{
		for (auto most = a_max.load(std::memory_order_relaxed); a_value > most && !a_max.compare_exchange_weak(most, a_value, std::memory_order_relaxed);) {}
	}
}
