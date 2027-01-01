#pragma once

#include <concepts>
#include <cstdint>

namespace Util
{
	/** @brief a_value rounded up to a multiple of a_alignment (any alignment above zero, not only powers of two). The result must fit in T. */
	template <std::unsigned_integral T>
	constexpr T AlignUp(T a_value, T a_alignment) noexcept
	{
		const T over = a_value % a_alignment;
		return over ? static_cast<T>(a_value + (a_alignment - over)) : a_value;
	}
}
