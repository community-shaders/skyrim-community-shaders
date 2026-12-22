#pragma once

// Executors for DCLF's pipeline work: ORGModuleServices' build pump (Async/BuildPump.h) on CS's executor, for compiles and
// builds, and the pipeline lane's serialized drain. Callable from any thread.

#include <ORGModuleServices/Async/BuildPump.h>

#include <cstdint>
#include <functional>
#include <memory>

namespace SceneRenderer
{
	using org::async::BuildKind;
	using org::async::kBuildKinds;
	using BuildPumpStats = org::async::BuildPumpStats;
	using ForegroundBuildProgress = org::async::ForegroundBuildProgress;
	/** @brief A build queued as BuildKind::Background: the startup pipeline step's, until play asks for it (Promote). */
	using BackgroundBuild = org::async::BackgroundBuild;

	/**
	 * @brief The executor shader compiles and pipeline builds run on. Tasks queue without bound. Stages and pipeline builds run
	 * on the preparation pool, at most BuildWidth() at once, because a compile can block in DXC for seconds and the frame's jobs
	 * need the other workers. Every kind also runs on the scheduler's Background jobs, as many at once as it allows, less the
	 * frame-critical jobs' workers and the preparation pool's builds: every worker while no world frame renders, while a load
	 * hold keeps the world off screen and while play's builds are queued (GetForegroundBuildProgress), else a quarter of them.
	 * Nothing waits for these tasks. A stale result is ignored by its generation.
	 */
	std::function<bool(std::function<void()>)> BuildSubmitter(BuildKind a_kind = BuildKind::Pipeline);

	/** @brief A submitter whose task queues as BuildKind::Background, or as BuildKind::Pipeline once a_handle was promoted. */
	std::function<bool(std::function<void()>)> BackgroundSubmitter(std::shared_ptr<BackgroundBuild> a_handle);

	/** @brief CS_DCLF_STATS: the pump's tasks since the last call, by BuildKind. Times in ms. */
	BuildPumpStats TakeBuildPumpStats();

	/** @brief How many foreground builds run at once. Half the preparation workers, at least one. */
	unsigned BuildWidth();

	/** @brief Any thread. The time every pump task ran so far, summed over the threads that ran them. */
	std::uint64_t BuildPumpBusyNanoseconds();

	/** @brief Any thread. Play's builds: every kind but BuildKind::Background. Read relaxed: the counts can lag each other by a task. */
	ForegroundBuildProgress GetForegroundBuildProgress();

	/**
	 * @brief Sets the pipeline lane's drain, run one pass at a time on the coordinator. Wakes coalesce, and a wake during a pass
	 * makes another pass. A wake before this is set runs an empty pass and its work waits for the next one.
	 */
	void SetPipelineLaneDrain(void (*a_drain)());
	void WakePipelineLane();
}
