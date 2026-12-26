#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include <intrin.h>

namespace Input
{
	/**
	 * @brief A value with one writer and any number of readers that never block.
	 *
	 * The writer bumps the sequence to odd, stores the words, and bumps it to even. A reader copies the words and retries when the
	 * sequence was odd or changed meanwhile. The words are atomics, so a torn copy is never undefined behaviour, only discarded.
	 */
	template <class T>
	class Seqlock
	{
		static_assert(std::is_trivially_copyable_v<T>);
		static constexpr std::size_t kWords = (sizeof(T) + 7) / 8;

	public:
		/** @brief Publishes a_value. The one writer thread only. */
		void Store(const T& a_value)
		{
			std::array<std::uint64_t, kWords> raw{};
			std::memcpy(raw.data(), &a_value, sizeof(T));
			const auto sequence = sequence_.load(std::memory_order_relaxed);
			sequence_.store(sequence + 1, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_release);
			for (std::size_t i = 0; i < kWords; ++i)
				words_[i].store(raw[i], std::memory_order_relaxed);
			sequence_.store(sequence + 2, std::memory_order_release);
		}

		/** @brief The newest published value. Any thread. */
		T Load() const
		{
			std::array<std::uint64_t, kWords> raw;
			for (;;) {
				const auto before = sequence_.load(std::memory_order_acquire);
				if (before & 1) {
					_mm_pause();
					continue;
				}
				for (std::size_t i = 0; i < kWords; ++i)
					raw[i] = words_[i].load(std::memory_order_relaxed);
				std::atomic_thread_fence(std::memory_order_acquire);
				if (sequence_.load(std::memory_order_relaxed) == before)
					break;
			}
			T value;
			std::memcpy(&value, raw.data(), sizeof(T));
			return value;
		}

	private:
		std::atomic<std::uint64_t> sequence_{ 0 };
		std::array<std::atomic<std::uint64_t>, kWords> words_{};
	};
}
