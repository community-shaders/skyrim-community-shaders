#pragma once

// Raw engine access shared by the frame driver's passes: engine globals by Address Library id, fields by offset, and the test of a clear or
// copy handed to the skeleton. Call-site checks are in CodeCheck.h.

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Utils/Hash.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>

namespace RenderGraph::Engine::Native::Access
{
	/**
	 * @brief The address of Address Library id a_se (SE) or a_ae (AE), looked up once. The library's lookup is a binary search over
	 * every id, and the native passes read some globals many times a frame. Any thread.
	 */
	inline std::uintptr_t GlobalAddress(std::uint64_t a_se, std::uint64_t a_ae)
	{
		struct Slot
		{
			std::atomic<std::uint64_t> key{ 0 };
			std::atomic<std::uintptr_t> address{ 0 };
		};
		static constexpr std::size_t kSlots = 256;
		static Slot slots[kSlots];
		static std::mutex insert;
		const std::uint64_t key = (a_se << 32) | (a_ae & 0xFFFFFFFFu);
		const std::size_t first = static_cast<std::size_t>(Util::FibonacciHash(key, 8));
		for (std::size_t i = 0; i < kSlots; ++i) {
			auto& slot = slots[(first + i) % kSlots];
			const auto found = slot.key.load(std::memory_order_acquire);
			if (found == key)
				return slot.address.load(std::memory_order_relaxed);
			if (found == 0)
				break;
		}
		const std::uintptr_t address = REL::RelocationID(a_se, a_ae).address();
		// Writers take the lock, so a slot's address is written before its key; readers take no lock.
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

	/** @brief The engine global at Address Library id a_se (SE) or a_ae (AE). */
	template <class T>
	T& Global(std::uint64_t a_se, std::uint64_t a_ae)
	{
		return *reinterpret_cast<T*>(GlobalAddress(a_se, a_ae));
	}

	/** @brief The field of type T at a_offset bytes into a_object. */
	template <class T>
	T& Field(void* a_object, std::size_t a_offset)
	{
		return *reinterpret_cast<T*>(static_cast<std::byte*>(a_object) + a_offset);
	}

	/**
	* @brief Takes the answer of a clear or copy CS's frame hands the skeleton. One the skeleton did not take is a tap error: nothing else
	* makes it.
	*/
	inline void MustTake(bool a_taken, std::string_view a_what)
	{
		if (!a_taken)
			RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::NotDeclared, RenderGraph::Frame::SegmentId::Count,
				fmt::format("the skeleton did not take {}", a_what));
	}
}
