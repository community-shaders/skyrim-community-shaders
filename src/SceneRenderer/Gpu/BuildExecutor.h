#pragma once

// DCLF's pipeline work: ORGModuleServices' build pump on CS's executor, and the pipeline lane's serialized drain. Any thread.

#include <ORGModuleServices/Async/BuildPump.h>

namespace SceneRenderer
{
	using org::async::BuildKind;
	using org::async::kBuildKinds;
	using BuildPumpStats = org::async::BuildPumpStats;
	using ForegroundBuildProgress = org::async::ForegroundBuildProgress;

	/**
	 * @brief The executor of shader compiles and pipeline builds, a queue without bound. At most BuildWidth() run on the preparation pool,
	 * because a compile can block in DXC for seconds and the frame's jobs need the other workers. Background jobs also run them, on every
	 * free worker while no world frame renders, while a load hold keeps the world off screen and while play's builds are queued, else on a
	 * quarter. The startup step's builds are background ones, since a cold driver cache queues over a thousand.
	 */
	std::function<bool(std::function<void()>)> BuildSubmitter(BuildKind a_kind = BuildKind::Pipeline);

	/** @brief CS_DCLF_STATS: since the last call, by BuildKind, in ms. */
	BuildPumpStats TakeBuildPumpStats();

	/** @brief Half the preparation workers, at least one. */
	unsigned BuildWidth();

	/** @brief Any thread. Summed over the threads. */
	std::uint64_t BuildPumpBusyNanoseconds();

	/** @brief Any thread. Every kind but BuildKind::Background. The counts can lag each other by a task. */
	ForegroundBuildProgress GetForegroundBuildProgress();

	/** @brief The pipeline lane's drain, one pass at a time on the coordinator. A wake during a pass makes another. Before this, wakes do nothing. */
	void SetPipelineLaneDrain(void (*a_drain)());
	void WakePipelineLane();
}
