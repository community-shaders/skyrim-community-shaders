#pragma once

#include <cstdint>

namespace RenderGraph
{
	/** @brief A buffer view as a shader reads it, in a 64-bit device address's place: the heap slot of the raw SRV (the raw UAV is the next
	*  one) and a byte offset. Slot 0 is null. */
	struct BufferRef
	{
		std::uint32_t viewSlot = 0;
		std::uint32_t byteOffset = 0;

		explicit operator bool() const noexcept { return viewSlot != 0; }
		bool operator==(const BufferRef&) const noexcept = default;
		/** @brief A null ref stays null. */
		BufferRef operator+(std::uint64_t a_bytes) const noexcept
		{
			return viewSlot ? BufferRef{ viewSlot, static_cast<std::uint32_t>(byteOffset + a_bytes) } : *this;
		}
		BufferRef& operator+=(std::uint64_t a_bytes) noexcept { return *this = *this + a_bytes; }
		/** @brief As a record's 64-bit field holds it. */
		std::uint64_t Bits() const noexcept { return std::uint64_t(viewSlot) | (std::uint64_t(byteOffset) << 32); }
	};
	static_assert(sizeof(BufferRef) == 8);
}
