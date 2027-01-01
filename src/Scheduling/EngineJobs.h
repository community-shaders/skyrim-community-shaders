#pragma once

#include <cstdint>

#include <tsf/tsf_engine.h>

// What CS needs from Skyrim's job lists, which SSETaskSchedulingFramework runs as tasks on the scheduler's host threads. The framework checks every list
// round against the engine's own bookkeeping, and a mismatch is fatal.

namespace Scheduling::EngineJobs
{
	/** @brief Main thread, at kPostLoad after the election, before Main's init makes the JobThreads, so every list is seen from its first Begin. */
	void Attach(const TSF_EngineJobsApi& a_api);

	/** @brief Whether the calling thread runs a job list's entries now: a host thread, or a list's Begin thread. Any thread. */
	bool InJob() noexcept;

	/** @brief Whether the job lists run as tasks. Any thread. */
	bool Installed() noexcept;

	/** @brief The name of a list that began at least once. Any thread. */
	const char* ListName(std::uint32_t a_list) noexcept;
}
