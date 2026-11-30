// Lanes: CS's shared scheduler and the lanes that run on it.
#include "RenderGraph/Async/Lanes.h"

#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Switches.h"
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
		// The threads outside the scheduler that run most of the time (cpu-scheduling.md, S-5): the main thread, and in graph mode
		// the native render thread or guest's DXVK command-stream thread. GraphMode is read once and is set at plugin load, before
		// the scheduler's first use.
		unsigned HotThreads()
		{
			return Engine::GraphMode() ? 2u : 1u;
		}

		/**
		 * @brief CS_SCHED_STATS=1: every 10 s, how long the enqueues from threads outside the arenas took (cpu-scheduling.md, Q-4: a
		 * launcher thread only if their 99th percentile passes 0.1 ms), how busy the workers and host threads were, how often work
		 * waited while a thread that could take it idled (the timer thread samples it every millisecond), and each job class's runs
		 * and waits. A delayed job on the scheduler, so it adds no thread.
		 */
		void Report(Executor& a_executor, org::async::Scope a_scope)
		{
			// The statistics at the last report; zero before the first.
			static Executor::Statistics last = [] {
				Executor::Statistics zero;
				for (auto* row : { &zero.runs, &zero.runNanoseconds, &zero.waitNanoseconds, &zero.maxWaitNanoseconds, &zero.runnerStarts })
					row->assign(Executor::kRows, 0);
				return zero;
			}();
			auto stats = a_executor.GetStatistics();
			std::array<std::uint64_t, Executor::kEnqueueBuckets> delta{};
			std::uint64_t total = 0;
			for (std::size_t b = 0; b < delta.size(); ++b) {
				delta[b] = stats.externalEnqueues[b] - last.externalEnqueues[b];
				total += delta[b];
			}
			// The upper bound of the bucket that holds a percentile: bucket b is under 2^b microseconds.
			const auto percentile = [&](double a_share) {
				std::uint64_t seen = 0;
				for (std::size_t b = 0; b < delta.size(); ++b) {
					seen += delta[b];
					if (static_cast<double>(seen) >= a_share * static_cast<double>(total))
						return std::uint64_t(1) << b;
				}
				return std::uint64_t(1) << (delta.size() - 1);
			};
			if (total)
				logger::info("[Scheduler] external enqueues in 10 s: {}, p50 under {} us, p99 under {} us, max since start {:.1f} us", total,
					percentile(0.5), percentile(0.99), static_cast<double>(stats.maxExternalEnqueueNanoseconds) / 1000.0);
			constexpr double kWindow = 10e9;
			const auto cores = [&](std::uint64_t a_now, std::uint64_t a_then) { return static_cast<double>(a_now - a_then) / kWindow; };
			const auto& o = stats.occupancy;
			const auto& lo = last.occupancy;
			const double samples = static_cast<double>(o.samples - lo.samples);
			const auto share = [&](std::uint64_t a_now, std::uint64_t a_then) { return samples > 0 ? 100.0 * static_cast<double>(a_now - a_then) / samples : 0.0; };
			const auto mean = [&](std::uint64_t a_now, std::uint64_t a_then) { return samples > 0 ? static_cast<double>(a_now - a_then) / samples : 0.0; };
			logger::info(
				"[Scheduler] 10 s: workers in jobs {:.2f} cores of {} (sampled mean {:.2f} busy); host threads in host jobs {:.2f} cores, in Preparation "
				"jobs {:.2f} cores ({} jobs; sampled {:.2f} / {:.2f}); waiting jobs (sampled mean): frame-critical and Preparation {:.2f}, host {:.2f}; "
				"of {:.0f} samples, host jobs waited beside an idle worker {:.1f}%, frame-critical or Preparation jobs beside an idle worker {:.1f}%, "
				"Preparation jobs beside an idle host thread that may take them {:.1f}%",
				cores(stats.workerBusyNanoseconds, last.workerBusyNanoseconds), a_executor.Workers(), mean(o.workersBusy, lo.workersBusy),
				cores(stats.hostJobNanoseconds, last.hostJobNanoseconds), cores(stats.hostPreparationNanoseconds, last.hostPreparationNanoseconds),
				stats.hostPreparationJobs - last.hostPreparationJobs, mean(o.hostsInHostJobs, lo.hostsInHostJobs), mean(o.hostsInPreparation, lo.hostsInPreparation),
				mean(o.jobsWaiting, lo.jobsWaiting), mean(o.hostJobsWaiting, lo.hostJobsWaiting), samples, share(o.hostJobsWaitWorkerIdle, lo.hostJobsWaitWorkerIdle),
				share(o.jobsWaitWorkerIdle, lo.jobsWaitWorkerIdle), share(o.preparationWaitsHostIdle, lo.preparationWaitsHostIdle));
			static constexpr std::array<const char*, Executor::kRows> kRowNames{ "Coordinator", "Preparation", "Scene", "Streaming", "Background", "frame-critical", "host" };
			std::string rows;
			for (std::size_t r = 0; r < Executor::kRows; ++r) {
				const auto runs = stats.runs[r] - last.runs[r];
				if (!runs)
					continue;
				const double run = static_cast<double>(stats.runNanoseconds[r] - last.runNanoseconds[r]) / static_cast<double>(runs) / 1000.0;
				const double wait = static_cast<double>(stats.waitNanoseconds[r] - last.waitNanoseconds[r]) / static_cast<double>(runs) / 1000.0;
				rows += fmt::format("{}{} {} runs, {:.0f} us run, {:.0f} us wait (max since start {:.1f} ms), {} runners started", rows.empty() ? "" : "; ",
					kRowNames[r], runs, run, wait, static_cast<double>(stats.maxWaitNanoseconds[r]) / 1e6, stats.runnerStarts[r] - last.runnerStarts[r]);
			}
			if (!rows.empty())
				logger::info("[Scheduler] 10 s jobs (mean per job): {}", rows);
			last = std::move(stats);
			if (!a_executor.ScheduleAfter(a_scope, std::chrono::seconds(10), Executor::Preparation.lane, Executor::Preparation.domain,
					"scheduler statistics", [&a_executor, a_scope](const org::async::TaskContext&) { Report(a_executor, a_scope); }))
				RenderGraph::Fatal("scheduler", "the statistics report was refused");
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
			const bool stats = Switches::On("CS_SCHED_STATS");
			desc.hostThreads = Scheduling::EngineJobs::HostThreads(free);
			desc.workers = free > desc.hostThreads + 2 ? free - desc.hostThreads : 2u;
			desc.sampleOccupancy = stats;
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
			if (stats)
				Report(*made, made->CreateScope("scheduler statistics"));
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
