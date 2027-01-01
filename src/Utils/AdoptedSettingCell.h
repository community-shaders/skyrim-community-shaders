#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace CS
{
	/// The largest value a setting's adopted copy holds. A frame variable carries no more (SettingValue).
	inline constexpr std::size_t kAdoptedSettingCapacity = 32;

	/**
	 * @brief A bound setting's adopted value. The registry owns it and never frees it. One writer at a time, under the registry's lock; any
	 * thread reads without one. A value above 8 bytes is read again when a store came in between, which the render thread, the usual
	 * writer, never sees.
	 */
	class AdoptedSettingCell
	{
	public:
		/** @brief Stores a_size bytes (kAdoptedSettingCapacity or fewer). Under the registry's lock. */
		void Store(const void* a_bytes, std::size_t a_size) noexcept
		{
			std::array<std::uint64_t, kWords> from{};
			std::memcpy(from.data(), a_bytes, a_size);
			if (a_size <= sizeof(std::uint64_t)) {
				words[0].store(from[0], std::memory_order_release);
				return;
			}
			const auto before = sequence.load(std::memory_order_relaxed);
			sequence.store(before + 1, std::memory_order_relaxed);  // odd: a store is under way
			// A reader that sees one of the new words sees the odd number too.
			std::atomic_thread_fence(std::memory_order_release);
			for (std::size_t i = 0; i < kWords; ++i)
				words[i].store(from[i], std::memory_order_relaxed);
			sequence.store(before + 2, std::memory_order_release);
		}

		/** @brief Any thread. Copies the value into a_out. a_size is the size it was stored with. */
		void Load(void* a_out, std::size_t a_size) const noexcept
		{
			std::array<std::uint64_t, kWords> to{};
			if (a_size <= sizeof(std::uint64_t)) {
				to[0] = words[0].load(std::memory_order_acquire);
			} else {
				std::uint32_t before = 0;
				std::uint32_t after = 0;
				do {
					before = sequence.load(std::memory_order_acquire);
					for (std::size_t i = 0; i < kWords; ++i)
						to[i] = words[i].load(std::memory_order_relaxed);
					std::atomic_thread_fence(std::memory_order_acquire);
					after = sequence.load(std::memory_order_relaxed);
				} while ((before & 1) != 0 || before != after);
			}
			std::memcpy(a_out, to.data(), a_size);
		}

	private:
		static constexpr std::size_t kWords = kAdoptedSettingCapacity / sizeof(std::uint64_t);

		std::array<std::atomic<std::uint64_t>, kWords> words{};
		std::atomic<std::uint32_t> sequence{ 0 };
	};
}
