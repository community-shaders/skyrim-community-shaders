#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Util
{
	/** @brief Mixes value into signature, boost::hash_combine style. Don't store the result. */
	inline void CombineHash(std::size_t& signature, std::size_t value) noexcept
	{
		signature ^= value + 0x9E3779B9u + (signature << 6) + (signature >> 2);
	}

	/**
	 * @brief A 64-bit FNV-1a hash. Mix folds in one whole word per step, Bytes one byte, which gives other values for the same data.
	 * Some results are on disk, in Unified Water's cache for one, so what it returns must never change.
	 */
	struct Fnv1a
	{
		static constexpr std::uint64_t kOffset = 0xcbf29ce484222325ull;
		static constexpr std::uint64_t kPrime = 0x100000001b3ull;

		std::uint64_t value = kOffset;

		constexpr Fnv1a& Mix(std::uint64_t a_value) noexcept
		{
			value = (value ^ a_value) * kPrime;
			return *this;
		}

		Fnv1a& Mix(const void* a_pointer) noexcept
		{
			return Mix(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer)));
		}

		Fnv1a& Bytes(const void* a_data, std::size_t a_size) noexcept
		{
			const auto* bytes = static_cast<const unsigned char*>(a_data);
			for (std::size_t i = 0; i < a_size; ++i)
				Mix(static_cast<std::uint64_t>(bytes[i]));
			return *this;
		}

		constexpr Fnv1a& Bytes(std::string_view a_text) noexcept
		{
			for (const char c : a_text)
				Mix(static_cast<std::uint64_t>(static_cast<unsigned char>(c)));
			return *this;
		}

		constexpr std::uint64_t Value() const noexcept { return value; }
	};

	/** @brief The 32-bit FNV-1a hash. Same rules as Fnv1a. */
	struct Fnv1a32
	{
		static constexpr std::uint32_t kOffset = 2166136261u;
		static constexpr std::uint32_t kPrime = 16777619u;

		std::uint32_t value = kOffset;

		constexpr Fnv1a32& Mix(std::uint32_t a_value) noexcept
		{
			value = (value ^ a_value) * kPrime;
			return *this;
		}

		Fnv1a32& Bytes(const void* a_data, std::size_t a_size) noexcept
		{
			const auto* bytes = static_cast<const unsigned char*>(a_data);
			for (std::size_t i = 0; i < a_size; ++i)
				Mix(static_cast<std::uint32_t>(bytes[i]));
			return *this;
		}

		constexpr Fnv1a32& Bytes(std::string_view a_text) noexcept
		{
			for (const char c : a_text)
				Mix(static_cast<std::uint32_t>(static_cast<unsigned char>(c)));
			return *this;
		}

		constexpr std::uint32_t Value() const noexcept { return value; }
	};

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
