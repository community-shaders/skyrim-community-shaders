#include "Utils/GameThread.h"

#include "StallProbe.h"

#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Engine/Native/RenderThread.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Testing/Testing.h"

#include <array>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace GameThread
{
	namespace
	{
		struct Task
		{
			std::string what;
			std::function<void()> run;
		};

		struct Queue
		{
			std::mutex mutex;
			std::vector<Task> tasks;
			std::set<std::string, std::less<>> unsafe;                // ExpectWritable's names, logged once each
			std::array<bool, kWriteSpecs.size()> besideJobsLogged{};  // the writes a BesideJobsScope queued, logged once each
		};

		Queue& Get()
		{
			static Queue s_queue;
			return s_queue;
		}

		std::atomic<bool> g_installed{ false };
		std::atomic<bool> g_inline{ false };  // VR: no main tick, so tasks run where queued
		std::atomic<std::uint64_t> g_unsafe{ 0 };
		std::atomic<std::uint64_t> g_besideJobsQueued{ 0 };  // writes a BesideJobsScope queued, for the test report
		thread_local std::uint32_t t_taskDepth = 0;
		thread_local std::uint32_t t_besideJobsDepth = 0;

		void RunTask(Task& a_task)
		{
			++t_taskDepth;
			const StallProbe::SlowScope slow(a_task.what.c_str());
			a_task.run();
			--t_taskDepth;
		}

		/** @brief Queues a_task for the next main tick (VR: runs it now). */
		void Enqueue(std::string_view a_what, std::function<void()> a_task)
		{
			if (g_inline.load(std::memory_order_acquire)) {
				Task task{ std::string(a_what), std::move(a_task) };
				RunTask(task);
				return;
			}
			auto& queue = Get();
			std::scoped_lock lock(queue.mutex);
			queue.tasks.push_back({ std::string(a_what), std::move(a_task) });
		}

		/** @brief The main tick: runs the tasks queued so far, in order. */
		void RunTasks()
		{
			std::vector<Task> tasks;
			{
				auto& queue = Get();
				std::scoped_lock lock(queue.mutex);
				tasks.swap(queue.tasks);
			}
			for (auto& task : tasks)
				RunTask(task);
		}
	}

	void Install()
	{
		if (g_installed.exchange(true))
			return;
		if (REL::Module::IsVR()) {
			g_inline.store(true, std::memory_order_release);
			logger::info("[GameThread] VR has no main tick: game-thread tasks run where they are queued");
			RunTasks();
			return;
		}
		if (!RenderGraph::Engine::MainTick::AddIdle("the game-thread command queue", RunTasks))
			RenderGraph::Fatal("game-thread queue", "the frame-job wait is not hooked, so the UI's engine writes would never run");
		::Testing::RegisterExitReport([] {
			::Testing::SetReport("unsafe_engine_writes", g_unsafe.load(std::memory_order_relaxed));
			::Testing::SetReport("beside_jobs_writes", g_besideJobsQueued.load(std::memory_order_relaxed));
		});
	}

	bool InTask() noexcept
	{
		return t_taskDepth != 0;
	}

	bool CanWriteNow() noexcept
	{
		return InTask() || (::FrameAnchors::IsMainThread() && !InUiFrame() && t_besideJobsDepth == 0);
	}

	BesideJobsScope::BesideJobsScope() noexcept
	{
		++t_besideJobsDepth;
	}

	BesideJobsScope::~BesideJobsScope()
	{
		--t_besideJobsDepth;
	}

	void Write(GameWrite a_write, std::function<void()> a_task)
	{
		const auto& spec = Spec(a_write);
		if (spec.lands == Lands::kNowOrMainTick && CanWriteNow()) {
			a_task();
			return;
		}
		if (t_besideJobsDepth != 0 && ::FrameAnchors::IsMainThread() && !InUiFrame() && !InTask()) {
			g_besideJobsQueued.fetch_add(1, std::memory_order_relaxed);
			bool first = false;
			{
				auto& queue = Get();
				std::scoped_lock lock(queue.mutex);
				first = !std::exchange(queue.besideJobsLogged[static_cast<std::size_t>(a_write)], true);
			}
			if (first)
				logger::info("[GameThread] queued from beside the frame's jobs (it lands at the main tick): {}", spec.what);
		}
		Enqueue(spec.what, std::move(a_task));
	}

	UiFrameScope::UiFrameScope() noexcept
	{
		Snapshot::EngineReads::EnterUiFrame();
	}

	UiFrameScope::~UiFrameScope()
	{
		Snapshot::EngineReads::LeaveUiFrame();
	}

	bool InUiFrame() noexcept
	{
		return Snapshot::EngineReads::InUiFrame();
	}

	void ExpectWritable(std::string_view a_what)
	{
		if (InTask())
			return;
		const bool mainUnsafe = ::FrameAnchors::IsMainThread() && (InUiFrame() || t_besideJobsDepth != 0);
		if (!mainUnsafe && !RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			return;
		g_unsafe.fetch_add(1, std::memory_order_relaxed);
		{
			auto& queue = Get();
			std::scoped_lock lock(queue.mutex);
			if (!queue.unsafe.emplace(a_what).second)
				return;
		}
		const char* where = InUiFrame() ? "the ImGui frame" : mainUnsafe ? "the render half beside the frame's jobs" :
		                                                                   "the render thread";
		logger::error("[GameThread] an engine write from {} outside GameThread::Write: {}", where, a_what);
		if (::Testing::Configured())
			RenderGraph::Fatal("game-thread queue", std::format("engine state was written from {} outside GameThread::Write: {}", where, a_what));
	}

	std::uint64_t UnsafeWrites() noexcept
	{
		return g_unsafe.load(std::memory_order_relaxed);
	}
}
