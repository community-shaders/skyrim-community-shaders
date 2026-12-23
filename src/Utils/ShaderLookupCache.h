#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace Util
{
	/**
	 * @brief Direct-mapped, lock-free lookup cache for pointers owned by a mutex-guarded map.
	 *
	 * One instance per thread. An entry is valid only while its stored epoch equals the owner's
	 * current epoch, so the owner bumps the epoch under its lock on every insert, replace or
	 * erase and a lookup that starts after the bump never sees an older entry.
	 */
	template <typename T, size_t Slots = 512>
	class ShaderLookupCache
	{
		static_assert(Slots > 0 && (Slots & (Slots - 1)) == 0, "Slots must be a power of two");

	public:
		[[nodiscard]] T* Find(uint32_t a_type, uint32_t a_descriptor, uint64_t a_epoch) const
		{
			const auto& slot = slots[Index(a_type, a_descriptor)];
			if (slot.pointer && slot.epoch == a_epoch && slot.descriptor == a_descriptor && slot.type == a_type)
				return slot.pointer;
			return nullptr;
		}

		void Store(uint32_t a_type, uint32_t a_descriptor, uint64_t a_epoch, T* a_pointer)
		{
			slots[Index(a_type, a_descriptor)] = { a_pointer, a_epoch, a_descriptor, a_type };
		}

	private:
		struct Slot
		{
			T* pointer = nullptr;
			uint64_t epoch = 0;
			uint32_t descriptor = 0;
			uint32_t type = 0;
		};

		static constexpr size_t Index(uint32_t a_type, uint32_t a_descriptor)
		{
			constexpr uint32_t kGoldenRatio = 0x9E3779B9u;
			return static_cast<size_t>(((a_descriptor ^ (a_type * kGoldenRatio)) * kGoldenRatio) >> 16) & (Slots - 1);
		}

		std::array<Slot, Slots> slots{};
	};
}
