#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

// What the game's threads wait on, recorded while a diagnostic capture runs (Diagnostics/Sections/EngineWaits.cpp).
//
// - The main thread's time as nested parts (Scope), cut into game updates at the end of the frame-job wait's callbacks (UpdateEnds).
// - Every job list round, entry and wait (EngineJobs).
// - The blocking system calls that lasted, with a short stack (ImportWaits).
//
// With no recording each call site costs one relaxed load. While one runs, a thread writes rows into chunks of a pool that was made and
// touched before: no lock, no allocation, no log line and no name lookup. A row without room is counted and left out.
//
// This file and its .cpp use nothing of the game, so tests/EngineWaits builds them alone.

namespace Scheduling::EngineTrace
{
	/** @brief What a stretch of the main thread's time is. The innermost open part owns it. */
	enum class Part : std::uint8_t
	{
		Update,          // Main::Update: what no other part covers is the engine's or another plugin's code
		EngineCall,      // a call of Main::Update's that the simulation lane hooks, by name
		Player,          // the player's update, movement, animation and 3D
		JoinWait,        // the wait for the last step's tail (argument: Lane's JoinReason)
		JoinWork,        // what the join runs on the main thread (the same argument)
		ReadWindowWait,  // the wait for the tail's writers before another plugin writes bones or nodes
		HavokWait,       // the wait for the Havok step
		FrameJobWait,    // the frame-job wait: list 4's first rows, or every list without the overlapped tail
		UiJobWait,       // the game frame's wait for the UI job
		ParkWait,        // the wait for the render thread to park
		RateCap,         // the update-rate cap's wait
		Capture,         // the snapshot's build
		GameFrame,       // CS's game frame
		GameHalf,        // the rest of CS's work at Main::DrawFrame's call: the seal, the publish, the update's end
		EngineFrame,     // an update drawn on the main thread
		Tick,            // CS's callbacks after the frame-job wait, by name
		kCount
	};

	/** @brief A join's reasons and a read window's sites, by their argument: the lane's JoinReason and WindowSite, in their order. */
	inline constexpr std::array kJoinReasons{ "lane_pass", "done", "special", "idle", "other" };
	inline constexpr std::array kReadWindows{ "entry", "temp_effects", "epilogue" };

	/** @brief The blocking calls ImportWaits replaces. */
	enum class Call : std::uint8_t
	{
		WaitForSingleObject,
		WaitForSingleObjectEx,
		WaitForMultipleObjects,
		WaitForMultipleObjectsEx,
		SignalObjectAndWait,
		MsgWaitForMultipleObjects,
		MsgWaitForMultipleObjectsEx,
		WaitMessage,
		Sleep,
		SleepEx,
		SwitchToThread,
		EnterCriticalSection,
		AcquireSRWLockExclusive,
		AcquireSRWLockShared,
		SleepConditionVariableCS,
		SleepConditionVariableSRW,
		WaitOnAddress,
		ReadFile,
		WriteFile,
		FlushFileBuffers,
		kCount
	};

	enum class Role : std::uint8_t
	{
		None,  // not recorded
		Main,
		Render,
		Submit,
		Job,  // runs Skyrim's job lists
	};

	/** @brief The least a wait lasts to get a row. */
	inline constexpr std::int64_t kLeastWaitUs = 50;
	inline constexpr std::size_t kFrames = 16;

	/** @brief A part of the main thread's time. Times are QueryPerformanceCounter's, cycles QueryThreadCycleTime's. */
	struct SpanRow
	{
		std::int64_t start = 0, end = 0;
		std::uint64_t cyclesStart = 0, cyclesEnd = 0;
		const char* name = nullptr;  // lives as long as the process
		Part part = Part::Update;
		std::uint8_t argument = 0;
	};
	/** @brief The end of an update's last callback: one update ends and the next one's time begins. */
	struct UpdateRow
	{
		std::int64_t at = 0;
		std::uint64_t cycles = 0;
		std::uint64_t snapshot = 0;               // the newest snapshot's id
		std::int64_t passStart = 0, passEnd = 0;  // what the log's "lane pass" times; 0 in a paused update
		bool lane = false;                        // the pass stepped the lane
	};
	struct RoundRow
	{
		std::int64_t at = 0;
		std::uint64_t round = 0;
		std::uint32_t list = 0, entries = 0;
	};
	/** @brief A job longer than this gets a row of its own. */
	inline constexpr std::int64_t kShortJobUs = 20;

	/** @brief A job, or a run of short ones of one function that a thread ran one right after the other (particles: 300,000 a second). */
	struct EntryRow
	{
		std::int64_t start = 0, end = 0;
		std::uint64_t cycles = 0;
		std::uintptr_t function = 0;
		std::uint64_t round = 0;
		std::uint32_t list = 0, depth = 0;
		std::uint32_t jobs = 1;
		std::uint32_t longest = 0;  // the longest of them, in ticks
	};
	struct ListWaitRow
	{
		std::int64_t start = 0, end = 0;
		std::int64_t blocked = 0;  // of it, not running the list's entries itself
		std::uint64_t round = 0;
		std::uint32_t list = 0;
		bool helps = false;
	};
	/** @brief A blocking call, or a run of short ones from one place (a lock spun on with SwitchToThread). */
	struct BlockRow
	{
		std::int64_t start = 0, end = 0;
		const char* name = nullptr;  // the main thread's part then
		std::uint32_t calls = 0;
		Call call = Call::kCount;
		Part part = Part::kCount;  // kCount: outside Main::Update, or another thread
		std::uint8_t frames = 0;
		std::array<std::uintptr_t, kFrames> stack{};  // return addresses, the caller's first
	};

	extern std::atomic<std::uint32_t> g_session;  // the recording's number, 0 while there is none

	/** @brief Any thread. */
	inline bool On() noexcept { return g_session.load(std::memory_order_relaxed) != 0; }

	/** @brief QueryPerformanceCounter. */
	std::int64_t Now() noexcept;

	// ---- the recording. The capture's section calls these.

	/** @brief Makes the room for about a_seconds and touches it. Blocks: a worker, with no recording on. */
	void Prepare(float a_seconds);
	struct Threads
	{
		std::uint32_t main = 0, render = 0, submit = 0;  // system ids
	};
	void Start(const Threads& a_threads) noexcept;
	/** @brief Any thread. A thread may still be writing its row: Take waits for it. */
	void Stop() noexcept;

	struct ThreadInfo
	{
		std::uint32_t id = 0;
		Role role = Role::None;
	};
	template <class T>
	struct Rows
	{
		std::vector<T> rows;
		std::vector<std::uint8_t> threads;  // the thread of each row
		std::uint64_t dropped = 0;
	};
	struct Recording
	{
		std::int64_t start = 0, stop = 0;
		std::int64_t firstDrop = 0;  // when the first row found no room, 0 when all did
		double cyclesPerTick = 0.0;  // thread cycles in a tick of the clock
		std::vector<ThreadInfo> threads;
		Rows<SpanRow> spans;
		Rows<UpdateRow> updates;
		Rows<RoundRow> rounds;
		Rows<EntryRow> entries;
		Rows<ListWaitRow> listWaits;
		Rows<BlockRow> blocks;
	};
	/** @brief The rows since Start, and gives their memory back. Blocks: a worker, after Stop. */
	Recording Take();
	/** @brief Drops the rows and gives their memory back. Blocks: a worker, after Stop. */
	void Discard();

	// ---- the main thread's parts

	/** @brief A part, from construction to destruction. On other threads it does nothing. */
	class Scope
	{
	public:
		explicit Scope(Part a_part, const char* a_name = nullptr, std::uint8_t a_argument = 0) noexcept
		{
			if (On())
				Begin(a_part, a_name, a_argument);
		}
		~Scope()
		{
			if (session)
				End();
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		void Begin(Part a_part, const char* a_name, std::uint8_t a_argument) noexcept;
		void End() noexcept;

		std::uint32_t session = 0;
		SpanRow row;
		Part outerPart = Part::kCount;
		const char* outerName = nullptr;
	};

	namespace detail
	{
		void PassBegins(bool a_lane) noexcept;
		void PassEnds() noexcept;
		void UpdateEnds(std::uint64_t a_snapshot) noexcept;
		void ListBegins(std::uint32_t a_list, std::uint64_t a_round, std::uint32_t a_entries) noexcept;
		void EntryEnds(std::uint32_t a_list, std::uint64_t a_round, std::uintptr_t a_function, std::uint32_t a_depth, bool a_marker) noexcept;
		void ListWaited(const ListWaitRow& a_row) noexcept;
		bool Waits() noexcept;
	}

	/** @brief Main thread: an unpaused pass begins, where the log's "lane pass" does. */
	inline void PassBegins(bool a_lane) noexcept
	{
		if (On())
			detail::PassBegins(a_lane);
	}
	/** @brief Main thread: the pass's time in the log ends here. */
	inline void PassEnds() noexcept
	{
		if (On())
			detail::PassEnds();
	}
	/** @brief Main thread: the last callback after the frame-job wait returned. */
	inline void UpdateEnds(std::uint64_t a_snapshot) noexcept
	{
		if (On())
			detail::UpdateEnds(a_snapshot);
	}

	// ---- the job lists

	inline void ListBegins(std::uint32_t a_list, std::uint64_t a_round, std::uint32_t a_entries) noexcept
	{
		if (On())
			detail::ListBegins(a_list, a_round, a_entries);
	}

	/**
	* @brief Around a call that runs a list's entries on this thread. An entry's time begins here or where the entry before it ended, so
	* it includes the claim, some 100 ns. An entry that runs another list keeps its own beginning.
	*/
	class RunScope
	{
	public:
		RunScope() noexcept;
		~RunScope();
		RunScope(const RunScope&) = delete;
		RunScope& operator=(const RunScope&) = delete;

	private:
		std::int64_t outerStart = 0;
		std::uint64_t outerCycles = 0;
		std::uint32_t outerSession = 0;
	};

	/** @brief The thread of an entry, right after it. a_marker: a signal or sync marker, which gets no row. */
	inline void EntryEnds(std::uint32_t a_list, std::uint64_t a_round, std::uintptr_t a_function, std::uint32_t a_depth, bool a_marker) noexcept
	{
		if (On())
			detail::EntryEnds(a_list, a_round, a_function, a_depth, a_marker);
	}
	/** @brief The waiting thread, after its wait. a_row.start is 0 when the wait began before the recording. */
	inline void ListWaited(const ListWaitRow& a_row) noexcept
	{
		if (On() && a_row.start)
			detail::ListWaited(a_row);
	}

	// ---- the blocking calls (ImportWaits)

	/** @brief Whether this thread's blocking calls are recorded now. False inside one: an APC's calls belong to it. */
	inline bool Waits() noexcept { return On() && detail::Waits(); }
	/** @brief Right before the call, once Waits holds. Returns its start. */
	std::int64_t WaitBegins() noexcept;
	/** @brief Right after it. a_caller is the return address of the replaced import. Keeps the thread's last error. */
	void WaitEnds(Call a_call, std::int64_t a_start, const void* a_caller) noexcept;
}
