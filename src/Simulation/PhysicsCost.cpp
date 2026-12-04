// The Havok step's timing and the plugin lease. See PhysicsCost.h and docs/development/plans/havokcost.md.

#include "Simulation/PhysicsCost.h"

#include "Compat/Compat.h"

#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Switches.h"
#include "Simulation/Physics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

namespace Simulation::PhysicsCost
{
	namespace
	{
		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			for (auto most = a_max.load(std::memory_order_relaxed); a_value > most && !a_max.compare_exchange_weak(most, a_value);) {}
		}

		/** @brief CS_HAVOK_TIMING=1: the ragdoll loop's timings, for baselines. */
		bool Timing()
		{
			static const bool timing = Switches::On("CS_HAVOK_TIMING");
			return timing;
		}

		bool g_installed = false;

		// ---- the counters ----

		struct Stats
		{
			// The Ragdoll animation loop.
			std::atomic<std::uint64_t> ragdollLoops{ 0 }, ragdollActors{ 0 }, ragdollNs{ 0 }, ragdollMaxNs{ 0 };
			// The lease: waits at the main tick and at HUDMenu::PostDisplay.
			std::atomic<std::uint64_t> leaseChecks{ 0 }, leaseWaits{ 0 }, leaseWaitNs{ 0 }, leaseMaxNs{ 0 };
		};
		Stats g_stats;

		/** @brief Inside a counted segment (Physics' marks). */
		bool Count() noexcept { return Physics::InSegment(); }

		// ---- the Ragdoll animation loop (SE 40360 / AE 41373), timed ----

		struct RagdollLoop
		{
			static void thunk(std::uintptr_t a_lists)
			{
				const auto count = *reinterpret_cast<const std::uint32_t*>(a_lists + 0x40);
				const auto start = NowNs();
				func(a_lists);
				if (!Count())
					return;
				const auto ns = NowNs() - start;
				g_stats.ragdollLoops.fetch_add(1, std::memory_order_relaxed);
				g_stats.ragdollActors.fetch_add(count, std::memory_order_relaxed);
				g_stats.ragdollNs.fetch_add(ns, std::memory_order_relaxed);
				AddMax(g_stats.ragdollMaxNs, ns);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- the plugin lease (U-H2) ----

		std::atomic<bool> g_leaseOn{ false };
		HMODULE g_improvedCamera = nullptr;

		/** @brief Waits while a step runs on another thread. Main thread, at a lease point. */
		void LeaseWait()
		{
			if (!g_leaseOn.load(std::memory_order_relaxed))
				return;
			g_stats.leaseChecks.fetch_add(1, std::memory_order_relaxed);
			if (!Physics::StepRunning())
				return;
			const auto start = NowNs();
			while (Physics::StepRunning())
				std::this_thread::yield();
			const auto ns = NowNs() - start;
			g_stats.leaseWaits.fetch_add(1, std::memory_order_relaxed);
			g_stats.leaseWaitNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.leaseMaxNs, ns);
		}

		/** @brief HUDMenu::PostDisplay (vtable slot 6), wrapping Improved Camera's hook there: its bumper builds the player's shape. */
		struct PostDisplay
		{
			static void thunk(RE::IMenu* a_menu)
			{
				LeaseWait();
				func(a_menu);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		HMODULE ModuleOf(std::uintptr_t a_address)
		{
			HMODULE module = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module);
			return module;
		}
	}

	void Install()
	{
		if (REL::Module::IsVR())
			return;
		if (Timing()) {
			stl::detour_thunk<RagdollLoop>(REL::RelocationID(40360, 41373));
			if (!RagdollLoop::func.address())
				logger::error("[PhysicsCost] the Ragdoll animation loop's hook could not be installed");
		}
		// Before the lane's sync point (Physics installs first), so before the lane's Player3D and its UpdateThirdPerson.
		RenderGraph::Engine::MainTick::AddFirst("the Havok plugin lease", LeaseWait);
		g_installed = true;
		logger::info("[PhysicsCost] lease on, timing {}", Timing() ? "on" : "off");
	}

	void OnDataLoaded()
	{
		if (!g_installed)
			return;
		g_improvedCamera = Compat::IsLoaded(Compat::Mod::ImprovedCamera) ? ::GetModuleHandleW(Compat::Dll(Compat::Mod::ImprovedCamera).data()) : nullptr;
		if (!g_improvedCamera) {
			logger::info("[PhysicsCost] lease: Improved Camera is not loaded; nothing waits");
			return;
		}
		g_leaseOn.store(true);
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_HUDMenu[0] };
		const auto slot = *reinterpret_cast<const std::uintptr_t*>(vtbl.address() + 6 * sizeof(void*));
		if (ModuleOf(slot) == g_improvedCamera) {
			PostDisplay::func = vtbl.write_vfunc(6, PostDisplay::thunk);
			logger::info("[PhysicsCost] lease: Improved Camera loaded; the main tick and its HUDMenu::PostDisplay hook wait while a step runs");
		} else {
			logger::warn("[PhysicsCost] lease: Improved Camera loaded, but HUDMenu::PostDisplay ({:#x}) is not its hook; only the main tick waits", slot);
		}
	}

	void Report(std::string_view a_segment)
	{
		if (!g_installed)
			return;
		const auto& s = g_stats;
		const auto per = [](std::uint64_t a_ns, std::uint64_t a_n) { return a_n ? a_ns / 1e6 / a_n : 0.0; };
		if (Timing())
			logger::info("[PhysicsCost] segment '{}' ragdoll animation loop: {} loops, {:.1f} actors a loop, {:.4f} ms a loop (max {:.3f})",
				a_segment, s.ragdollLoops.load(), s.ragdollLoops.load() ? static_cast<double>(s.ragdollActors.load()) / s.ragdollLoops.load() : 0.0,
				per(s.ragdollNs.load(), s.ragdollLoops.load()), s.ragdollMaxNs.load() / 1e6);
		if (g_leaseOn.load())
			logger::info("[PhysicsCost] segment '{}' lease: {} checks, {} waits, {:.3f} ms mean, {:.3f} ms max", a_segment, s.leaseChecks.load(), s.leaseWaits.load(),
				per(s.leaseWaitNs.load(), s.leaseWaits.load()), s.leaseMaxNs.load() / 1e6);
	}

	void Reset()
	{
		auto& s = g_stats;
		for (auto* a : { &s.ragdollLoops, &s.ragdollActors, &s.ragdollNs, &s.ragdollMaxNs, &s.leaseChecks, &s.leaseWaits, &s.leaseWaitNs, &s.leaseMaxNs })
			a->store(0, std::memory_order_relaxed);
	}
}
