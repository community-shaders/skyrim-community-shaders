// The recorder behind EngineTrace.h: the pool of chunks, the threads that write into it, and what each call adds.

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <intrin.h>

#include "Scheduling/EngineTrace.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace Scheduling::EngineTrace
{
	std::atomic<std::uint32_t> g_session{ 0 };

	namespace
	{
		enum Kind : std::uint32_t
		{
			kSpans,
			kUpdates,
			kRounds,
			kEntries,
			kListWaits,
			kBlocks,
			kKinds
		};
		template <class T>
		constexpr Kind KindOf()
		{
			if constexpr (std::is_same_v<T, SpanRow>)
				return kSpans;
			else if constexpr (std::is_same_v<T, UpdateRow>)
				return kUpdates;
			else if constexpr (std::is_same_v<T, RoundRow>)
				return kRounds;
			else if constexpr (std::is_same_v<T, EntryRow>)
				return kEntries;
			else if constexpr (std::is_same_v<T, ListWaitRow>)
				return kListWaits;
			else {
				static_assert(std::is_same_v<T, BlockRow>);
				return kBlocks;
			}
		}

		/** @brief A piece of the pool, which one thread fills with rows of one kind. */
		struct Chunk
		{
			static constexpr std::size_t kSize = 32 * 1024;
			static constexpr std::size_t kHead = 64;
			std::atomic<std::uint32_t> used{ 0 };  // whole rows, stored after the row
			Kind kind = kKinds;
			std::uint8_t thread = 0;
			alignas(kHead) std::byte rows[kSize - kHead];

			template <class T>
			static constexpr std::uint32_t Room()
			{
				static_assert(std::is_trivially_copyable_v<T>);
				return static_cast<std::uint32_t>((kSize - kHead) / sizeof(T));
			}
		};
		static_assert(sizeof(Chunk) == Chunk::kSize);

		constexpr std::size_t kMostChunks = 6 * 1024;  // 192 MB, for the longest capture
		constexpr std::size_t kMostThreads = 64;

		/** @brief A recorded thread of this recording. */
		struct alignas(64) Thread
		{
			std::atomic<std::uint32_t> writing{ 0 };
			std::uint32_t id = 0;
			Role role = Role::None;
		};

		// The pool's memory is reserved once and never let go: a thread may come out of a wait long after its recording ended.
		Chunk* g_chunks = nullptr;
		std::size_t g_committed = 0, g_ready = 0;  // chunks with memory, and those this recording may use
		std::atomic<std::uint32_t> g_nextChunk{ 0 };
		std::array<Thread, kMostThreads> g_threads;
		std::atomic<std::uint32_t> g_nextThread{ 0 };
		std::array<std::atomic<std::uint64_t>, kKinds> g_dropped{};
		std::uint32_t g_lastSession = 0;
		Threads g_named;
		std::int64_t g_start = 0, g_leastWait = 0, g_spinGap = 0, g_shortJob = 0;
		std::atomic<std::int64_t> g_firstDrop{ 0 };  // when the first row found no room, 0 while all did
		std::uint64_t g_startTsc = 0;
		std::atomic<std::int64_t> g_stop{ 0 };
		std::atomic<std::uint64_t> g_stopTsc{ 0 };

		/** @brief Blocking calls of one place, one right after the other. */
		struct Run
		{
			BlockRow row;
			const void* caller = nullptr;
		};

		/** @brief The calling thread's side. */
		struct Local
		{
			std::uint32_t session = 0;  // the recording it belongs to
			Thread* thread = nullptr;   // null: not recorded
			std::array<Chunk*, kKinds> chunks{};
			// The entry that runs now: where the last one ended.
			std::int64_t entryStart = 0;
			std::uint64_t entryCycles = 0;
			std::uint32_t entrySession = 0;
			std::uint32_t runs = 0;  // RunScopes, over recordings
			bool waiting = false;
			Run run;
			// The main thread's.
			Part part = Part::kCount;
			const char* name = nullptr;
			std::int64_t passStart = 0, passEnd = 0;
			bool lane = false;
		};
		thread_local constinit Local t_local;

		std::uint64_t Cycles() noexcept
		{
			ULONG64 cycles = 0;
			::QueryThreadCycleTime(::GetCurrentThread(), &cycles);
			return cycles;
		}

		/** @brief The thread's first call in a recording: its role, and a clean start. */
		void Enter(Local& a_local, std::uint32_t a_session) noexcept
		{
			const auto id = ::GetCurrentThreadId();
			const auto role = id == g_named.main   ? Role::Main :
			                  id == g_named.render ? Role::Render :
			                  id == g_named.submit ? Role::Submit :
			                  a_local.runs         ? Role::Job :
			                                         Role::None;
			a_local.session = a_session;
			a_local.thread = nullptr;
			a_local.chunks = {};
			a_local.waiting = false;
			a_local.run = {};
			a_local.part = Part::kCount;
			a_local.name = nullptr;
			a_local.passStart = a_local.passEnd = 0;
			if (role == Role::None)
				return;
			const auto index = g_nextThread.fetch_add(1, std::memory_order_acq_rel);
			if (index >= kMostThreads)
				return;
			auto& thread = g_threads[index];
			thread.id = id;
			thread.role = role;
			a_local.thread = &thread;
		}

		/** @brief This thread's side in the running recording, or null when it is not recorded. */
		Local* Here() noexcept
		{
			const auto session = g_session.load(std::memory_order_acquire);
			if (!session)
				return nullptr;
			auto& local = t_local;
			// A thread that runs its first job list is recorded from there on.
			if (local.session != session || (!local.thread && local.runs))
				Enter(local, session);
			return local.thread ? &local : nullptr;
		}

		Local* Main() noexcept
		{
			auto* local = Here();
			return local && local->thread->role == Role::Main ? local : nullptr;
		}

		/** @brief Adds a job to the row before it, when both are short, of one function and round, and nothing ran between them. */
		bool Fold(Chunk& a_chunk, const EntryRow& a_row) noexcept
		{
			const auto used = a_chunk.used.load(std::memory_order_relaxed);
			if (!used || a_row.end - a_row.start > g_shortJob)
				return false;
			auto* at = a_chunk.rows + (used - 1) * sizeof(EntryRow);
			EntryRow last;
			std::memcpy(&last, at, sizeof(last));
			if (last.end != a_row.start || last.function != a_row.function || last.round != a_row.round || last.list != a_row.list || last.depth != a_row.depth ||
				last.longest > g_shortJob)
				return false;
			last.end = a_row.end;
			last.cycles += a_row.cycles;
			last.jobs += a_row.jobs;
			last.longest = std::max(last.longest, a_row.longest);
			std::memcpy(at, &last, sizeof(last));
			return true;
		}

		/** @brief Adds a row. Take and Prepare wait for `writing` after the session's end, so no row lands in a later recording. */
		template <class T>
		void Append(Local& a_local, const T& a_row) noexcept
		{
			constexpr auto kind = KindOf<T>();
			auto& thread = *a_local.thread;
			// In one order with the session's end: either this thread sees the end, or the reader sees it writing.
			thread.writing.store(1, std::memory_order_seq_cst);
			if (g_session.load(std::memory_order_seq_cst) == a_local.session) {
				auto*& chunk = a_local.chunks[kind];
				if constexpr (kind == kEntries) {
					if (chunk && Fold(*chunk, a_row)) {
						thread.writing.store(0, std::memory_order_release);
						return;
					}
				}
				// Jobs leave a quarter of the pool to the other rows: however many there are, the updates and waits are whole.
				const auto room = kind == kEntries ? g_ready - g_ready / 4 : g_ready;
				if (!chunk || chunk->used.load(std::memory_order_relaxed) == Chunk::Room<T>()) {
					chunk = nullptr;
					// Read first, so the count stays where it is once the pool is full.
					if (g_nextChunk.load(std::memory_order_relaxed) < room) {
						if (const auto index = g_nextChunk.fetch_add(1, std::memory_order_relaxed); index < g_ready) {
							chunk = &g_chunks[index];
							chunk->kind = kind;
							chunk->thread = static_cast<std::uint8_t>(&thread - g_threads.data());
						}
					}
				}
				if (chunk) {
					const auto used = chunk->used.load(std::memory_order_relaxed);
					std::memcpy(chunk->rows + used * sizeof(T), &a_row, sizeof(T));
					chunk->used.store(used + 1, std::memory_order_release);
				} else {
					g_dropped[kind].fetch_add(1, std::memory_order_relaxed);
					if (std::int64_t none = 0; !g_firstDrop.load(std::memory_order_relaxed))
						g_firstDrop.compare_exchange_strong(none, Now(), std::memory_order_relaxed);
				}
			}
			thread.writing.store(0, std::memory_order_release);
		}

		/** @brief Waits until no thread writes. Only after the session's end; a row takes well under a microsecond. */
		void Settle() noexcept
		{
			for (auto& thread : g_threads)
				while (thread.writing.load(std::memory_order_seq_cst))
					::SwitchToThread();
		}

		void GiveBack() noexcept
		{
			if (g_ready)
				::DiscardVirtualMemory(g_chunks, g_ready * sizeof(Chunk));
			g_ready = 0;
		}

		/** @brief The stack above the replaced import, a_caller first. */
		void TakeStack(BlockRow& a_row, const void* a_caller) noexcept
		{
			// The recorder's own frames come before the caller's.
			std::array<void*, kFrames + 6> frames{};
			const auto count = ::RtlCaptureStackBackTrace(0, static_cast<ULONG>(frames.size()), frames.data(), nullptr);
			const auto end = frames.begin() + count;
			auto from = std::find(frames.begin(), end, a_caller);
			a_row.frames = 0;
			if (from == end) {
				a_row.stack[a_row.frames++] = reinterpret_cast<std::uintptr_t>(a_caller);
				return;
			}
			for (; from != end && a_row.frames < kFrames; ++from)
				a_row.stack[a_row.frames++] = reinterpret_cast<std::uintptr_t>(*from);
		}

		/** @brief Ends the run of calls: a row when it lasted long enough. */
		void EndRun(Local& a_local) noexcept
		{
			if (a_local.run.row.frames)
				Append(a_local, a_local.run.row);
			a_local.run.row.calls = 0;
			a_local.run.row.frames = 0;
		}
	}

	std::int64_t Now() noexcept
	{
		LARGE_INTEGER now;
		::QueryPerformanceCounter(&now);
		return now.QuadPart;
	}

	void Prepare(float a_seconds)
	{
		Settle();
		if (!g_chunks)
			g_chunks = static_cast<Chunk*>(::VirtualAlloc(nullptr, kMostChunks * sizeof(Chunk), MEM_RESERVE, PAGE_READWRITE));
		// An update has some 400 rows of about 60 bytes, so a second at 60 updates needs 1.5 MB. This is more than twice that.
		const auto wanted = std::clamp(static_cast<std::size_t>(a_seconds * 128.0f), std::size_t(1024), kMostChunks);
		if (g_chunks && wanted > g_committed && ::VirtualAlloc(g_chunks, wanted * sizeof(Chunk), MEM_COMMIT, PAGE_READWRITE))
			g_committed = wanted;
		g_ready = std::min(wanted, g_committed);
		// Touched here, so that no recorded thread takes the page faults.
		if (g_ready)
			std::memset(static_cast<void*>(g_chunks), 0, g_ready * sizeof(Chunk));
		g_nextChunk.store(0, std::memory_order_relaxed);
		g_nextThread.store(0, std::memory_order_relaxed);
		for (auto& dropped : g_dropped)
			dropped.store(0, std::memory_order_relaxed);
		g_firstDrop.store(0, std::memory_order_relaxed);
	}

	void Start(const Threads& a_threads) noexcept
	{
		LARGE_INTEGER frequency;
		::QueryPerformanceFrequency(&frequency);
		g_leastWait = frequency.QuadPart * kLeastWaitUs / 1'000'000;
		g_spinGap = frequency.QuadPart * 20 / 1'000'000;
		g_shortJob = frequency.QuadPart * kShortJobUs / 1'000'000;
		g_named = a_threads;
		g_start = Now();
		g_startTsc = __rdtsc();
		if (!++g_lastSession)
			++g_lastSession;
		g_session.store(g_lastSession, std::memory_order_seq_cst);
	}

	void Stop() noexcept
	{
		if (!g_session.exchange(0, std::memory_order_seq_cst))
			return;
		g_stop.store(Now(), std::memory_order_relaxed);
		g_stopTsc.store(__rdtsc(), std::memory_order_release);
	}

	Recording Take()
	{
		Settle();
		Recording out;
		out.start = g_start;
		const auto stopTsc = g_stopTsc.load(std::memory_order_acquire);
		out.stop = g_stop.load(std::memory_order_relaxed);
		out.firstDrop = g_firstDrop.load(std::memory_order_relaxed);
		// QueryThreadCycleTime counts at the time stamp counter's rate.
		if (out.stop > out.start)
			out.cyclesPerTick = static_cast<double>(stopTsc - g_startTsc) / static_cast<double>(out.stop - out.start);
		for (std::size_t i = 0, n = std::min<std::size_t>(g_nextThread.load(std::memory_order_acquire), kMostThreads); i < n; ++i)
			out.threads.push_back({ g_threads[i].id, g_threads[i].role });
		const auto add = [&]<class T>(Rows<T>& a_to, const Chunk& a_chunk) {
			const auto used = a_chunk.used.load(std::memory_order_acquire);
			const auto at = a_to.rows.size();
			a_to.rows.resize(at + used);
			std::memcpy(static_cast<void*>(a_to.rows.data() + at), a_chunk.rows, used * sizeof(T));
			a_to.threads.resize(at + used, a_chunk.thread);
		};
		for (std::size_t i = 0, n = std::min<std::size_t>(g_nextChunk.load(std::memory_order_acquire), g_ready); i < n; ++i) {
			const auto& chunk = g_chunks[i];
			switch (chunk.kind) {
			case kSpans:
				add(out.spans, chunk);
				break;
			case kUpdates:
				add(out.updates, chunk);
				break;
			case kRounds:
				add(out.rounds, chunk);
				break;
			case kEntries:
				add(out.entries, chunk);
				break;
			case kListWaits:
				add(out.listWaits, chunk);
				break;
			case kBlocks:
				add(out.blocks, chunk);
				break;
			default:
				break;
			}
		}
		out.spans.dropped = g_dropped[kSpans].load();
		out.updates.dropped = g_dropped[kUpdates].load();
		out.rounds.dropped = g_dropped[kRounds].load();
		out.entries.dropped = g_dropped[kEntries].load();
		out.listWaits.dropped = g_dropped[kListWaits].load();
		out.blocks.dropped = g_dropped[kBlocks].load();
		GiveBack();
		return out;
	}

	void Discard()
	{
		Settle();
		GiveBack();
	}

	void Scope::Begin(Part a_part, const char* a_name, std::uint8_t a_argument) noexcept
	{
		auto* local = Main();
		if (!local)
			return;
		session = local->session;
		row.name = a_name;
		row.part = a_part;
		row.argument = a_argument;
		outerPart = std::exchange(local->part, a_part);
		outerName = std::exchange(local->name, a_name);
		row.cyclesStart = Cycles();
		row.start = Now();
	}

	void Scope::End() noexcept
	{
		row.end = Now();
		row.cyclesEnd = Cycles();
		auto* local = Main();
		if (!local || local->session != session)
			return;
		local->part = outerPart;
		local->name = outerName;
		Append(*local, row);
	}

	RunScope::RunScope() noexcept
	{
		auto& local = t_local;
		++local.runs;
		outerStart = local.entryStart;
		outerCycles = local.entryCycles;
		outerSession = local.entrySession;
		local.entrySession = 0;
		if (!On())
			return;
		if (const auto* here = Here()) {
			local.entrySession = here->session;
			local.entryCycles = Cycles();
			local.entryStart = Now();
		}
	}

	RunScope::~RunScope()
	{
		auto& local = t_local;
		local.entryStart = outerStart;
		local.entryCycles = outerCycles;
		local.entrySession = outerSession;
		--local.runs;
	}

	namespace detail
	{
		void PassBegins(bool a_lane) noexcept
		{
			if (auto* local = Main()) {
				local->passStart = Now();
				local->passEnd = 0;
				local->lane = a_lane;
			}
		}

		void PassEnds() noexcept
		{
			if (auto* local = Main())
				local->passEnd = Now();
		}

		void UpdateEnds(std::uint64_t a_snapshot) noexcept
		{
			auto* local = Main();
			if (!local)
				return;
			EndRun(*local);
			UpdateRow row;
			row.snapshot = a_snapshot;
			// A pass whose beginning the recording did not see has no length.
			if (local->passStart && local->passEnd) {
				row.passStart = local->passStart;
				row.passEnd = local->passEnd;
				row.lane = local->lane;
			}
			local->passStart = local->passEnd = 0;
			row.cycles = Cycles();
			row.at = Now();
			Append(*local, row);
		}

		void ListBegins(std::uint32_t a_list, std::uint64_t a_round, std::uint32_t a_entries) noexcept
		{
			// Lists are begun by the serving thread too, which runs none of them itself: it joins here.
			const auto session = g_session.load(std::memory_order_acquire);
			auto& local = t_local;
			if (!session)
				return;
			if (local.session != session || !local.thread) {
				++local.runs;
				Enter(local, session);
				--local.runs;
			}
			if (local.thread)
				Append(local, RoundRow{ Now(), a_round, a_list, a_entries });
		}

		void EntryEnds(std::uint32_t a_list, std::uint64_t a_round, std::uintptr_t a_function, std::uint32_t a_depth, bool a_marker) noexcept
		{
			auto* local = Here();
			if (!local)
				return;
			EntryRow row;
			row.end = Now();
			const auto cycles = Cycles();
			if (!a_marker && local->entrySession == local->session) {
				row.start = local->entryStart;
				row.cycles = cycles - local->entryCycles;
				row.function = a_function;
				row.round = a_round;
				row.list = a_list;
				row.depth = a_depth;
				row.longest = static_cast<std::uint32_t>(std::min<std::int64_t>(row.end - row.start, std::numeric_limits<std::uint32_t>::max()));
				EndRun(*local);
				Append(*local, row);
			}
			local->entrySession = local->session;
			local->entryStart = row.end;
			local->entryCycles = cycles;
		}

		void ListWaited(const ListWaitRow& a_row) noexcept
		{
			if (auto* local = Here(); local && a_row.start >= g_start)
				Append(*local, a_row);
		}

		bool Waits() noexcept
		{
			const auto* local = Here();
			// A host thread between lists waits for work, which says nothing.
			return local && !local->waiting && (local->thread->role != Role::Job || local->runs);
		}
	}

	std::int64_t WaitBegins() noexcept
	{
		t_local.waiting = true;
		return Now();
	}

	void WaitEnds(Call a_call, std::int64_t a_start, const void* a_caller) noexcept
	{
		const auto end = Now();
		const auto error = ::GetLastError();
		auto& local = t_local;
		local.waiting = false;
		if (local.thread && local.session == g_session.load(std::memory_order_acquire)) {
			auto& run = local.run;
			const auto length = end - a_start;
			// A lock that spins with Sleep(0) or SwitchToThread makes many short calls: together they are one wait.
			if (length < g_leastWait && run.row.calls && run.caller == a_caller && a_start - run.row.end <= g_spinGap) {
				run.row.end = end;
				++run.row.calls;
			} else {
				EndRun(local);
				run.caller = a_caller;
				run.row.start = a_start;
				run.row.end = end;
				run.row.calls = 1;
				run.row.call = a_call;
				run.row.part = local.part;
				run.row.name = local.name;
			}
			if (!run.row.frames && run.row.end - run.row.start >= g_leastWait)
				TakeStack(run.row, a_caller);
			// A long call is whole. A run of short ones may go on.
			if (length >= g_leastWait)
				EndRun(local);
		}
		::SetLastError(error);
	}
}
