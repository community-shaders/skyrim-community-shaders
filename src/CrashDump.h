#pragma once

// Crash and hang dumps, written by CommunityShadersCrashDump.exe (tools/crash-dump-helper), which Start runs once.
//
// The unhandled exception filter writes CommunityShaders.dmp beside the game for the exception that ends the process, then calls the
// filter installed before it. abort is reported the same way. A vectored handler only logs the first faults, since the code that raised
// them may still catch them, except for the few modules in DumpsAtFirstChance.
//
// For a hang the watchdog (HangWatchdog.h) asks for every thread's stack as text and a minidump.

#include <cstdint>
#include <filesystem>

namespace CrashDump
{
	/** @brief SKSEPlugin_Load. */
	void Start();

	/** @brief kDataLoaded: installs the crash filter again if another plugin replaced it. That one runs after the dump. */
	void KeepFilter();

	/**
	 * @brief Runs a_walk(a_data) over a stack that may be broken. False when it faulted, which is neither logged nor dumped. Nothing in
	 * a_walk may have a destructor.
	 */
	bool GuardedWalk(void (*a_walk)(void*), void* a_data);

	/** @brief One step of a walk: a_context becomes the calling function's. A broken stack can fault here. */
	void StepOut(CONTEXT& a_context);

	/** @brief Whether the helper runs. */
	bool Available();

	/** @brief Any thread: whether a thread that faulted waits for its crash dump. It may go on afterwards. */
	bool Writing();

	enum class HangDumpResult
	{
		Written,
		Failed,  ///< no minidump; a_error has the Win32 error
		NoHelper,
		NoAnswer,
		Crashing,  ///< a crash dump is being written, which uses the same section
	};

	/** @brief Any thread but a_threadId: every thread's stack, a_threadId's first, to a_text, then a minidump to a_dump. Waits for it. */
	HangDumpResult RequestHangDump(std::uint32_t a_threadId, const std::filesystem::path& a_dump, const std::filesystem::path& a_text, std::uint32_t a_timeoutMs,
		std::uint32_t& a_error);
}
