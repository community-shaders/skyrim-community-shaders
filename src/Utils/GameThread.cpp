#include "Utils/GameThread.h"

#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Simulation/Lane/Lane.h"

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace GameThread
{
	namespace
	{
		struct State
		{
			std::mutex mutex;
			std::vector<std::function<void()>> tasks;
			std::set<std::string, std::less<>> unsafe;  // ExpectWritable's names, logged once each
		};

		State& Get()
		{
			static State s_state;
			return s_state;
		}

		std::atomic<bool> g_installed{ false };
		thread_local std::uint32_t t_taskDepth = 0;
		thread_local std::uint32_t t_besideJobsDepth = 0;
		thread_local std::uint32_t t_uiFrameDepth = 0;

		/** @brief Whether this thread is running a queued task now. */
		bool InTask() noexcept
		{
			return t_taskDepth != 0;
		}

		/** @brief Main thread: whether engine jobs run beside it, in a BesideJobsScope or in the simulation lane's tail. */
		bool BesideJobs() noexcept
		{
			return t_besideJobsDepth != 0 || Simulation::Lane::TailOutstanding();
		}
	}

	void RunQueued()
	{
		std::vector<std::function<void()>> tasks;
		{
			auto& state = Get();
			std::scoped_lock lock(state.mutex);
			tasks.swap(state.tasks);
		}
		for (auto& task : tasks) {
			++t_taskDepth;
			task();
			--t_taskDepth;
		}
	}

	void Install()
	{
		if (g_installed.exchange(true))
			return;
		if (!RenderGraph::Engine::MainTick::AddIdle("the game-thread command queue", RunQueued))
			RenderGraph::Fatal("game-thread queue", "the frame-job wait is not hooked, so the UI's engine writes would never run");
	}

	bool CanWriteNow() noexcept
	{
		return InTask() || (::FrameAnchors::IsMainThread() && !InUiFrame() && !BesideJobs());
	}

	BesideJobsScope::BesideJobsScope() noexcept
	{
		++t_besideJobsDepth;
	}

	BesideJobsScope::~BesideJobsScope()
	{
		--t_besideJobsDepth;
	}

	void Queue(WriteName, std::function<void()> a_task)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.tasks.push_back(std::move(a_task));
	}

	void Write(WriteName a_what, std::function<void()> a_task)
	{
		if (CanWriteNow())
			a_task();
		else
			Queue(a_what, std::move(a_task));
	}

	UiFrameScope::UiFrameScope() noexcept
	{
		++t_uiFrameDepth;
	}

	UiFrameScope::~UiFrameScope()
	{
		--t_uiFrameDepth;
	}

	bool InUiFrame() noexcept
	{
		return t_uiFrameDepth != 0;
	}

	void ExpectWritable(std::string_view a_what)
	{
		if (InTask())
			return;
		const bool mainUnsafe = ::FrameAnchors::IsMainThread() && (InUiFrame() || BesideJobs());
		if (!mainUnsafe && !RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			return;
		{
			auto& state = Get();
			std::scoped_lock lock(state.mutex);
			if (!state.unsafe.emplace(a_what).second)
				return;
		}
		const char* where = InUiFrame() ? "the ImGui frame" : mainUnsafe ? "the main thread beside the frame's jobs" :
		                                                                   "the render thread";
		logger::error("[GameThread] an engine write from {} outside GameThread::Queue and Write: {}", where, a_what);
	}
}
