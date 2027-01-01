#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace Util
{
	/** @brief The system memory one of CS's systems holds, for the memory owners in a capture. A static object per system. Any thread. */
	class HeldBytes
	{
	public:
		explicit HeldBytes(std::string_view a_name) :
			name(a_name), next(First().load(std::memory_order_relaxed))
		{
			while (!First().compare_exchange_weak(next, this, std::memory_order_release, std::memory_order_relaxed)) {}
		}
		HeldBytes(const HeldBytes&) = delete;
		HeldBytes& operator=(const HeldBytes&) = delete;

		void Add(std::uint64_t a_bytes) { bytes.fetch_add(a_bytes, std::memory_order_relaxed); }
		void Remove(std::uint64_t a_bytes) { bytes.fetch_sub(a_bytes, std::memory_order_relaxed); }

		/** @brief a_visit(name, bytes) for each system. Any thread. */
		template <class Visit>
		static void ForEach(Visit&& a_visit)
		{
			for (const auto* held = First().load(std::memory_order_acquire); held; held = held->next)
				a_visit(held->name, held->bytes.load(std::memory_order_relaxed));
		}

	private:
		static std::atomic<HeldBytes*>& First()
		{
			static constinit std::atomic<HeldBytes*> first{ nullptr };
			return first;
		}

		std::string_view name;
		std::atomic<std::uint64_t> bytes{ 0 };
		HeldBytes* next;
	};
}
