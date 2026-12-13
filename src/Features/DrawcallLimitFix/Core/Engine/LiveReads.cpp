#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"

#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"

#include <array>
#include <atomic>

namespace DCLF::Engine::LiveReads
{
	namespace
	{
		constexpr std::size_t kMissSites = static_cast<std::size_t>(Miss::kCount);
		constexpr std::array<const char*, kMissSites> kMissNames{ "chain facts", "on chain", "placement", "other half", "palette", "shading", "bound", "unmirrored", "unpinned", "fade node", "material", "portal chain" };
		std::array<std::atomic<std::uint64_t>, kMissSites> g_misses{};

		thread_local std::uint32_t t_liveReadHookDepth = 0;
	}

	HookScope::HookScope() noexcept { ++t_liveReadHookDepth; }
	HookScope::~HookScope() { --t_liveReadHookDepth; }

	bool InHook() noexcept
	{
		return t_liveReadHookDepth != 0;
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
		std::string misses;
		for (std::size_t site = 0; site < kMissSites; ++site)
			if (const auto count = g_misses[site].load(std::memory_order_relaxed))
				misses += fmt::format("{}{} {}", misses.empty() ? "" : ", ", kMissNames[site], count);
		return fmt::format("mirror misses: {}", misses.empty() ? "none" : misses);
	}
}
