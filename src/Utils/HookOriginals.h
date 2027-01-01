#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

/**
 * @brief What CS's hooks found where they were installed. Another plugin's hook that was there first is only seen here: the game's code leads
 * to CS's thunk. The stl::write_* and detour_* helpers fill the list. Any thread.
 */
namespace Util::HookOriginals
{
	struct Entry
	{
		std::uintptr_t site = 0;      // the call, the vtable slot, or the function's entry
		std::uintptr_t original = 0;  // what ran there before: for a detour, the trampoline that holds the entry's old code
	};

	inline constexpr std::size_t kMost = 2048;
	inline constinit std::array<Entry, kMost> g_entries{};
	inline constinit std::atomic<std::size_t> g_next{ 0 };
	inline constinit std::atomic<std::size_t> g_written{ 0 };

	inline void Note(std::uintptr_t a_site, std::uintptr_t a_original) noexcept
	{
		const auto index = g_next.fetch_add(1, std::memory_order_relaxed);
		if (index < kMost)
			g_entries[index] = { a_site, a_original };
		g_written.fetch_add(1, std::memory_order_release);
	}

	/** @brief More hooks than the list holds. */
	inline bool Overflowed() noexcept { return g_next.load(std::memory_order_relaxed) > kMost; }

	/** @brief Every hook so far, in the order they went in. Empty while another thread adds one. */
	inline std::span<const Entry> All() noexcept
	{
		const auto written = g_written.load(std::memory_order_acquire);
		if (written != g_next.load(std::memory_order_acquire))
			return {};
		return { g_entries.data(), written < kMost ? written : kMost };
	}
}
