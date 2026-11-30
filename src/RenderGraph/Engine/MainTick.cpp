#include "RenderGraph/Engine/MainTick.h"

#include "StallProbe.h"

#include <mutex>
#include <string>
#include <vector>

namespace RenderGraph::Engine::MainTick
{
	namespace
	{
		struct Callback
		{
			std::string name;
			std::function<void()> run;
		};

		struct Ticks
		{
			// Recursive, since a callback may run nested frames that reach the wait again.
			std::recursive_mutex mutex;
			std::vector<Callback> callbacks;
			std::size_t firstCount = 0;  // the AddFront and AddFirst callbacks at the front
			bool front = false;          // an AddFront callback is the first
			bool installed = false;
			bool failed = false;
		};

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
				func();
				const StallProbe::Scope probe(StallProbe::CsPart::MainTick);
				auto& ticks = Get();
				std::scoped_lock lock(ticks.mutex);
				for (const auto& callback : ticks.callbacks) {
					const StallProbe::SlowScope slow(callback.name.c_str());
					callback.run();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		bool Insert(std::string_view a_name, std::function<void()> a_callback, bool a_first, bool a_front = false)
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
			if (a_front && ticks.front) {
				logger::error("[Main tick] {} asked for the front, which {} holds", a_name, ticks.callbacks.front().name);
				return false;
			}
			const auto at = a_front ? ticks.callbacks.begin() : a_first ? ticks.callbacks.begin() + static_cast<std::ptrdiff_t>(ticks.firstCount) : ticks.callbacks.end();
			if (a_first || a_front)
				++ticks.firstCount;
			ticks.front = ticks.front || a_front;
			ticks.callbacks.insert(at, { std::string(a_name), std::move(a_callback) });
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

	bool AddFront(std::string_view a_name, std::function<void()> a_callback)
	{
		return Insert(a_name, std::move(a_callback), true, true);
	}
}
