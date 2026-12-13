#include "Compat/Precision.h"

#include "Compat/Compat.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Testing/Testing.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>

namespace Compat::Precision
{
	namespace
	{
		struct Stats
		{
			std::atomic<std::uint64_t> updates{ 0 }, updateWaits{ 0 }, updateWaitNs{ 0 }, updateWaitMaxNs{ 0 }, hitJobsDeferred{ 0 }, hitJobsNow{ 0 };
		};
		Stats g_stats;

		/** @brief Precision's call in Main::Update (its main update): the tail's step proper does not run beside it. */
		struct MainUpdateCall
		{
			static void thunk()
			{
				std::uint64_t waitedNs = 0;
				const bool held = Simulation::Physics::PluginBegin(waitedNs);
				func();
				if (held)
					Simulation::Physics::PluginEnd();
				g_stats.updates.fetch_add(1, std::memory_order_relaxed);
				if (waitedNs) {
					g_stats.updateWaits.fetch_add(1, std::memory_order_relaxed);
					g_stats.updateWaitNs.fetch_add(waitedNs, std::memory_order_relaxed);
					for (auto most = g_stats.updateWaitMaxNs.load(std::memory_order_relaxed); waitedNs > most && !g_stats.updateWaitMaxNs.compare_exchange_weak(most, waitedNs);) {}
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Precision's call after the Ragdoll post physics job's per-actor jobs (the game's hit jobs, then Precision's world work). */
		struct HitJobsCall
		{
			static void Run(void* a_jobs)
			{
				func(a_jobs);
			}

			static void thunk(void* a_jobs)
			{
				// In an async tail step this job runs beside the main thread's player phase: the work waits for the join.
				if (Simulation::Lane::DeferAfterRagdolls(&Run, a_jobs)) {
					g_stats.hitJobsDeferred.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				g_stats.hitJobsNow.fetch_add(1, std::memory_order_relaxed);
				func(a_jobs);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The site holds a 5-byte call whose target is outside the game's image (a plugin's hook). */
		bool PluginCall(std::uintptr_t a_site)
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
			if (bytes[0] != 0xE8)
				return false;
			const auto target = a_site + 5 + static_cast<std::intptr_t>(*reinterpret_cast<const std::int32_t*>(bytes + 1));
			const auto base = REL::Module::get().base();
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			return target < base || target >= base + nt->OptionalHeader.SizeOfImage;
		}
	}

	bool InstallAsync()
	{
		if (!Compat::IsLoaded(Mod::Precision))
			return true;
		const auto update = REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(0x748, 0xC26, 0xC38);
		const auto hitJobs = REL::RelocationID(38112, 39068).address() + REL::Relocate(0x104, 0xFC);
		if (!PluginCall(update) || !PluginCall(hitJobs)) {
			logger::warn("[Compat] Precision: its calls in Main::Update and the Ragdoll post physics job are not where 2.0.6 puts them; async acts as queue");
			return false;
		}
		stl::write_thunk_call<MainUpdateCall>(update);
		stl::write_thunk_call<HitJobsCall>(hitJobs);
		::Testing::RegisterExitReport([] {
			const auto& s = g_stats;
			const auto waits = s.updateWaits.load();
			logger::info("[Compat] Precision: main updates {} (waited for a tail step {} times, {:.3f} ms mean, {:.3f} ms max); hit jobs at the join {}, in place {}",
				s.updates.load(), waits, waits ? s.updateWaitNs.load() / 1e6 / waits : 0.0, s.updateWaitMaxNs.load() / 1e6, s.hitJobsDeferred.load(), s.hitJobsNow.load());
		});
		logger::info("[Compat] Precision: its main update holds the tail's Havok step off, and its hit-job work runs at the join");
		return true;
	}
}
