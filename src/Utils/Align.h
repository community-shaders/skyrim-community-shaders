#pragma once

#include <concepts>
#include <cstdint>

namespace Util
{
	/** @brief a_value rounded up to a multiple of a_alignment (any alignment above zero, not only powers of two). */
	template <std::unsigned_integral T>
	constexpr T AlignUp(T a_value, T a_alignment) noexcept
	{
		return (a_value + a_alignment - 1) / a_alignment * a_alignment;
	}
}
