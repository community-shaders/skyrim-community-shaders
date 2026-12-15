#include "GrassCacheReadFix.h"

#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <atomic>

namespace
{
	constexpr std::uint32_t kEngineBuffer = 0x40000;

	bool g_enlarge = true;
	std::atomic<std::uint64_t> g_groups{ 0 };     // groups read from cache files
	std::atomic<std::uint64_t> g_oversized{ 0 };  // of those, ones larger than the engine's buffer
	std::atomic<std::uint32_t> g_largest{ 0 };    // bytes

	/** @brief The bytes of the group this thread is reading; 0 outside the constructor. */
	thread_local std::uint32_t groupBytes = 0;

	struct ReadGroup
	{
		static void* thunk(void* a_group, const float* a_center, const float* a_extent, bool a_visible, std::uint32_t a_triangles, std::uint32_t a_count, void* a_stream, std::uint32_t a_shorts)
		{
			const std::uint32_t bytes = a_count * a_shorts * 2;
			g_groups.fetch_add(1, std::memory_order_relaxed);
			for (auto largest = g_largest.load(std::memory_order_relaxed); bytes > largest && !g_largest.compare_exchange_weak(largest, bytes, std::memory_order_relaxed););
			if (bytes > kEngineBuffer && g_oversized.fetch_add(1, std::memory_order_relaxed) == 0)
				logger::info("[Engine Fixes] Grass Cache Read: a cached grass group has {} blades ({} bytes), more than the engine's {} byte read buffer{}",
					a_count, bytes, kEngineBuffer, g_enlarge ? "" : "; the fix is off, so the read overruns it");
			groupBytes = bytes;
			void* const group = func(a_group, a_center, a_extent, a_visible, a_triangles, a_count, a_stream, a_shorts);
			groupBytes = 0;
			return group;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AllocateReadBuffer
	{
		static void* thunk(RE::ScrapHeap* a_heap, std::size_t a_size, std::uint32_t a_alignment)
		{
			return func(a_heap, g_enlarge ? std::max<std::size_t>(a_size, groupBytes) : a_size, a_alignment);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void GrassCacheReadFix::Install()
{
	// mov edx, 40000h; mov r8d, 8; call ScrapHeap::Allocate. The same on SE, AE 1.6 and AE 1.7.
	constexpr auto allocation = REL::make_pattern<"BA 00 00 04 00 41 B8 08 00 00 00 E8">();
	constexpr std::uintptr_t kAllocation = 0xAA;
	constexpr std::uintptr_t kAllocateCall = kAllocation + 11;

	const REL::RelocationID constructor(74607, 76339);
	if (!REL::verify_code(constructor.address() + kAllocation, allocation)) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code at the grass cache's read buffer (another mod or an unverified runtime)", GetName());
		return;
	}
	g_enlarge = !Switches::Off("CS_GRASS_CACHE_READ");
	if (!g_enlarge)
		logger::info("[Engine Fixes] {} off (CS_GRASS_CACHE_READ=0)", GetName());

	stl::detour_thunk<ReadGroup>(constructor);
	if (!ReadGroup::func.address())
		return;
	stl::write_thunk_call<AllocateReadBuffer>(constructor.address() + kAllocateCall);
	::Testing::RegisterExitReport([] {
		::Testing::SetReport("grass_cache_read", { { "groups", g_groups.load() }, { "oversized", g_oversized.load() }, { "largest_bytes", g_largest.load() } });
	});
}
