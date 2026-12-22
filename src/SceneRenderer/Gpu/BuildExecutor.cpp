// The build pump on CS's executor, and the pipeline lane.

#include "SceneRenderer/Gpu/BuildExecutor.h"

#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Observe/Observation.h"
#include "RenderGraph/Async/Lanes.h"

#include <algorithm>
#include <atomic>
#include <utility>

#include <ORGModuleServices/Async/SerializedTaskPump.h>

namespace SceneRenderer
{
	namespace
	{
		/**
		 * @brief Foreground runners are Preparation jobs, at most BuildWidth() at once. Background runners are Background jobs, at
		 * most the executor's BackgroundLimit() at once, less the frame-critical jobs' workers and the foreground runners'. The
		 * executor widens Background to every worker while no world frame renders (the main menu and loading screens), while a load
		 * hold keeps the world off screen and while play's builds are queued, and narrows it otherwise. So the startup pipeline step
		 * builds on every worker at the menu, play's builds take every spare worker until they are done, and the idle pump stays out
		 * of the frame's way.
		 * With a cold driver cache the startup pipeline step queues over a thousand builds of 50-300 ms, which is why they are
		 * background builds.
		 */
		org::async::BuildPump& Pump()
		{
			// Never destroyed, because builds may still complete while the process tears down.
			static auto* pump = new org::async::BuildPump({
				.dispatch =
					[](org::async::BuildPool a_pool, std::function<void()> a_run) {
						const bool foreground = a_pool == org::async::BuildPool::Foreground;
						::RenderGraph::Frame::SharedExecutor().Dispatch(SceneScheduler::Scope(),
							foreground ? ::RenderGraph::Frame::Executor::Preparation : ::RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu,
							foreground ? "DCLF builds" : "DCLF background builds", [run = std::move(a_run)](const org::async::TaskContext&) { run(); });
					},
				.width =
					[](org::async::BuildPool a_pool) {
						if (a_pool == org::async::BuildPool::Foreground)
							return BuildWidth();
						// A worker moves to a frame-critical job only when its running job ends, and a build runs for hundreds of
						// milliseconds. With every worker in a build, the frames under a load hold took up to a second each, so the
						// frame-critical jobs' share of workers stays free. Play's builds run in the foreground pool too, so its runners
						// count against the same workers.
						auto& executor = ::RenderGraph::Frame::SharedExecutor();
						const unsigned kept = executor.FrameJobs() + (GetForegroundBuildProgress().active ? BuildWidth() : 0u);
						const unsigned spare = executor.Workers() > kept ? executor.Workers() - kept : 1u;
						return (std::max)(1u, (std::min)(executor.BackgroundLimit(), spare));
					},
				.recordStats = [] { return DCLF::Diagnostics::Observe().stats; },
			});
			return *pump;
		}
	}

	std::function<bool(std::function<void()>)> BackgroundSubmitter(std::shared_ptr<BackgroundBuild> a_handle)
	{
		return org::async::BackgroundSubmitter(Pump(), std::move(a_handle));
	}

	unsigned BuildWidth()
	{
		return (std::max)(1u, ::RenderGraph::Frame::SharedWorkers() / 2);
	}

	std::uint64_t BuildPumpBusyNanoseconds()
	{
		return Pump().BusyNanoseconds();
	}

	ForegroundBuildProgress GetForegroundBuildProgress()
	{
		return Pump().Progress();
	}

	std::function<bool(std::function<void()>)> BuildSubmitter(BuildKind a_kind)
	{
		return Pump().Submitter(a_kind);
	}

	BuildPumpStats TakeBuildPumpStats()
	{
		return Pump().TakeStats();
	}

	namespace
	{
		std::atomic<void (*)()> laneDrain{ nullptr };

		org::async::SerializedTaskPump& Lane()
		{
			// Never destroyed, because completions may still arrive while the process tears down.
			static auto& lane = ::RenderGraph::Frame::MakeLane(
				{ "DCLF pipeline lane", ::RenderGraph::Frame::Executor::Coordinator, org::async::TaskDispatch::Cpu },
				[] {
					if (auto* drain = laneDrain.load(std::memory_order_acquire))
						drain();
				});
			return lane;
		}
	}

	void SetPipelineLaneDrain(void (*a_drain)())
	{
		laneDrain.store(a_drain, std::memory_order_release);
		WakePipelineLane();
	}

	void WakePipelineLane()
	{
		(void)Lane().Notify();
	}
}
