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
	 * @brief CS's one executor, on the scheduler it shares with other plugins (Scheduling::TaskFramework). Never destroyed, since joining
	 * threads in a DLL's static destruction is unreliable. The CPUs that the main and render threads don't need are split between the
	 * host threads of Skyrim's job lists and the oneTBB workers. Frame-critical jobs and the Coordinator and Scene strands run first,
	 * then Preparation, then Background (a quarter of the workers in world frames). Streaming has two blocking threads.
	 */
	Executor& SharedExecutor();

	/** @brief ORG's task service over the shared executor. Frame-critical work goes to the frame-critical jobs, the rest to Preparation. */
	std::shared_ptr<org::runtime::ITaskService> GraphTaskService();

	/** @brief Any thread. */
	bool OnExecutorThread();

	/** @brief Any thread. Whether this thread runs a job of a_class. */
	bool OnExecutorThread(org::async::TaskClass a_class);

	/** @brief The scope of work that nothing cancels as a whole. A job's own stop source cancels it. */
	const org::async::Scope& DetachedScope();

	/**
	 * @brief Runs a_job once, for work that nothing joins or cancels, such as a save or a cleanup. Blocking file or lock work goes to Streaming.
	 * False when the executor refused it.
	 */
	bool Detach(org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job);

	bool DetachAfter(std::chrono::steady_clock::duration a_delay, org::async::TaskClass a_class, std::string_view a_name, std::function<void()> a_job);

	using LaneDesc = org::async::LaneDesc;

	/** @brief Makes an empty refusal callback a fatal one that names the lane. */
	LaneDesc FatalOnRefusal(LaneDesc a_desc);

	/**
	 * @brief A lane on the shared executor: a_drain runs one pass at a time, and a wake during a pass runs one more. Stop drops a queued pass
	 * and waits for a running one. A refused task, unless a_desc handles it, or a drain that throws is fatal.
	 */
	class Lane : public org::async::Lane
	{
	public:
		Lane(LaneDesc a_desc, std::function<void()> a_drain) :
			org::async::Lane(SharedExecutor(), FatalOnRefusal(std::move(a_desc)), std::move(a_drain)) {}
	};

	/** @brief A lane that lives as long as the process, for work that a completion may wake during teardown. */
	org::async::SerializedTaskPump& MakeLane(LaneDesc a_desc, std::function<void()> a_drain);

	/** @brief A lane with a queue: each posted job runs once, in order. Stop drops the queued jobs and waits for a running one. */
	template <class Job>
	class JobLane : public org::async::JobLane<Job>
	{
	public:
		JobLane(LaneDesc a_desc, std::function<void(Job&)> a_run) :
			org::async::JobLane<Job>(SharedExecutor(), FatalOnRefusal(std::move(a_desc)), std::move(a_run)) {}
	};
}
