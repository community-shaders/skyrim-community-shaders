#pragma once

#include <atomic>
#include <cstdint>

// Skyrim's job lists as tasks on CS's scheduler.
//
// The engine's job system is id Tech 5's job lists: JobList::Begin hands a list to Submit, which runs it inline or
// dispatches it (NotifyJobThreadForBegin). A worker signs up, runs RunJobsInternal, which claims entries one at a time and
// calls fn(data), and signs off. JobList::Finish waits for the list and clears it.
//
// Dispatch makes a list into tasks on the scheduler's host threads: each signs up, runs the list and signs off, and a task that
// passes a sync point others stalled at enqueues one task for each of them, within a bound per round. The host threads are a
// fixed set, because the engine keeps per-thread state in tables of fixed size (TES's per-thread task queues hold 10, AE 13238),
// so the oneTBB workers, any of which may take any task, cannot run the lists. The wait is replaced whole: a host thread runs
// the list's unclaimed entries, as a JobThread helps, then every waiter blocks on the list's progress, never spinning. Main's
// init makes one JobThread, which no list reaches. Host threads get the scrap heap and Havok's thread memory before their first
// job.
//
// Every list round (Begin to its Clear) is still counted and checked against the engine's own bookkeeping: every entry before
// the end marker claimed and run once, every signal count at zero, every sign-up signed off. With the stall probe on (AE), the
// probe's frame-job thunks are compared with the hook's counts at each update's end. A mismatch is fatal. Installed in every
// mode, not in VR.

namespace Scheduling::EngineJobs
{
	/** @brief The most threads a list runs on: Skyrim's frame and dynamic lists ask for 6 workers (AE 0x142011e48). */
	inline constexpr unsigned kListThreads = 6;

	/**
	* @brief The scheduler's host threads for a_workers workers (before the host threads come out of them): half, at least 2 and
	* at most kListThreads, and 3 for 2 workers; 0 when Install wrote nothing. Any thread, after Install.
	*/
	unsigned HostThreads(unsigned a_workers) noexcept;

	/**
	* @brief Writes the hooks and raises the main thread above normal. Main thread, at plugin load, before Main's init makes the
	* JobThreads. Fatal when a site's bytes are not the engine's. Installs nothing on runtimes other than AE 1.6.1170 and SE
	* 1.5.97, or in VR: there the JobThreads run the lists.
	*/
	void Install();

	/** @brief Logs the job threads' count, iMaxJobThreads and the JobThread callbacks; fatal unless one JobThread was made. Main
	* thread, at kDataLoaded. */
	void LogEngineState();

	/** @brief Whether the calling thread runs a Skyrim job list's entries now: a host thread, or a list's Begin thread running it inline. Any thread. */
	bool InJob() noexcept;

	/** @brief Whether the job lists run as tasks, so that their rounds, entries and waits can be traced (EngineTrace). Any thread. */
	bool Installed() noexcept;

	/** @brief The name of the list with this number in EngineTrace's rows. It began at least once. Any thread. */
	const char* ListName(std::uint32_t a_list) noexcept;

	/** @brief The engine's function behind a stall probe's frame-job thunk (WatchFrameJob); any other address is returned as it is. Any thread. */
	std::uintptr_t EngineFunction(std::uintptr_t a_function) noexcept;

	/**
	* @brief The stall probe's frame-job thunk a_thunk (EngineZones), named a_name for as long as the process runs: a_calls
	* counts the calls it made. The dispatch hook counts the jobs it sees run through that thunk; OnUpdateEnd compares the
	* two. Main thread, at an update's end.
	*/
	void WatchFrameJob(std::uintptr_t a_thunk, std::uintptr_t a_original, const std::atomic<std::uint64_t>* a_calls, const char* a_name);

	/** @brief Main thread, at Main::Update's return: compares the watched frame jobs' counts. Fatal on a mismatch. */
	void OnUpdateEnd();

	/**
	* @brief The render-safe barrier. The serving thread runs its lists in
	* order, so when list 4 ("Main render scene") begins, list 3 ("Main prepare render": movement, animation, ragdolls) is done.
	* The barrier is the point in list 4's round where every entry before "Wait For Shadow Culling" has run: Quest for events,
	* UI, Process lists, the low list helpers and Script clear, with their sync markers. The engine's writers that run beside
	* the render before its shadow stage are done there. It fires once per frame-job update, on the host thread that ran the
	* last of those entries.
	*/
	using RenderSafeFn = void (*)(std::uint64_t a_round) noexcept;

	/** @brief Called at every barrier with its round (1, 2, ...). Set once, before the first frame jobs. */
	void SetRenderSafeCallback(RenderSafeFn a_fn) noexcept;

	/**
	* @brief List 1 ("Main update cells") rounds begun. Each frame-job update begins list 1 once, before Main::Update waits for
	* it (job event 1), so on the main thread after that wait this is the update's round. Any thread.
	*/
	std::uint64_t FrameRounds() noexcept;

	/** @brief Barriers fired. Equal to FrameRounds() once an update's barrier fired, or in an update with no frame jobs. Any thread. */
	std::uint64_t RenderSafeRounds() noexcept;

	/**
	* @brief Main thread, after Main::Update joined its frame jobs: fatal unless every list 1 round had its barrier. A frame-job
	* update whose barrier never fired would hold the copy group, and everything behind it, forever.
	*/
	void CheckBarriers();
}
