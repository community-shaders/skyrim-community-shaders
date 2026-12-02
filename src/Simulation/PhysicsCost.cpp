// The Havok step's cost and the plugin lease, stage S3. See PhysicsCost.h and docs/development/plans/havokcost.md.

#include "Simulation/PhysicsCost.h"
#include "Compat/Compat.h"

#include "Compat/Compat.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Switches.h"
#include "Simulation/Physics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <thread>

#include <xmmintrin.h>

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

		struct Config
		{
			unsigned threads = 0;     // CS_HAVOK_THREADS: 0 leaves the engine's single-threaded step
			bool enginePool = false;  // CS_HAVOK_POOL=engine
			bool fanout = false;      // CS_HAVOK_RAGDOLL_FANOUT
			bool lease = true;        // CS_HAVOK_LEASE (off turns it off)
			bool timing = false;      // CS_HAVOK_TIMING
		};

		Config ReadConfig()
		{
			Config config;
			config.threads = static_cast<unsigned>((std::min)(Switches::Number("CS_HAVOK_THREADS", 0), std::uint64_t{ 8 }));
			const auto pool = Switches::Value("CS_HAVOK_POOL");
			config.enginePool = pool == "engine";
			if (!pool.empty() && pool != "engine" && pool != "cs")
				logger::warn("[PhysicsCost] CS_HAVOK_POOL={} is not cs or engine; cs", pool);
			config.fanout = Switches::On("CS_HAVOK_RAGDOLL_FANOUT");
			config.lease = !Switches::EqualsNoCase("CS_HAVOK_LEASE", "off") && !Switches::Off("CS_HAVOK_LEASE");
			config.timing = Switches::On("CS_HAVOK_TIMING");
			return config;
		}

		const Config& Get()
		{
			static const Config config = ReadConfig();
			return config;
		}

		bool g_installed = false;

		// Havok's TLS slots (their indices are DWORD globals): the thread memory router, the timer stream and the thread number.
		DWORD g_routerSlot = TLS_OUT_OF_INDEXES;   // SE 520865 / AE 407383
		DWORD g_monitorSlot = TLS_OUT_OF_INDEXES;  // SE 520876 / AE 407394
		DWORD g_numberSlot = TLS_OUT_OF_INDEXES;   // hkThreadNumber: SE 523027 / AE 409563

		/** @brief The calling thread has Havok's thread memory and timer stream (a host thread after its first Skyrim job). */
		bool HasHavokThreadState()
		{
			return g_routerSlot != TLS_OUT_OF_INDEXES && ::TlsGetValue(g_routerSlot) && ::TlsGetValue(g_monitorSlot);
		}

		// ---- the counters ----

		struct Stats
		{
			// The multithreaded step, per psi step (stepMultithreaded).
			std::atomic<std::uint64_t> mtSteps{ 0 }, mtNs{ 0 }, mtMaxNs{ 0 }, helpersSent{ 0 }, helpersJoined{ 0 }, helpersLate{ 0 }, helpersNoState{ 0 }, helperNs{ 0 };
			std::atomic<std::uint64_t> closeWaitNs{ 0 };
			// The Ragdoll animation loop.
			std::atomic<std::uint64_t> ragdollLoops{ 0 }, ragdollActors{ 0 }, ragdollNs{ 0 }, ragdollMaxNs{ 0 }, ragdollFanned{ 0 }, ragdollHelped{ 0 }, ragdollLate{ 0 };
			// The lease: waits at the main tick and at HUDMenu::PostDisplay.
			std::atomic<std::uint64_t> leaseChecks{ 0 }, leaseWaits{ 0 }, leaseWaitNs{ 0 }, leaseMaxNs{ 0 };
		};
		Stats g_stats;

		/** @brief Inside a counted segment (Physics' marks). */
		bool Count() noexcept { return Physics::InSegment(); }

		// ---- helpers on the host threads ----
		//
		// A gate lets helpers join one round of work. The caller opens it, dispatches host jobs and does the work itself; helpers that
		// start while it is open join, and the caller closes it and waits for the ones inside. A helper that starts after the close does
		// nothing, so the caller never waits for a helper that a busy host thread has not started.

		struct Gate
		{
			std::atomic<std::uint64_t> generation{ 0 };
			std::atomic<std::uint32_t> active{ 0 };
			std::atomic<bool> open{ false };
		};

		std::uint64_t Open(Gate& a_gate)
		{
			const auto generation = a_gate.generation.fetch_add(1) + 1;
			a_gate.open.store(true);
			return generation;
		}

		bool Enter(Gate& a_gate, std::uint64_t a_generation)
		{
			a_gate.active.fetch_add(1);
			if (a_gate.open.load() && a_gate.generation.load() == a_generation)
				return true;
			if (a_gate.active.fetch_sub(1) == 1)
				a_gate.active.notify_all();
			return false;
		}

		void Leave(Gate& a_gate)
		{
			if (a_gate.active.fetch_sub(1) == 1)
				a_gate.active.notify_all();
		}

		/** @brief Closes the gate and waits for the helpers inside. Returns the wait. */
		std::uint64_t Close(Gate& a_gate)
		{
			a_gate.open.store(false);
			const auto start = NowNs();
			for (auto n = a_gate.active.load(); n; n = a_gate.active.load())
				a_gate.active.wait(n);
			return NowNs() - start;
		}

		/** @brief Host threads besides the calling one. */
		unsigned OtherHostThreads()
		{
			const auto hosts = ::RenderGraph::Frame::SharedExecutor().HostJobs();
			const bool onHost = ::RenderGraph::Frame::Executor::OnHostThread();
			return hosts > (onHost ? 1u : 0u) ? hosts - (onHost ? 1u : 0u) : 0u;
		}

		/** @brief a_count host jobs, ahead of queued ones (the caller waits for its round), each calling a_fn(slot), slots from 1. */
		void Dispatch(std::string_view a_name, unsigned a_count, const std::function<void(unsigned)>& a_fn)
		{
			auto& executor = ::RenderGraph::Frame::SharedExecutor();
			static const auto scope = executor.CreateScope("Havok cost helpers");
			for (unsigned slot = 1; slot <= a_count; ++slot)
				executor.DispatchHostJob(scope, a_name, [a_fn, slot](const org::async::TaskContext&) { a_fn(slot); }, ::RenderGraph::Frame::Executor::HostOrder::First);
		}

		// ---- the multithreaded step ----

		using ProcessAllJobs = std::uint32_t (*)(void* a_queue);                              // hkJobQueue::processAllJobs: SE 63282 / AE 64231
		using InitMtStep = std::uint32_t (*)(void* a_world, void* a_queue, float a_seconds);  // SE 60570 / AE 61418
		using FinishMtStep = std::uint32_t (*)(void* a_world, void* a_queue, void* a_pool);   // SE 60571 / AE 61419
		ProcessAllJobs g_processAllJobs = nullptr;
		InitMtStep g_initMtStep = nullptr;
		FinishMtStep g_finishMtStep = nullptr;

		Gate g_stepGate;
		void* g_stepQueue = nullptr;  // the job queue of the open round
		thread_local bool t_inMtStep = false;

		/** @brief A helper of the step's round: hkJobQueue::processAllJobs as Havok's pool threads run it (thread number, flush to zero). */
		void HelpStep(std::uint64_t a_generation, unsigned a_slot)
		{
			if (!HasHavokThreadState()) {
				if (Count())
					g_stats.helpersNoState.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (!Enter(g_stepGate, a_generation)) {
				if (Count())
					g_stats.helpersLate.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			const auto start = NowNs();
			auto* const savedNumber = ::TlsGetValue(g_numberSlot);
			::TlsSetValue(g_numberSlot, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(a_slot)));
			const auto savedCsr = _mm_getcsr();
			_mm_setcsr(savedCsr | 0x8000);
			g_processAllJobs(g_stepQueue);
			_mm_setcsr(savedCsr);
			::TlsSetValue(g_numberSlot, savedNumber);
			if (Count()) {
				g_stats.helpersJoined.fetch_add(1, std::memory_order_relaxed);
				g_stats.helperNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
			}
			Leave(g_stepGate);
		}

		/**
		* @brief hkpWorld::stepMultithreaded (SE 60569 / AE 61417): (world, job queue, thread pool, psi step), one psi step. With the cs
		* pool the stepping thread is Havok's master and the helpers run as host jobs in place of the pool's threads; the engine pool
		* keeps Havok's own path.
		*/
		struct StepMultithreaded
		{
			static std::uint32_t thunk(void* a_world, void* a_queue, void* a_pool, float a_seconds)
			{
				const auto start = NowNs();
				std::uint32_t result = 0;
				static std::atomic<bool> logged{ false };
				if (!logged.exchange(true)) {
					const auto q = reinterpret_cast<std::uintptr_t>(a_queue);
					const auto at = [q](std::uintptr_t a_offset) { return *reinterpret_cast<const std::int32_t*>(q + a_offset); };
					logger::info("[PhysicsCost] the job queue at the first multithreaded step: {} job types, queues {} to {} (of 26)", at(0x40), at(0x44), at(0x50));
				}
				if (Get().enginePool || t_inMtStep) {
					result = func(a_world, a_queue, a_pool, a_seconds);
				} else {
					t_inMtStep = true;
					result = g_initMtStep(a_world, a_queue, a_seconds);
					if (result == 0) {
						const auto helpers = (std::min)(Get().threads - 1, OtherHostThreads());
						g_stepQueue = a_queue;
						const auto generation = Open(g_stepGate);
						if (helpers) {
							if (Count())
								g_stats.helpersSent.fetch_add(helpers, std::memory_order_relaxed);
							Dispatch("Havok step helper", helpers, [generation](unsigned a_slot) { HelpStep(generation, a_slot); });
						}
						g_processAllJobs(a_queue);
						const auto closeNs = Close(g_stepGate);
						if (Count())
							g_stats.closeWaitNs.fetch_add(closeNs, std::memory_order_relaxed);
						result = g_finishMtStep(a_world, a_queue, a_pool);
					}
					t_inMtStep = false;
				}
				if (!Count())
					return result;
				const auto ns = NowNs() - start;
				g_stats.mtSteps.fetch_add(1, std::memory_order_relaxed);
				g_stats.mtNs.fetch_add(ns, std::memory_order_relaxed);
				AddMax(g_stats.mtMaxNs, ns);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief The simulation type setter (SE 75996 / AE 77829), from Engine::Initialize with iSimType:HAVOK: every bhkWorldCinfo takes
		* its result, the shared exterior world among them, made before kDataLoaded. 4 gives simType 3, the multithreaded step.
		*/
		struct SetSimType
		{
			static void thunk(std::int32_t)
			{
				func(4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief hkJobQueue's constructor (SE 63273 / AE 64220) at its call in the Havok pool's lazy setup (SE 77496 +0xE4 / AE 79368
		* +0xF9). The engine clears the cinfo's no-SPU flag (+4), so the queue lays out SPU queues for its 20 job types and indexes 42
		* queues in a table of 26: the first multithreaded step reads past it and crashes in getNextJob (AE 64259 +0x107). With the
		* flag set, as hkJobQueueCinfo's own constructor does, it uses queues 0 to 22.
		*/
		struct QueueCtor
		{
			static void* thunk(void* a_queue, std::uint8_t* a_cinfo)
			{
				a_cinfo[4] = 1;
				return func(a_queue, a_cinfo);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- the Ragdoll animation loop ----
		//
		// The loop (SE 40360 / AE 41373) reads only ProcessLists' high actor handles (+0x30) and their count (+0x40), so a stand-in
		// with one handle runs it for one actor.

		Gate g_ragdollGate;
		std::uintptr_t g_ragdollHandles = 0;
		std::uint32_t g_ragdollCount = 0;
		std::atomic<std::uint32_t> g_ragdollNext{ 0 };

		void RunRagdolls(bool a_helper);

		struct RagdollLoop
		{
			static void thunk(std::uintptr_t a_lists)
			{
				const auto count = *reinterpret_cast<const std::uint32_t*>(a_lists + 0x40);
				const auto start = NowNs();
				const auto helpers = Get().fanout && count > 1 ? (std::min)(count - 1, OtherHostThreads()) : 0u;
				if (!helpers) {
					func(a_lists);
				} else {
					g_ragdollHandles = *reinterpret_cast<const std::uintptr_t*>(a_lists + 0x30);
					g_ragdollCount = count;
					g_ragdollNext.store(0);
					const auto generation = Open(g_ragdollGate);
					Dispatch("Ragdoll animation helper", helpers, [generation](unsigned) {
						if (!HasHavokThreadState() || !Enter(g_ragdollGate, generation)) {
							if (Count())
								g_stats.ragdollLate.fetch_add(1, std::memory_order_relaxed);
							return;
						}
						RunRagdolls(true);
						Leave(g_ragdollGate);
					});
					RunRagdolls(false);
					Close(g_ragdollGate);
					if (Count())
						g_stats.ragdollFanned.fetch_add(1, std::memory_order_relaxed);
				}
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

		void RunRagdolls(bool a_helper)
		{
			alignas(16) std::array<std::byte, 0x48> lists{};
			for (;;) {
				const auto index = g_ragdollNext.fetch_add(1);
				if (index >= g_ragdollCount)
					return;
				*reinterpret_cast<std::uintptr_t*>(lists.data() + 0x30) = g_ragdollHandles + index * 4;
				*reinterpret_cast<std::uint32_t*>(lists.data() + 0x40) = 1;
				RagdollLoop::func(reinterpret_cast<std::uintptr_t>(lists.data()));
				if (a_helper && Count())
					g_stats.ragdollHelped.fetch_add(1, std::memory_order_relaxed);
			}
		}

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

	bool TimingWanted() noexcept
	{
		const auto& config = Get();
		return config.threads || config.fanout || config.timing;
	}

	void Install()
	{
		if (REL::Module::IsVR())
			return;
		const auto& config = Get();
		if (TimingWanted()) {
			stl::detour_thunk<RagdollLoop>(REL::RelocationID(40360, 41373));
			if (!RagdollLoop::func.address())
				logger::error("[PhysicsCost] the Ragdoll animation loop's hook could not be installed");
		}
		if (config.threads) {
			g_processAllJobs = reinterpret_cast<ProcessAllJobs>(REL::RelocationID(63282, 64231).address());
			g_initMtStep = reinterpret_cast<InitMtStep>(REL::RelocationID(60570, 61418).address());
			g_finishMtStep = reinterpret_cast<FinishMtStep>(REL::RelocationID(60571, 61419).address());
			stl::detour_thunk<StepMultithreaded>(REL::RelocationID(60569, 61417));
			if (!StepMultithreaded::func.address()) {
				logger::error("[PhysicsCost] stepMultithreaded's hook could not be installed; CS_HAVOK_THREADS needs it");
			} else {
				stl::detour_thunk<SetSimType>(REL::RelocationID(75996, 77829));
				const auto queueCall = REL::RelocationID(77496, 79368).address() + REL::Relocate(0xE4, 0xF9);
				if (*reinterpret_cast<const std::uint8_t*>(queueCall) == 0xE8)
					stl::write_thunk_call<QueueCtor>(queueCall);
				else
					logger::error("[PhysicsCost] the job queue's construction call is not where expected; the multithreaded step will crash");
				// In case Engine::Initialize set it before plugins load.
				*reinterpret_cast<std::int32_t*>(REL::RelocationID(512241, 389099).address()) = 3;
			}
		}
		if (config.lease && Physics::GetSplit() == Physics::Split::Async) {
			// Before the lane's sync point (Physics installs first), so before the lane's Player3D and its UpdateThirdPerson.
			RenderGraph::Engine::MainTick::AddFirst("the Havok plugin lease", LeaseWait);
		}
		g_installed = true;
		logger::info("[PhysicsCost] threads {} ({} pool), ragdoll fan-out {}, lease {}, timing {}", config.threads, config.enginePool ? "engine" : "cs",
			config.fanout ? "on" : "off", config.lease ? "on (with async)" : "off", TimingWanted() ? "on" : "off");
	}

	void OnDataLoaded()
	{
		if (!g_installed)
			return;
		const auto& config = Get();
		// Havok allocates its TLS slots at its init, after plugins load.
		g_routerSlot = *reinterpret_cast<const DWORD*>(REL::RelocationID(520865, 407383).address());
		g_monitorSlot = *reinterpret_cast<const DWORD*>(REL::RelocationID(520876, 407394).address());
		g_numberSlot = *reinterpret_cast<const DWORD*>(REL::RelocationID(523027, 409563).address());
		logger::info("[PhysicsCost] Havok TLS slots: memory router {}, timer stream {}, thread number {}", g_routerSlot, g_monitorSlot, g_numberSlot);
		if (config.threads && (config.enginePool || StepMultithreaded::func.address())) {
			// The pool is made at the first multithreaded step with iNumThreads:HAVOK threads (SE 523015 / AE 409554 + 0x10): none for the
			// cs pool, whose helpers are host jobs.
			const auto simType = *reinterpret_cast<const std::int32_t*>(REL::RelocationID(512241, 389099).address());
			if (simType != 3)
				logger::warn("[PhysicsCost] the simulation type is {}, not 3: worlds step single-threaded", simType);
			if (const auto holder = *reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(523015, 409554).address()))
				*reinterpret_cast<std::int32_t*>(holder + 0x10) = config.enginePool ? static_cast<std::int32_t>(config.threads) - 1 : 0;
			else
				logger::warn("[PhysicsCost] Havok's job holder is not made; the pool keeps iNumThreads:HAVOK");
			logger::info("[PhysicsCost] the Havok world steps multithreaded on {} threads ({} pool)", config.threads, config.enginePool ? "Havok's" : "CS's host-job");
		}
		if (config.lease && Physics::GetSplit() == Physics::Split::Async) {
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
	}

	void Report(std::string_view a_segment)
	{
		if (!g_installed)
			return;
		const auto& s = g_stats;
		const auto per = [](std::uint64_t a_ns, std::uint64_t a_n) { return a_n ? a_ns / 1e6 / a_n : 0.0; };
		if (Get().threads)
			logger::info(
				"[PhysicsCost] segment '{}' multithreaded step ({} threads, {} pool): {} psi steps, {:.3f} ms each (max {:.3f}); helpers sent {}, joined {}, late {}, without "
				"Havok thread state {}, {:.3f} ms each in the queue; closing waited {:.4f} ms a psi step",
				a_segment, Get().threads, Get().enginePool ? "engine" : "cs", s.mtSteps.load(), per(s.mtNs.load(), s.mtSteps.load()), s.mtMaxNs.load() / 1e6, s.helpersSent.load(),
				s.helpersJoined.load(), s.helpersLate.load(), s.helpersNoState.load(), per(s.helperNs.load(), s.helpersJoined.load()), per(s.closeWaitNs.load(), s.mtSteps.load()));
		logger::info("[PhysicsCost] segment '{}' ragdoll animation loop: {} loops, {:.1f} actors a loop, {:.4f} ms a loop (max {:.3f}); fanned out {}, actors run by helpers {}, late helpers {}",
			a_segment, s.ragdollLoops.load(), s.ragdollLoops.load() ? static_cast<double>(s.ragdollActors.load()) / s.ragdollLoops.load() : 0.0,
			per(s.ragdollNs.load(), s.ragdollLoops.load()), s.ragdollMaxNs.load() / 1e6, s.ragdollFanned.load(), s.ragdollHelped.load(), s.ragdollLate.load());
		if (g_leaseOn.load())
			logger::info("[PhysicsCost] segment '{}' lease: {} checks, {} waits, {:.3f} ms mean, {:.3f} ms max", a_segment, s.leaseChecks.load(), s.leaseWaits.load(),
				per(s.leaseWaitNs.load(), s.leaseWaits.load()), s.leaseMaxNs.load() / 1e6);
	}

	void Reset()
	{
		auto& s = g_stats;
		for (auto* a : { &s.mtSteps, &s.mtNs, &s.mtMaxNs, &s.helpersSent, &s.helpersJoined, &s.helpersLate, &s.helpersNoState, &s.helperNs, &s.closeWaitNs, &s.ragdollLoops,
				 &s.ragdollActors, &s.ragdollNs, &s.ragdollMaxNs, &s.ragdollFanned, &s.ragdollHelped, &s.ragdollLate, &s.leaseChecks, &s.leaseWaits, &s.leaseWaitNs, &s.leaseMaxNs })
			a->store(0, std::memory_order_relaxed);
	}
}
