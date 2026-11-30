#pragma once

// Raw engine access shared by native's passes: engine globals by Address Library id, fields by offset, call-site checks, and the
// log for a clear or copy the skeleton did not take.

#include "RenderGraph/Fatal.h"
#include "Utils/Logging.h"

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
		const std::size_t first = static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 56);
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

	/** @brief Fatal under a_area unless a_site is a CALL rel32 to a_target. a_what names the call in the message. */
	inline void RequireCall(const char* a_what, std::uintptr_t a_site, std::uintptr_t a_target, std::string_view a_area)
	{
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
		std::int32_t relative = 0;
		std::memcpy(&relative, bytes + 1, sizeof(relative));
		if (bytes[0] != 0xE8 || a_site + 5 + relative != a_target)
			RenderGraph::Fatal(a_area, fmt::format("{} at {:#x} is not the engine's call; another plugin may have patched it", a_what, a_site));
	}

	/**
	* @brief The clears and copies a pass hands the skeleton. One the skeleton did not take is not made, since nothing else makes it in
	* native: it is logged once per what, under the pass's own line.
	*/
	class UntakenLog
	{
	public:
		explicit UntakenLog(const char* a_line) :
			log(a_line) {}

		/** @brief Logs a_what the first time a_taken is false for it. */
		void operator()(bool a_taken, const char* a_what)
		{
			if (!a_taken)
				log.Report(a_what);
		}

	private:
		Util::ReasonLog log;
	};
}
