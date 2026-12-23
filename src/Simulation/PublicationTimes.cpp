// What publishing costs (PublicationTimes.h).

#include "Simulation/PublicationTimes.h"

#include "RenderGraph/FrameAnchors.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <fstream>
#include <memory>
#include <vector>

namespace Simulation::Publication::Times
{
	namespace
	{
		constexpr std::array<const char*, kHooks> kHookNames{ "actor-job", "player-3d", "republish", "foreign", "graph-animation", "world-pass", "reference-3d", "projectile",
			"havok-job", "havok-other", "feature-move", "graph-place", "dynamic-pass", "cell-node", "foreign-object", "texcoords" };
		constexpr std::array<const char*, kHookParts> kHookPartNames{ "lane", "read", "rest" };
		constexpr std::array<const char*, kSealParts> kSealPartNames{ "republish", "actors", "objects-taken", "objects-copied", "objects-merged", "objects-finished", "scene" };
		constexpr std::array<const char*, kLocks> kLockNames{ "index", "index-changed", "actors-pending", "objects-pending" };

		struct HookSum
		{
			std::atomic<std::uint64_t> calls{ 0 }, mainOwn{ 0 };
			std::array<std::atomic<std::uint64_t>, kHookParts> ticks{};
		};
		std::array<HookSum, kHooks> g_hooks;

		// Waits by their size, eight steps to each doubling: a percentile is right to an eighth.
		constexpr std::size_t kSteps = 8, kSizes = 64 * kSteps;
		struct LockSum
		{
			std::atomic<std::uint64_t> waits{ 0 }, ticks{ 0 }, most{ 0 };
			std::array<std::atomic<std::uint64_t>, kSizes> sizes{};  // of the whole run, the others of this step
		};
		std::array<LockSum, kLocks> g_locks;

		std::size_t SizeOf(std::uint64_t a_ticks)
		{
			if (a_ticks < kSteps)
				return static_cast<std::size_t>(a_ticks);
			const auto shift = std::bit_width(a_ticks) - std::bit_width(kSteps);
			return static_cast<std::size_t>(shift) * kSteps + static_cast<std::size_t>(a_ticks >> shift);
		}
		std::uint64_t TicksOf(std::size_t a_size)
		{
			if (a_size < 2 * kSteps)
				return a_size;
			const auto shift = a_size / kSteps - 1;
			return (a_size - shift * kSteps) << shift;
		}

		struct Row
		{
			std::uint64_t ns = 0, sealNs = 0;
			std::array<std::uint64_t, kSealParts> seal{};
			struct Of
			{
				std::uint64_t calls = 0, mainOwn = 0;
				std::array<std::uint64_t, kHookParts> ticks{};
			};
			std::array<Of, kHooks> hooks{};
			struct Waits
			{
				std::uint64_t waits = 0, ticks = 0, most = 0;
			};
			std::array<Waits, kLocks> locks{};
		};
		constexpr std::size_t kMostRows = 1u << 16;
		std::vector<Row> g_rows;  // main thread

		std::uint64_t g_startTicks = 0, g_startNs = 0;
		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void Write()
		{
			const double nsPerTick = static_cast<double>(NowNs() - g_startNs) / static_cast<double>(__rdtsc() - g_startTicks);
			const auto ns = [&](std::uint64_t a_ticks) { return static_cast<std::uint64_t>(static_cast<double>(a_ticks) * nsPerTick); };
			std::ofstream out(::Testing::RunDirectory() / "publish-times.csv");
			out << "ns,seal_ns";
			for (const char* name : kSealPartNames)
				out << ",seal:" << name << "_ns";
			for (const char* name : kHookNames) {
				out << ',' << name << ":calls," << name << ":main_own_ns";
				for (const char* part : kHookPartNames)
					out << ',' << name << ':' << part << "_ns";
			}
			for (const char* name : kLockNames)
				out << ",lock:" << name << ":waits,lock:" << name << ":ns,lock:" << name << ":worst_ns";
			out << '\n';
			for (const auto& row : g_rows) {
				out << row.ns << ',' << row.sealNs;
				for (const auto ticks : row.seal)
					out << ',' << ns(ticks);
				for (const auto& hook : row.hooks) {
					out << ',' << hook.calls << ',' << ns(hook.mainOwn);
					for (const auto ticks : hook.ticks)
						out << ',' << ns(ticks);
				}
				for (const auto& lock : row.locks)
					out << ',' << lock.waits << ',' << ns(lock.ticks) << ',' << ns(lock.most);
				out << '\n';
			}
			std::string line = fmt::format("[SimPub] publish times: {} seals written; waits (median/99%/worst us)", g_rows.size());
			for (std::size_t l = 0; l < kLocks; ++l) {
				std::uint64_t all = 0, most = 0;
				for (const auto& size : g_locks[l].sizes)
					all += size.load(std::memory_order_relaxed);
				for (const auto& row : g_rows)
					most = (std::max)(most, row.locks[l].most);
				const auto part = [&](double a_part) {
					const auto wanted = static_cast<std::uint64_t>(a_part * static_cast<double>(all));
					std::uint64_t seen = 0;
					for (std::size_t size = 0; size < kSizes; ++size)
						if ((seen += g_locks[l].sizes[size].load(std::memory_order_relaxed)) > wanted)
							return static_cast<double>(TicksOf(size)) * nsPerTick / 1000.0;
					return 0.0;
				};
				line += fmt::format("; {}: {} of {:.3f}/{:.3f}/{:.1f}", kLockNames[l], all, part(0.5), part(0.99), static_cast<double>(ns(most)) / 1000.0);
			}
			logger::info("{}", line);
		}
	}

	namespace Detail
	{
		void Add(Hook a_hook, const std::array<std::uint64_t, kHookParts>& a_ticks)
		{
			auto& sum = g_hooks[static_cast<std::size_t>(a_hook)];
			sum.calls.fetch_add(1, std::memory_order_relaxed);
			for (std::size_t part = 0; part < kHookParts; ++part)
				sum.ticks[part].fetch_add(a_ticks[part], std::memory_order_relaxed);
			if (FrameAnchors::IsMainThread())
				sum.mainOwn.fetch_add(a_ticks[static_cast<std::size_t>(HookPart::Read)] + a_ticks[static_cast<std::size_t>(HookPart::Rest)], std::memory_order_relaxed);
		}

		void Waited(Lock a_lock, std::uint64_t a_ticks)
		{
			auto& sum = g_locks[static_cast<std::size_t>(a_lock)];
			sum.waits.fetch_add(1, std::memory_order_relaxed);
			sum.ticks.fetch_add(a_ticks, std::memory_order_relaxed);
			sum.sizes[SizeOf(a_ticks)].fetch_add(1, std::memory_order_relaxed);
			for (auto most = sum.most.load(std::memory_order_relaxed); most < a_ticks && !sum.most.compare_exchange_weak(most, a_ticks, std::memory_order_relaxed);) {}
		}
	}

	void Install()
	{
		if (!Switches::On("CS_DCLF_PUBLISH_TIMES"))
			return;
		g_rows.reserve(4096);
		g_startTicks = __rdtsc();
		g_startNs = NowNs();
		Detail::on = true;
		::Testing::RegisterExitReport(&Write);
		logger::info("[SimPub] publish times: the writers' own part, the seals' parts and the lock waits are timed");
	}

	void Sealed(std::uint64_t a_ns)
	{
		if (!On())
			return;
		Row row;
		row.ns = NowNs();
		row.sealNs = a_ns;
		row.seal = std::exchange(Detail::seal, {});
		const auto take = [](std::atomic<std::uint64_t>& a_value) { return a_value.exchange(0, std::memory_order_relaxed); };
		for (std::size_t h = 0; h < kHooks; ++h) {
			auto& to = row.hooks[h];
			to.calls = take(g_hooks[h].calls);
			to.mainOwn = take(g_hooks[h].mainOwn);
			for (std::size_t part = 0; part < kHookParts; ++part)
				to.ticks[part] = take(g_hooks[h].ticks[part]);
		}
		for (std::size_t l = 0; l < kLocks; ++l)
			row.locks[l] = { take(g_locks[l].waits), take(g_locks[l].ticks), take(g_locks[l].most) };
		if (g_rows.size() < kMostRows)
			g_rows.push_back(row);
	}
}
