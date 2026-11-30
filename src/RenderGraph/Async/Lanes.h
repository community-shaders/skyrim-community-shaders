#pragma once

#include "RenderGraph/Async/Executor.h"

#include <ORGModuleServices/Async/Lanes.h>
#include <ORGModuleServices/Async/SerializedTaskPump.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>

namespace org::runtime
{
	class ITaskService;
}

namespace RenderGraph::Frame
{
	/**
	 * @brief CS's one executor: OMS's oneTBB scheduler (cpu-scheduling.md). Made on first use and never destroyed, because joining
	 * threads in a DLL's static destruction is unreliable. The process's CPUs less the hot threads (the main thread, and the render
	 * thread or DXVK's command-stream thread in graph mode) are split between the host threads that run Skyrim's job lists
	 * (Scheduling::EngineJobs) and the oneTBB workers. Frame-critical jobs and the Coordinator and Scene strands run at high priority,
	 * Preparation at normal, Background at low (a quarter of the workers, all while no world frame renders), Streaming on two
	 * blocking threads at the lowest priority. Host threads also take Preparation jobs while no list waits.
	 */
	Executor& SharedExecutor();

	/**
	 * @brief ORG's task service (org::Runtime::Desc::tasks) over the shared executor, so ORG starts no threads of its own.
	 * OMS's org::async::CreateSchedulerTaskService: frame-critical work goes to the frame-critical jobs, everything else to Preparation,
	 * never to the blocking lane. A task that throws is fatal. Made on first use and never destroyed.
	 */
	std::shared_ptr<org::runtime::ITaskService> OrgTaskService();

	/** @brief The shared executor's oneTBB workers (not the host threads). */
	unsigned SharedWorkers();

	/** @brief Any thread. Whether the calling thread is one of the shared executor's. */
	bool OnExecutorThread();

	/** @brief Any thread. Whether the calling thread runs a job of a_class. */
	bool OnExecutorThread(org::async::TaskClass a_class);

	/**
	 * @brief Runs a_job once on the shared executor in a_class, in a scope that is never cancelled or waited for: work nothing joins,
	 * such as a save, a one-shot cleanup or a periodic tick (each tick posts the next). Blocking file or lock work goes to Streaming.
	 * False when the executor refused it.
	 */
	bool Detach(org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job);

	/** @brief Detach, after a_delay. */
	bool DetachAfter(std::chrono::steady_clock::duration a_delay, org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job);

	/** @brief What a lane runs on. An empty refusal callback is fatal on CS's lanes. */
	using LaneDesc = org::async::LaneDesc;

	/** @brief a_desc, with an empty refusal callback replaced by a fatal one naming the lane. */
	LaneDesc FatalOnRefusal(LaneDesc a_desc);

	/**
	 * @brief A lane on the shared executor (org::async::Lane): a_drain runs one pass at a time. Wakes coalesce, and a wake during a pass
	 * runs one more. Stop drops its queued pass and waits for a running one. A refused task or a drain that throws is fatal unless
	 * the desc has its own refusal callback.
	 */
	class Lane : public org::async::Lane
	{
	public:
		Lane(LaneDesc a_desc, std::function<void()> a_drain) :
			org::async::Lane(SharedExecutor(), FatalOnRefusal(std::move(a_desc)), std::move(a_drain)) {}
	};

	/**
	 * @brief A lane that lives as long as the process, on the shared executor. Use it for work that a completion may still wake while
	 * the process tears down. Returns its pump.
	 */
	org::async::SerializedTaskPump& MakeLane(LaneDesc a_desc, std::function<void()> a_drain);

	/**
	 * @brief A lane with a queue on the shared executor (org::async::JobLane): each posted job runs once, in post order, one at a time.
	 * Stop drops the queued jobs and waits for a running one.
	 */
	template <class Job>
	class JobLane : public org::async::JobLane<Job>
	{
	public:
		JobLane(LaneDesc a_desc, std::function<void(Job&)> a_run) :
			org::async::JobLane<Job>(SharedExecutor(), FatalOnRefusal(std::move(a_desc)), std::move(a_run)) {}
	};
}
