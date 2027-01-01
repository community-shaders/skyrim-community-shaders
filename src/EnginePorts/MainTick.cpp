#include "EnginePorts/MainTick.h"

#include <optional>
#include <vector>

namespace RenderGraph::Engine::MainTick
{
	namespace
	{
		struct Callback
		{
			std::function<void()> run;
			bool idle = false;  // AddIdle
		};

		struct Ticks
		{
			std::vector<Callback> callbacks;  // fixed after plugin load, so a callback's nested frame may walk it again
			std::size_t firstCount = 0;
			bool ranAtPassStart = false;  // RunIdle ran
		};

		WaitHook g_waitHook = nullptr;
		BusyTest g_busy = nullptr;

		Ticks& Get()
		{
			static Ticks s_ticks;
			return s_ticks;
		}

		struct WaitForFrameJobs
		{
			static void thunk()
			{
				if (!g_waitHook || !g_waitHook())
					func();
				auto& ticks = Get();
				// Decided at the first idle callback, after the lane's sync point.
				std::optional<bool> idle;
				for (const auto& callback : ticks.callbacks) {
					if (callback.idle) {
						if (!idle)
							idle = !ticks.ranAtPassStart && (!g_busy || !g_busy());
						if (!*idle)
							continue;
					}
					callback.run();
				}
				ticks.ranAtPassStart = false;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool Insert(std::string_view a_name, std::function<void()> a_callback, bool a_first, bool a_idle = false)
		{
			auto& ticks = Get();
			static const bool installed = [] {
				stl::detour_thunk<WaitForFrameJobs>(REL::RelocationID(34554, 35409));
				if (!WaitForFrameJobs::func.address())
					return false;
				logger::info("[Main tick] hooked the frame-job wait (Main::Update), the main thread's point after the frame's jobs");
				return true;
			}();
			if (!installed) {
				logger::error("[Main tick] the frame-job wait is not hooked; {} does not run", a_name);
				return false;
			}
			const auto at = a_first ? ticks.callbacks.begin() + static_cast<std::ptrdiff_t>(ticks.firstCount) : ticks.callbacks.end();
			if (a_first)
				++ticks.firstCount;
			ticks.callbacks.insert(at, { std::move(a_callback), a_idle });
			return true;
		}
	}

	bool Add(std::string_view a_name, std::function<void()> a_callback) { return Insert(a_name, std::move(a_callback), false); }

	bool AddFirst(std::string_view a_name, std::function<void()> a_callback) { return Insert(a_name, std::move(a_callback), true); }

	bool AddIdle(std::string_view a_name, std::function<void()> a_callback) { return Insert(a_name, std::move(a_callback), false, true); }

	void SetWaitHook(WaitHook a_hook, BusyTest a_busy)
	{
		g_waitHook = a_hook;
		g_busy = a_busy;
	}

	void RunIdle()
	{
		auto& ticks = Get();
		ticks.ranAtPassStart = true;
		for (const auto& callback : ticks.callbacks)
			if (callback.idle)
				callback.run();
	}

	void WaitForFrameJobsOriginal()
	{
		if (WaitForFrameJobs::func.address())
			WaitForFrameJobs::func();
	}
}
