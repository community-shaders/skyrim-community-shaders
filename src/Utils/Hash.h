#pragma once

#include <cstddef>
#include <cstdint>

namespace Util
{
	/** @brief Mixes value into signature, boost::hash_combine style. */
	inline void CombineHash(std::size_t& signature, std::size_t value) noexcept
	{
		signature ^= value + 0x9E3779B9u + (signature << 6) + (signature >> 2);
	}

	/** @brief Repeatable random number from 0 to 1 for a seed and a salt, e.g. one roll per in-game day. */
	inline float Random01(std::uint32_t seed, std::uint32_t salt = 0) noexcept
	{
		std::uint32_t x = seed * 747796405u + salt * 2891336453u;
		x ^= x >> 16;
		x *= 0x7feb352du;
		x ^= x >> 15;
		x *= 0x846ca68bu;
		x ^= x >> 16;
		return static_cast<float>(x & 0xFFFFFF) / static_cast<float>(0x1000000);
	}
}
