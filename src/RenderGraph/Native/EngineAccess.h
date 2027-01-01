#pragma once

// Raw engine access for the frame driver's passes. Call-site checks are in CodeCheck.h.

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>

namespace RenderGraph::Engine::Native::Access
{
	/** @brief The address of an Address Library id, looked up once: the library's lookup is a binary search over every id. Any thread. */
	inline std::uintptr_t GlobalAddress(REL::RelocationID a_id)
	{
		struct Slot
		{
			std::atomic<std::uint64_t> key{ 0 };
			std::atomic<std::uintptr_t> address{ 0 };
		};
		static constexpr std::size_t kSlots = 256;
		static Slot slots[kSlots];
		static std::mutex insert;
		const std::uint64_t key = a_id.id();
		// Fibonacci hashing, for ids that differ only in their low bits. The top 8 bits are a slot.
		const auto first = static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 56);
		for (std::size_t i = 0; i < kSlots; ++i) {
			auto& slot = slots[(first + i) % kSlots];
			const auto found = slot.key.load(std::memory_order_acquire);
			if (found == key)
				return slot.address.load(std::memory_order_relaxed);
			if (found == 0)
				break;
		}
		const std::uintptr_t address = a_id.address();
		// Writers take the lock, so a slot's address is written before its key. Readers take none.
		std::lock_guard lock(insert);
		for (std::size_t i = 0; i < kSlots; ++i) {
			auto& slot = slots[(first + i) % kSlots];
			const auto found = slot.key.load(std::memory_order_relaxed);
			if (found == key)
				break;
			if (found == 0) {
				slot.address.store(address, std::memory_order_relaxed);
				slot.key.store(key, std::memory_order_release);
				break;
			}
		}
		return address;
	}

	template <class T>
	T& Global(REL::RelocationID a_id)
	{
		return *reinterpret_cast<T*>(GlobalAddress(a_id));
	}

	template <class T>
	T& Field(void* a_object, std::size_t a_offset)
	{
		return *reinterpret_cast<T*>(static_cast<std::byte*>(a_object) + a_offset);
	}
}
