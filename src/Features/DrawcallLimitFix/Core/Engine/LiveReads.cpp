#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"

#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"

#include <array>
#include <atomic>
#include <functional>
#include <thread>

namespace DCLF::Engine::LiveReads
{
	namespace
	{
		constexpr std::size_t kLiveReadSites = static_cast<std::size_t>(Site::kCount);
		constexpr std::array<const char*, kLiveReadSites> kLiveReadNames{ "keys", "ancestors", "under", "written owner", "owned by player",
			"listed root bound", "fade node", "forward sort", "transform", "moving", "skin palette", "shading", "portal chain" };

		// Sharded by thread, so the sampling job's workers don't share a counter's cache line.
		constexpr std::size_t kLiveReadShards = 8;
		// Whole cache lines of counters, so no padding is added.
		constexpr std::size_t kLiveReadSlots = (kLiveReadSites + 7) / 8 * 8;
		struct alignas(64) LiveReadShard
		{
			std::array<std::atomic<std::uint64_t>, kLiveReadSlots> counts{};
		};
		std::array<LiveReadShard, kLiveReadShards> g_liveReadShards;

		constexpr std::size_t kMissSites = static_cast<std::size_t>(Miss::kCount);
		constexpr std::array<const char*, kMissSites> kMissNames{ "chain facts", "on chain", "placement", "other half", "palette", "shading", "bound", "unmirrored", "unpinned", "fade node", "material", "portal chain" };
		std::array<std::atomic<std::uint64_t>, kMissSites> g_misses{};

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

	namespace
	{
		constexpr std::uint64_t kMissExamples = 8;

		bool Strict()
		{
			static const bool strict = Switches::On("CS_DCLF_MIRROR_STRICT");
			return strict;
		}

		void RefuseInHook()
		{
			if (InHook() && Strict())
				RenderGraph::Fatal("scene mirror", "a write hook takes a lock of the scene index (CS_DCLF_MIRROR_STRICT=1)");
		}
	}

	void OutsideHooks::lock()
	{
		RefuseInHook();
		mutex.lock();
	}

	bool OutsideHooks::try_lock()
	{
		RefuseInHook();
		return mutex.try_lock();
	}

	bool DescribesMiss(Miss a_site) noexcept
	{
		return Strict() || g_misses[static_cast<std::size_t>(a_site)].load(std::memory_order_relaxed) < kMissExamples;
	}

	void NoteMissNamed(Miss a_site, const void* a_key, std::string_view a_what)
	{
		const auto site = static_cast<std::size_t>(a_site);
		const auto count = g_misses[site].fetch_add(1, std::memory_order_relaxed);
		if (Strict())
			RenderGraph::Fatal("scene mirror", fmt::format("no record of {:p} for {}: {} (CS_DCLF_MIRROR_STRICT=1)", a_key, kMissNames[site], a_what));
		if (count < kMissExamples)
			logger::warn("[Mirror] no record of {:p} for {}: {}; a write hook coverage gap", a_key, kMissNames[site], a_what);
	}

	std::string Describe(const RE::NiAVObject* a_object, std::string_view a_where)
	{
		if (!a_object)
			return fmt::format("{}: null", a_where);
		const auto nameOf = [](const RE::NiAVObject* a_node) {
			const char* name = a_node->name.c_str();
			const auto* rtti = const_cast<RE::NiAVObject*>(a_node)->GetRTTI();
			return fmt::format("'{}' ({})", name ? name : "", rtti && rtti->name ? rtti->name : "?");
		};
		std::string out = fmt::format("{}: {}", a_where, nameOf(a_object));
		const RE::NiAVObject* root = a_object;
		std::uint32_t depth = 0;
		RE::FormID owner = 0;
		for (const RE::NiAVObject* at = a_object; at && depth < 64; at = at->parent, ++depth) {
			if (!owner)
				if (const auto* reference = at->GetUserData())  // lifetime-ok: a diagnostic at a logged miss
					owner = reference->GetFormID();
			root = at;
		}
		const auto* world = RE::Main::WorldRootNode();
		out += fmt::format(", reference {:08X}, {} parents, root {}{}", owner, depth - 1, nameOf(root), root == world ? " (the world root)" : " (not the world)");
		return out;
	}

	void NoteMiss(Miss a_site, const void* a_key)
	{
		NoteMissNamed(a_site, a_key, "unnamed");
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
		std::string misses;
		for (std::size_t site = 0; site < kMissSites; ++site)
			if (const auto count = g_misses[site].load(std::memory_order_relaxed))
				misses += fmt::format("{}{} {}", misses.empty() ? "" : ", ", kMissNames[site], count);
		return fmt::format("live engine reads outside write hooks: {}{}{}; mirror misses: {}", total, total ? " (" : "", total ? out + ")" : "",
			misses.empty() ? "none" : misses);
	}
}
