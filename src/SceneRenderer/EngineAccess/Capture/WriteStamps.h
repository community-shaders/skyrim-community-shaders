#pragma once

// Which engine objects a hook wrote since a reader looked, with no lock and no list of readers. No engine types: the CPU tests compile it.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace SceneRenderer
{
	/**
	 * @brief A counter per hashed key that every write hook moves. A reader copies a key's counters before it reads the object's fields and
	 * compares them later: unmoved counters mean no hooked write landed on the object in between.
	 *
	 * Any number of readers can hold one key, since a reader leaves nothing behind for the hook to find.
	 *
	 * A hook stores the field, then marks, then takes its sequence number. Two orders make that enough:
	 * - If Of sees a mark, its acquire load also sees the store before that mark, so the fields read next are new. If it does not see it,
	 *   Moved reports it later.
	 * - A write numbered below the reader's own number marked before it took its number. Both numbers come from one atomic, so a reader
	 *   that asks Moved after taking its number sees that mark. A write numbered above it is replayed over the reader's copy.
	 *
	 * Marking is always a locked add, even with no reader. A plain test for readers would let the hook's store wait in the store buffer past
	 * the test, so the hook could find no reader while the reader finds the old field.
	 *
	 * Two keys may share a counter. Each has two, and Moved wants both, so a false answer needs two collisions. It is only ever a false
	 * "moved", which costs a capture.
	 */
	template <std::size_t SlotBits = 20>
	class WriteStamps
	{
	public:
		struct Stamp
		{
			std::uint32_t first = 0, second = 0;
		};

		/** @brief Any thread. After the engine's store and before the write takes its sequence number. */
		void Mark(const void* a_key) noexcept
		{
			const auto at = SlotsOf(a_key);
			slots[at.first].fetch_add(1, std::memory_order_acq_rel);
			slots[at.second].fetch_add(1, std::memory_order_acq_rel);
		}

		/** @brief Any thread. Before the first read of a_key's fields. */
		Stamp Of(const void* a_key) const noexcept
		{
			const auto at = SlotsOf(a_key);
			return { slots[at.first].load(std::memory_order_acquire), slots[at.second].load(std::memory_order_acquire) };
		}

		/** @brief Any thread. Whether a_key was marked since a_stamp was taken. Ask after taking the number the answer is for. */
		bool Moved(const void* a_key, const Stamp& a_stamp) const noexcept
		{
			const auto now = Of(a_key);
			return now.first != a_stamp.first && now.second != a_stamp.second;
		}

	private:
		static constexpr std::size_t kSlots = std::size_t{ 1 } << SlotBits;
		struct Slots
		{
			std::size_t first, second;
		};
		static Slots SlotsOf(const void* a_key) noexcept
		{
			// The product's high half mixes every bit of the address. The low half is the second hash.
			const std::uint64_t product = (reinterpret_cast<std::uintptr_t>(a_key) >> 4) * 0x9E3779B97F4A7C15ull;
			const std::size_t first = static_cast<std::size_t>(product >> (64 - SlotBits));
			std::size_t second = static_cast<std::size_t>(product >> (64 - 2 * SlotBits)) & (kSlots - 1);
			// One counter for both would be moved by any one collision.
			second ^= second == first ? 1u : 0u;
			return { first, second };
		}

		std::array<std::atomic<std::uint32_t>, kSlots> slots{};
	};
}
