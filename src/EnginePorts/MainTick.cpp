#include "EnginePorts/MainTick.h"

#include "Scheduling/EngineTrace.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <mutex>
#include <string>
#include <vector>

namespace RenderGraph::Engine::MainTick
{
	namespace Trace = Scheduling::EngineTrace;

	namespace
	{
		struct Callback
		{
			std::string name;
			std::function<void()> run;
			bool idle = false;  // runs only when the engine's frame jobs are joined (AddIdle)
		};

		struct Ticks
		{
			// Recursive, since a callback may run nested frames that reach the wait again.
			std::recursive_mutex mutex;
			std::vector<Callback> callbacks;
			std::size_t firstCount = 0;  // the AddFirst callbacks at the front
			bool installed = false;
			bool failed = false;
			bool ranAtPassStart = false;                       // RunIdle ran the idle callbacks in this update: the tick skips them
			std::chrono::steady_clock::time_point lastIdle{};  // the last tick that ran the idle callbacks
		};

		// The simulation lane's hooks: the wait's replacement and the test for jobs still running after it.
		std::atomic<WaitHook> g_waitHook{ nullptr };
		std::atomic<BusyTest> g_busy{ nullptr };
		std::atomic<IdleJoin> g_idleJoin{ nullptr };

		/**
		* @brief Whether this tick runs the idle callbacks. With jobs beside it, it ends them when they are done, or waits for them
		* when the idle callbacks were skipped too long; otherwise they are skipped again.
		*/
		bool IdleTick(Ticks& a_ticks)
		{
			const auto now = std::chrono::steady_clock::now();
			const auto busy = g_busy.load(std::memory_order_acquire);
			bool idle = !busy || !busy();
			if (!idle) {
				const auto join = g_idleJoin.load(std::memory_order_acquire);
				idle = join && join(now - a_ticks.lastIdle >= std::chrono::milliseconds(kIdleStarvedMs));
			}
			if (idle)
				a_ticks.lastIdle = now;
			return idle;
		}

		Ticks& Get()
		{
			static Ticks s_ticks;
			return s_ticks;
		}

		/** @brief Called only by Main::Update, on the main thread. */
		struct WaitForFrameJobs
		{
			static void thunk()
			{
				// A callback's nested frame reaches the wait again, inside the update that runs the callback.
				static int depth = 0;
				++depth;
				{
					const Trace::Scope traced(Trace::Part::FrameJobWait);
					const auto hook = g_waitHook.load(std::memory_order_acquire);
					if (!hook || !hook())
						func();
				}
				const StallProbe::Scope probe(StallProbe::CsPart::MainTick);
				auto& ticks = Get();
				std::scoped_lock lock(ticks.mutex);
				// Decided at the first idle callback, after the callbacks before it (the lane's sync point among them).
				std::optional<bool> idle;
				for (const auto& callback : ticks.callbacks) {
					// An idle callback waits for a tick with no engine job running beside it.
					if (callback.idle) {
						if (!idle) {
							// The idle join can wait for the simulation lane's tail.
							const StallProbe::SlowScope slow("main tick: idle join", nullptr, 1000);
							idle = !ticks.ranAtPassStart && IdleTick(ticks);
						}
						if (!*idle)
							continue;
					}
					const StallProbe::SlowScope slow(callback.name.c_str());
					const Trace::Scope traced(Trace::Part::Tick, callback.name.c_str());
					callback.run();
				}
				ticks.ranAtPassStart = false;
				if (!--depth)
					Trace::UpdateEnds(::Snapshot::LastGameId());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		bool Insert(std::string_view a_name, std::function<void()> a_callback, bool a_first, bool a_idle = false)
		{
			auto& ticks = Get();
			std::scoped_lock lock(ticks.mutex);
			if (!ticks.installed && !ticks.failed) {
				stl::detour_thunk<WaitForFrameJobs>(REL::RelocationID(34554, 35409));
				ticks.installed = WaitForFrameJobs::func.address() != 0;
				ticks.failed = !ticks.installed;
				if (ticks.installed)
					logger::info("[Main tick] hooked the frame-job wait (Main::Update), the main thread's point after the frame's jobs");
			}
			if (!ticks.installed) {
				logger::error("[Main tick] the frame-job wait is not hooked; {} does not run", a_name);
				return false;
			}
			const auto at = a_first ? ticks.callbacks.begin() + static_cast<std::ptrdiff_t>(ticks.firstCount) : ticks.callbacks.end();
			if (a_first)
				++ticks.firstCount;
			ticks.callbacks.insert(at, { std::string(a_name), std::move(a_callback), a_idle });
			return true;
		}
	}

	bool Add(std::string_view a_name, std::function<void()> a_callback)
	{
		return Insert(a_name, std::move(a_callback), false);
	}

	bool AddFirst(std::string_view a_name, std::function<void()> a_callback)
	{
		return Insert(a_name, std::move(a_callback), true);
	}

	bool AddIdle(std::string_view a_name, std::function<void()> a_callback)
	{
		return Insert(a_name, std::move(a_callback), false, true);
	}

	void SetWaitHook(WaitHook a_hook, BusyTest a_busy, IdleJoin a_join)
	{
		g_waitHook.store(a_hook, std::memory_order_release);
		g_busy.store(a_busy, std::memory_order_release);
		g_idleJoin.store(a_join, std::memory_order_release);
	}

	void RunIdle()
	{
		auto& ticks = Get();
		std::scoped_lock lock(ticks.mutex);
		if (!ticks.installed)
			return;
		const StallProbe::Scope probe(StallProbe::CsPart::MainTick);
		ticks.lastIdle = std::chrono::steady_clock::now();
		ticks.ranAtPassStart = true;
		for (const auto& callback : ticks.callbacks) {
			if (!callback.idle)
				continue;
			const StallProbe::SlowScope slow(callback.name.c_str());
			const Trace::Scope traced(Trace::Part::Tick, callback.name.c_str());
			callback.run();
		}
	}

	void WaitForFrameJobsOriginal()
	{
		if (WaitForFrameJobs::func.address())
			WaitForFrameJobs::func();
	}
}
