#include "SceneRenderer/Gpu/BuildExecutor.h"

#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Observe/Observation.h"

#include <ORGModuleServices/Async/SerializedTaskPump.h>

namespace SceneRenderer
{
	namespace
	{
		org::async::BuildPump& Pump()
		{
			// Never destroyed: builds may still complete while the process tears down.
			static auto* pump = new org::async::BuildPump({
				.dispatch =
					[](org::async::BuildPool a_pool, std::function<void()> a_run) {
						const bool foreground = a_pool == org::async::BuildPool::Foreground;
						::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(),
							foreground ? ::RenderGraph::Frame::Executor::Preparation : ::RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu,
							foreground ? "DCLF builds" : "DCLF background builds", [run = std::move(a_run)](const org::async::TaskContext&) { run(); });
					},
				.width =
					[](org::async::BuildPool a_pool) {
						if (a_pool == org::async::BuildPool::Foreground)
							return BuildWidth();
						// A worker moves to a frame-critical job only when its running job ends, and a build runs for hundreds of milliseconds. So the
						// frame-critical jobs' share of workers stays free. Play's builds run in the foreground pool and count against the same workers.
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

	unsigned BuildWidth()
	{
		return (std::max)(1u, ::RenderGraph::Frame::SharedExecutor().Workers() / 2);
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
			// Never destroyed, as the pump.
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
