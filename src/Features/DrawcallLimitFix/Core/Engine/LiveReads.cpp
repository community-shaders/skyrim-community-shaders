#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"

#include <array>
#include <atomic>
#include <functional>
#include <thread>

namespace DCLF::Engine::LiveReads
{
	namespace
	{
		constexpr std::size_t kLiveReadSites = static_cast<std::size_t>(Site::kCount);
		constexpr std::array<const char*, kLiveReadSites> kLiveReadNames{ "keys", "ancestors", "under", "written owner", "index owner", "owned by player",
			"owed node owner", "listed root bound", "fade node", "forward sort", "transform", "moving", "skin partition", "skin palette", "shading",
			"root views", "game pools", "frame start job", "mirror requests", "switch catch-ups", "material requests", "cut plans" };

		// Sharded by thread, so the sampling job's workers don't share a counter's cache line.
		constexpr std::size_t kLiveReadShards = 8;
		// Whole cache lines of counters, so no padding is added.
		constexpr std::size_t kLiveReadSlots = (kLiveReadSites + 7) / 8 * 8;
		struct alignas(64) LiveReadShard
		{
			std::array<std::atomic<std::uint64_t>, kLiveReadSlots> counts{};
		};
		std::array<LiveReadShard, kLiveReadShards> g_liveReadShards;

		thread_local std::uint32_t t_liveReadHookDepth = 0;
		thread_local const std::size_t t_liveReadShard = std::hash<std::thread::id>{}(std::this_thread::get_id()) % kLiveReadShards;
	}

	HookScope::HookScope() noexcept { ++t_liveReadHookDepth; }
	HookScope::~HookScope() { --t_liveReadHookDepth; }

	bool InHook() noexcept
	{
		return t_liveReadHookDepth != 0;
	}

	void Note(Site a_site, std::uint32_t a_count) noexcept
	{
		if (t_liveReadHookDepth || !a_count)
			return;
		g_liveReadShards[t_liveReadShard].counts[static_cast<std::size_t>(a_site)].fetch_add(a_count, std::memory_order_relaxed);
	}

	std::string Line()
	{
		std::string out;
		std::uint64_t total = 0;
		for (std::size_t site = 0; site < kLiveReadSites; ++site) {
			std::uint64_t count = 0;
			for (const auto& shard : g_liveReadShards)
				count += shard.counts[site].load(std::memory_order_relaxed);
			if (!count)
				continue;
			total += count;
			out += fmt::format("{}{} {}", out.empty() ? "" : ", ", kLiveReadNames[site], count);
		}
		return fmt::format("live engine reads outside write hooks: {}{}{}", total, total ? " (" : "", total ? out + ")" : "");
	}
}
