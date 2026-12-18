// Lanes: CS's shared scheduler and the lanes that run on it.
#include "RenderGraph/Async/Lanes.h"

#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"
#include "Scheduling/EngineJobs.h"

#include <ORGModuleServices/Async/SchedulerTaskService.h>
#include <Render/Runtime/ITaskService.h>

#include <array>
#include <chrono>
#include <string>
#include <string_view>

namespace RenderGraph::Frame
{
	namespace
	{
		// The threads outside the scheduler that run most of the time: the main thread, and in graph mode
		// the native render thread or guest's DXVK command-stream thread. GraphMode is read once and is set at plugin load, before
		// the scheduler's first use.
		unsigned HotThreads()
		{
			return Engine::GraphMode() ? 2u : 1u;
		}
	}

	unsigned SharedWorkers()
	{
		return SharedExecutor().Workers();
	}

	Executor& SharedExecutor()
	{
		// Never destroyed, because joining threads in a DLL's static destruction, under the loader lock after ExitProcess ended them, is unreliable.
		static auto* executor = [] {
			Executor::Desc desc;
			const unsigned hot = HotThreads();
			desc.hotThreads = hot;
			desc.namePrefix = "CS";
			// Skyrim's job lists (Scheduling::EngineJobs) run on host threads, a fixed set out of the workers, which take Preparation
			// jobs while no list waits (one stays free for the lists). Two workers stay at least: a frame values job may wait for its
			// turn behind another frame job, which then needs a second worker.
			const unsigned free = Executor::DefaultWorkers(desc.hotThreads);
			desc.hostThreads = Scheduling::EngineJobs::HostThreads(free);
			desc.workers = free > desc.hostThreads + 2 ? free - desc.hostThreads : 2u;
			auto* made = new Executor(std::move(desc));
			// No world frame renders before the first one does: the startup compiles may take every worker (Q-2). FrameDriver sets it
			// from each render frame's snapshot from then on.
			made->SetBackgroundWide(true);
			// cs-test reads the CPU count from this line and checks it against the run's affinity.
			logger::info(
				"[Scheduler] oneTBB: {} CPUs, {} workers ({} hot threads); at once: {} frame-critical, {} preparation, {} background ({} while no world "
				"frame renders) jobs; {} host threads for Skyrim's job lists, which also take preparation jobs (all but one); {} blocking threads",
				Executor::ProcessCpus(), made->Workers(), hot, made->FrameJobs(), made->Workers(Executor::Preparation.domain), made->BackgroundLimit(),
				made->Workers(), made->HostJobs(), made->Workers(Executor::Streaming.domain));
			return made;
		}();
		return *executor;
	}

	bool OnExecutorThread()
	{
		return Executor::OnSchedulerThread();
	}

	bool OnExecutorThread(org::async::TaskClass a_class)
	{
		const auto current = Executor::CurrentClass();
		return current && current->domain == a_class.domain;
	}

	std::shared_ptr<org::runtime::ITaskService> OrgTaskService()
	{
		// Never destroyed, as the scheduler it runs on.
		// A task that throws is fatal. ORG's tasks never go to the blocking lane: its jobs may wait on the graph's locks (a texture
		// window's immediate submission waits for the sequencer), and an ORG task behind them, such as a command-list pool's reset that a
		// submission waits for while it holds the sequencer, deadlocked the render thread.
		static auto* service = new std::shared_ptr<org::runtime::ITaskService>(org::async::CreateSchedulerTaskService(SharedExecutor(),
			{ [](std::string_view a_error) { RenderGraph::Fatal("ORG task", a_error); } }));
		return *service;
	}

	namespace
	{
		const org::async::Scope& DetachedScope()
		{
			// Never cancelled or waited for, as the executor is never destroyed.
			static const auto* scope = new org::async::Scope(SharedExecutor().CreateScope("CS detached work"));
			return *scope;
		}
	}

	bool Detach(org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job)
	{
		return SharedExecutor().Dispatch(DetachedScope(), a_class, org::async::TaskDispatch::Cpu, a_name,
			[job = std::move(a_job)](const org::async::TaskContext&) { job(); });
	}

	bool DetachAfter(std::chrono::steady_clock::duration a_delay, org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job)
	{
		return SharedExecutor().DispatchAfter(DetachedScope(), a_delay, a_class, a_name, [job = std::move(a_job)](const org::async::TaskContext&) { job(); });
	}

	LaneDesc FatalOnRefusal(LaneDesc a_desc)
	{
		if (!a_desc.refused)
			a_desc.refused = [name = a_desc.name] {
				RenderGraph::Fatal("lanes", fmt::format("the {} lane stopped: its task was refused or its work threw", name));
			};
		return a_desc;
	}

	org::async::SerializedTaskPump& MakeLane(LaneDesc a_desc, std::function<void()> a_drain)
	{
		// Never destroyed: a completion may still wake it while the process tears down.
		return org::async::MakeLane(SharedExecutor(), FatalOnRefusal(std::move(a_desc)), std::move(a_drain));
	}
}
