#include "Vram/BlockTrim.h"

#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/DeviceMemory.h>

#include <atomic>
#include <chrono>

namespace Vram::BlockTrim
{
	namespace
	{
		constexpr double kMiB = 1024.0 * 1024.0;
		// Use at this share of the budget or more frees the empty blocks.
		constexpr double kNearBudget = 0.90;
		constexpr auto kInterval = std::chrono::seconds(1);

		// Why the next frame's end checks at once: 1 the focus came back, 2 a test changed the budget.
		std::atomic<int> g_checkNow{ 0 };

		const char* GroupName(rhi::MemorySegmentGroup a_group)
		{
			return a_group == rhi::MemorySegmentGroup::Local ? "video memory" : "system memory";
		}

		void TrimGroup(rhi::MemorySegmentGroup a_group, const rhi::ma::Budget& a_budget, int a_why)
		{
			if (!a_budget.budgetBytes || static_cast<double>(a_budget.usageBytes) < kNearBudget * static_cast<double>(a_budget.budgetBytes))
				return;
			const auto start = std::chrono::steady_clock::now();
			rhi::ma::ReleasedBlocks released{};
			if (!org::memory::ReleaseEmptyBlocks(a_group, released) || !released.blocks)
				return;
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			logger::info("[VRAM] freed {} empty allocator blocks ({:.1f} MB) of {} in {:.2f} ms: use {:.0f} of a {:.0f} MB budget{}", released.blocks,
				static_cast<double>(released.bytes) / kMiB, GroupName(a_group), ms, static_cast<double>(a_budget.usageBytes) / kMiB,
				static_cast<double>(a_budget.budgetBytes) / kMiB, a_why == 1 ? ", focus regained" : a_why == 2 ? ", budget changed" :
																												 "");
		}
	}

	void AtFrameEnd()
	{
		auto& runtime = RenderGraphRuntime::Get();
		if (!runtime.IsActive() || !runtime.Host())
			return;
		static auto next = std::chrono::steady_clock::time_point{};
		const auto now = std::chrono::steady_clock::now();
		const int why = g_checkNow.exchange(0, std::memory_order_acq_rel);
		if (!why && now < next)
			return;
		next = now + kInterval;
		// The allocator reuses its last budget fetch until it has made 30 allocations or frees; the budget can change without any.
		org::memory::RefreshBudget();
		rhi::ma::Budget local{}, system{};
		if (!org::memory::AllocatorBudget(local, system))
			return;
		TrimGroup(rhi::MemorySegmentGroup::Local, local, why);
		TrimGroup(rhi::MemorySegmentGroup::NonLocal, system, why);
	}

	void NotifyFocus(bool a_focused)
	{
		if (a_focused)
			g_checkNow.store(1, std::memory_order_release);
	}

	bool SetTestBudgetLimit(std::uint64_t a_mib)
	{
		if (!RenderGraphRuntime::Get().IsActive())
			return false;
		org::memory::SetBudgetLimit(rhi::MemorySegmentGroup::Local, a_mib << 20);
		g_checkNow.store(2, std::memory_order_release);
		logger::info("[VRAM] test: the allocator's video memory budget {}", a_mib ? fmt::format("capped at {} MiB", a_mib) : std::string("uncapped"));
		return true;
	}

	void LogCensus(const char* a_why)
	{
		if (!RenderGraphRuntime::Get().IsActive())
			return;
		rhi::ma::BlockCensus census[2]{};
		if (!org::memory::BlockCensus(census))
			return;
		for (const auto group : { rhi::MemorySegmentGroup::Local, rhi::MemorySegmentGroup::NonLocal }) {
			const auto& c = census[static_cast<std::size_t>(group)];
			const std::uint64_t free = c.blockBytes - c.usedBytes;
			logger::info(
				"[VRAM] allocator blocks ({}), {}: {} blocks {:.1f} MB, used {:.1f} MB, free {:.1f} MB ({:.1f}%), empty {} blocks {:.1f} MB, "
				"free in used blocks {:.1f} MB, largest free range {:.1f} MB",
				a_why, GroupName(group), c.blocks, static_cast<double>(c.blockBytes) / kMiB, static_cast<double>(c.usedBytes) / kMiB,
				static_cast<double>(free) / kMiB, c.blockBytes ? 100.0 * static_cast<double>(free) / static_cast<double>(c.blockBytes) : 0.0,
				c.emptyBlocks, static_cast<double>(c.emptyBytes) / kMiB, static_cast<double>(free - c.emptyBytes) / kMiB,
				static_cast<double>(c.largestFreeRange) / kMiB);
		}
	}
}
