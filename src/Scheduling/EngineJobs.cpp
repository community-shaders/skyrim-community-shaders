#include "Scheduling/EngineJobs.h"

#include "RenderGraph/Async/Lanes.h"
#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "Scheduling/EngineTrace.h"
#include "StallProbe.h"
#include "Testing/Testing.h"
#include "Utils/Hash.h"
#include "Utils/Align.h"
#include "Utils/Runtime.h"
#include "Utils/Switches.h"
#include "EnginePorts/CodeCheck.h"

#include <thread>

// Addresses and layouts are from Ghidra (AE 1.6.1170 and SE 1.5.97).

namespace Scheduling::EngineJobs
{
	namespace
	{
		using List = RE::BSJobs::JobListLocal;

		// RunJobsInternal's result bits (RJI, SE 68010 / AE 69378).
		constexpr std::uint32_t kRan = 0x1;           // ran at least one entry
		constexpr std::uint32_t kDone = 0x2;          // reached the end marker or ran the last job
		constexpr std::uint32_t kStalled = 0x4;       // stopped at a sync point whose signal count was not zero
		constexpr std::uint32_t kWakeStalled = 0x10;  // passed a sync point other workers stalled at: they are pushed again
		constexpr std::uint32_t kStale = 0x20;        // the worker's list state is of an older version: nothing ran
		// The list's flags (+0xD0): done (Wait or Clear ran), and the end marker is in the job array.
		constexpr std::uint32_t kFlagDone = 0x2;
		constexpr std::uint32_t kEndMarker = 0x8;
		constexpr std::int64_t kNoRound = INT64_MIN;

		// A list's atomic fields (CommonLib's BSJobs::JobListLocal).
		std::atomic_ref<std::int64_t> Atomic(const RE::BSTAtomicValue<std::int64_t>& a_value)
		{
			return std::atomic_ref(*reinterpret_cast<std::int64_t*>(const_cast<RE::BSTAtomicValue<std::int64_t>*>(&a_value)));
		}
		std::int64_t CurrentJob(const List& a_list) { return Atomic(a_list.currentJob).load(); }
		std::int32_t Version(const List& a_list) { return static_cast<std::int32_t>(Atomic(a_list.version).load()); }
		// The last signal group's count: the list is done when it reaches zero.
		std::int64_t LastSignalCount(const List& a_list)
		{
			const auto& signals = a_list.signalJobCountArray;
			return signals.empty() ? 0 : Atomic(signals[signals.size() - 1]).load();
		}
		// How many workers stalled at the sync point after signal group a_group (the high bit marks it passed).
		std::uint32_t StalledCount(const List& a_list, std::uint32_t a_group)
		{
			auto& count = const_cast<RE::BSTAtomicValue<std::uint32_t>&>(a_list.stalledJobCountArray[a_group]);
			return std::atomic_ref(*reinterpret_cast<std::uint32_t*>(&count)).load() & 0x7FFFFFFF;
		}

		/** @brief A worker's list state (ThreadJobListState, 0x20). RunJobsInternal reads +0x8, +0xC and +0x10 and writes +0x14. */
		struct State
		{
			const void* list = nullptr;
			std::int32_t version = 0;
			std::uint32_t signal = 0;  // the signal group it is in: the signal markers it passed
			std::uint32_t entry = 0;   // the entry it looks at next
			std::uint32_t claimSnapshot = 0;
			bool singleThreaded = false;
			std::uint8_t priority = 0;
			std::uint8_t pad[6]{};
		};
		static_assert(sizeof(State) == 0x20 && offsetof(State, version) == 0x8 && offsetof(State, entry) == 0x10);
		std::int32_t StateVersion(const void* a_state) { return static_cast<const State*>(a_state)->version; }
		std::uint32_t StateEntry(const void* a_state) { return static_cast<const State*>(a_state)->entry; }

		/** @brief One job list's counts, its open round, its tasks and its waiters. */
		struct Slot
		{
			std::atomic<const List*> list{ nullptr };
			char name[48]{};
			// The open round, from Begin to the Clear that ends it. Written by the thread that begins or closes it; the version is
			// stored last.
			std::uint32_t expected = 0;  // entries before the end marker
			std::uint64_t ranAtOpen = 0;
			std::uint64_t signOffsAtOpen = 0;
			std::uint64_t lateAtOpen = 0;
			std::uint64_t dispatchedAtOpen = 0;
			std::atomic<std::int64_t> version{ kNoRound };
			// The tasks: the round they may join (0: none), how many are inside the list, and whether a closer waits for them to leave.
			std::atomic<std::uint64_t> taskRound{ 0 };
			std::atomic<std::int32_t> joined{ 0 };
			std::atomic<bool> retiring{ false };
			// The waiters: a count bumped when a sync point is passed or the last signal group reaches zero, and who waits on it.
			std::atomic<std::uint32_t> progress{ 0 };
			std::atomic<std::uint32_t> waiters{ 0 };
			// The open round's tasks at its dispatch, re-enqueued tasks and waits, for the re-enqueue bound.
			std::uint32_t roundTasks = 0;
			std::atomic<std::uint64_t> roundRequeues{ 0 };
			std::atomic<std::uint32_t> roundWaits{ 0 };
			// Any thread.
			std::atomic<std::uint64_t> ran{ 0 };      // entries run: jobs and markers
			std::atomic<std::uint64_t> markers{ 0 };  // signal and sync markers among them
			std::atomic<std::uint64_t> signOffs{ 0 };
			std::atomic<std::uint64_t> stale{ 0 };
			std::atomic<std::uint64_t> stalls{ 0 };
			std::atomic<std::uint64_t> stallWakes{ 0 };
			std::atomic<std::int64_t> inside{ 0 };  // workers in RunJobsInternal at the round's version
			std::atomic<std::uint64_t> requeues{ 0 };
			std::atomic<std::uint64_t> late{ 0 };  // tasks that started after their round closed and ran nothing
			std::atomic<std::uint64_t> waits{ 0 };
			std::atomic<std::uint64_t> hostWaits{ 0 };  // waits from host threads, which help
			std::atomic<std::uint64_t> blocks{ 0 };     // waits on progress
			std::atomic<std::uint64_t> blockedNanoseconds{ 0 };
			// Begin's and the closer's thread.
			std::uint64_t rounds = 0;
			std::uint64_t dispatched = 0;
			std::uint64_t inlined = 0;
			std::uint64_t wakes = 0;  // the workers the dispatched rounds asked for
			std::uint64_t tasks = 0;
			std::uint64_t maxRoundRequeues = 0;
			std::uint32_t maxEntries = 0;
			std::uint8_t priority = 0;  // the list's overallPriority at its last Begin
		};

		constexpr std::size_t kSlots = 4096;  // Hash's 12 bits
		std::array<Slot, kSlots> g_slots;
		std::atomic<std::uint32_t> g_lists{ 0 };

		/** @brief A stall probe thunk and its calls, against the jobs the hook saw run through it. */
		struct Watched
		{
			std::uintptr_t thunk = 0;
			std::uintptr_t original = 0;  // the engine's job function the thunk times
			const std::atomic<std::uint64_t>* calls = nullptr;
			const char* name = nullptr;
			std::atomic<std::uint64_t> seen{ 0 };
		};
		std::array<Watched, 64> g_watched;
		std::atomic<std::uint32_t> g_watchedCount{ 0 };
		std::uint64_t g_frameChecks = 0;
		std::uint64_t g_frameChecksSkipped = 0;
		// RunJobsInternal calls by caller: Submit's inline run, the tasks, the waiters.
		enum Site : std::uint32_t
		{
			kInline,
			kTask,
			kWaiter,
			kSites
		};
		std::array<std::atomic<std::uint64_t>, kSites> g_siteCalls{};
		std::atomic<std::uint32_t> g_workers{ 0 };

		// The signal and sync markers' data pointers, the engine's functions the hooks call on.
		std::uintptr_t g_signal = 0;
		std::uintptr_t g_sync = 0;
		using SubmitFn = void (*)(List*, List*, std::uintptr_t);
		using RunFn = std::uint32_t (*)(List*, std::uintptr_t, void*, std::uintptr_t);
		using ListFn = void (*)(List*);
		using InitThreadsFn = void (*)(void*, std::uint32_t, std::uint32_t);
		SubmitFn g_submit = nullptr;
		RunFn g_run = nullptr;
		RunFn g_runInline = nullptr;  // what Submit's inline call held: RunJobsInternal, or another plugin's hook on that call
		ListFn g_clear = nullptr;
		InitThreadsFn g_initThreads = nullptr;
		bool g_installed = false;

		/**
		* @brief Whether this runtime's job sites are known (SE 1.5.97, AE 1.6.1170 and AE 1.7.104, not VR): Install takes the job lists
		* over there. AE 1.7.104's job functions, sites and checked bytes are AE 1.6.1170's.
		*/
		bool Supported() { return Util::Runtime::In(Util::Runtime::kAll); }

		/** @brief CS_ENGINE_JOBS=0: Skyrim's JobThreads run its job lists, to tell a fault of the takeover from the engine's own. */
		bool TurnedOff()
		{
			static const bool off = Switches::Off("CS_ENGINE_JOBS");
			return off;
		}

		// The render-safe barrier. The serving lists are resolved once at kDataLoaded: list 1 counts the frame-job updates, list 4's
		// entries before "Wait For Shadow Culling" make the barrier. Only the serving thread begins them.
		std::atomic<const List*> g_frameList{ nullptr };
		std::atomic<const List*> g_sceneList{ nullptr };
		std::uint32_t g_barrierEntries = 0;            // list 4's entries before the shadow-culling wait
		std::atomic<std::uint32_t> g_barrierRan{ 0 };  // of those, run in the open round
		std::atomic<bool> g_barrierOpen{ false };      // list 4's round is open and its barrier has not fired
		std::atomic<std::uint64_t> g_frameRounds{ 0 };
		std::atomic<std::uint64_t> g_renderSafeRounds{ 0 };
		std::atomic<RenderSafeFn> g_renderSafeFn{ nullptr };
		std::uint64_t g_barrierChecks = 0;

		// Per thread: the RunJobsInternal calls it is in, and the entries the innermost one ran.
		thread_local std::uint32_t t_depth = 0;
		thread_local std::uint64_t t_ran = 0;

		[[noreturn]] void Fail(std::string_view a_why) { RenderGraph::Fatal("engine jobs", a_why); }

		// Fibonacci hashing: the product's top 12 bits.
		std::size_t Hash(const List* a_list) { return static_cast<std::size_t>(Util::FibonacciHash(reinterpret_cast<std::uintptr_t>(a_list), 12)); }

		Slot* Find(const List* a_list)
		{
			for (std::size_t i = Hash(a_list), n = 0; n < kSlots; ++n, i = (i + 1) & (kSlots - 1)) {
				const auto* key = g_slots[i].list.load();
				if (key == a_list)
					return &g_slots[i];
				if (!key)
					return nullptr;
			}
			return nullptr;
		}

		/** @brief The list's number in the capture's rows (ListName). */
		std::uint32_t IndexOf(const Slot& a_slot) { return static_cast<std::uint32_t>(&a_slot - g_slots.data()); }

		const char* NameOf(const List& a_list) { return a_list.name.empty() ? "(unnamed)" : a_list.name.c_str(); }

		Slot& Insert(const List* a_list)
		{
			for (std::size_t i = Hash(a_list), n = 0; n < kSlots; ++n, i = (i + 1) & (kSlots - 1)) {
				auto& slot = g_slots[i];
				const List* key = nullptr;
				if (slot.list.compare_exchange_strong(key, a_list)) {
					std::snprintf(slot.name, sizeof(slot.name), "%s", NameOf(*a_list));
					++g_lists;
					return slot;
				}
				if (key == a_list)
					return slot;
			}
			Fail(fmt::format("more than {} job lists began; the count table is full", kSlots));
		}

		void Leave(Slot& a_slot)
		{
			if (a_slot.joined.fetch_sub(1) == 1 && a_slot.retiring.load())
				a_slot.joined.notify_all();
		}

		// A task joins its round's list only while the round is open; a closer retires the round and waits for the tasks inside
		// to leave, so no task touches a list after its Wait or Clear (the list may be freed then).
		bool Join(Slot& a_slot, std::uint64_t a_round)
		{
			a_slot.joined.fetch_add(1);
			if (a_slot.taskRound.load() == a_round)
				return true;
			Leave(a_slot);
			return false;
		}

		/** @brief Closes the list to its tasks and waits for those inside to leave. They are past their last entry by then. */
		void Retire(Slot& a_slot)
		{
			a_slot.taskRound.store(0);
			a_slot.retiring.store(true);
			for (auto inside = a_slot.joined.load(); inside; inside = a_slot.joined.load())
				a_slot.joined.wait(inside);
			a_slot.retiring.store(false);
		}

		void Progress(Slot& a_slot)
		{
			a_slot.progress.fetch_add(1);
			if (a_slot.waiters.load())
				a_slot.progress.notify_all();
		}

		void SignUp(List& a_list) { Atomic(a_list.numThreadsSignedUp).fetch_add(1); }

		void SignOff(List& a_list)
		{
			if (Atomic(a_list.numThreadsSignedUp).fetch_sub(1) == 1)
				::SetEvent(a_list.threadSignOffEvent.event);
		}

		enum class Closer
		{
			Wait,   // our Wait: the list is done and every worker signed off
			Clear,  // CallClear on a list that was not waited for
			Begin   // the next Begin on a list that was neither waited for nor cleared
		};

		const char* CloserName(Closer a_closer)
		{
			switch (a_closer) {
			case Closer::Wait:
				return "its wait";
			case Closer::Clear:
				return "its clear";
			default:
				return "its next Begin";
			}
		}

		/** @brief Checks the open round of a_slot against the engine's bookkeeping and ends it. Fatal on a mismatch. */
		void Close(Slot& a_slot, const List& a_list, Closer a_closer)
		{
			if (a_slot.version.load() == kNoRound)
				return;
			const auto ran = a_slot.ran.load() - a_slot.ranAtOpen;
			const auto claimed = CurrentJob(a_list);
			const auto entries = a_list.jobArray.size();
			std::string why;
			if (ran != a_slot.expected)
				why = fmt::format("{} entries ran, the list has {}", ran, a_slot.expected);
			else if (claimed != static_cast<std::int64_t>(a_slot.expected))
				why = fmt::format("the engine claimed {} entries, the list has {}", claimed, a_slot.expected);
			else if (a_slot.expected && entries != a_slot.expected + 1)
				why = fmt::format("the list has {} entries with its end marker, {} were expected", entries, a_slot.expected + 1);
			else {
				const auto& signals = a_list.signalJobCountArray;
				for (std::uint32_t i = 0; i < signals.size() && why.empty(); ++i)
					if (const auto left = Atomic(signals[i]).load())
						why = fmt::format("signal {} of {} still counts {} jobs", i, signals.size(), left);
			}
			if (why.empty() && a_closer == Closer::Wait) {
				// No JobThread holds a ring descriptor now, so the engine's sign-up count is final at the wait too.
				const auto signOffs = a_slot.signOffs.load() - a_slot.signOffsAtOpen;
				if (const auto inside = a_slot.inside.load())
					why = fmt::format("{} workers are still in RunJobsInternal", inside);
				else if (const auto signedUp = Atomic(a_list.numThreadsSignedUp).load())
					why = fmt::format("the engine counts {} workers still signed up", signedUp);
				else if (a_slot.expected && !signOffs)
					why = "no worker signed off";
			}
			if (why.empty() && &a_list == g_sceneList.load(std::memory_order_relaxed) && g_barrierOpen.exchange(false, std::memory_order_acq_rel))
				why = fmt::format("the render-safe barrier did not fire ({} of its {} entries ran)", g_barrierRan.load(), g_barrierEntries);
			if (!why.empty()) {
				// What the round was doing: how far the claims went, what the unclaimed entries are, and where its tasks were.
				std::string unclaimed;
				for (auto i = static_cast<std::size_t>(std::max<std::int64_t>(claimed, 0)); i < std::min<std::size_t>(entries, a_slot.expected); ++i) {
					const auto data = reinterpret_cast<std::uintptr_t>(a_list.jobArray[i].data);
					unclaimed += data == g_signal ? "signal " : data == g_sync ? "sync " : "job ";
				}
				std::string signals;
				for (std::uint32_t i = 0; i < a_list.signalJobCountArray.size(); ++i)
					signals += fmt::format("{} ", Atomic(a_list.signalJobCountArray[i]).load());
				why += fmt::format("; claimed {}, entries {} with the end marker, unclaimed [{}], signals left [{}], flags {:#x}; dispatched {} ({} tasks), {} late, {} "
								   "re-enqueued, {} waits, {} signed up, on the main thread {}",
					claimed, entries, unclaimed, signals, a_list.flags, a_slot.dispatched - a_slot.dispatchedAtOpen, a_slot.roundTasks, a_slot.late.load() - a_slot.lateAtOpen,
					a_slot.roundRequeues.load(), a_slot.roundWaits.load(), Atomic(a_list.numThreadsSignedUp).load(), ::GetCurrentThreadId() == RE::Main::GetSingleton()->GetMainRuntimeData().threadID);
				Fail(fmt::format("list '{}' (round {}, version {}) at {}: {}", a_slot.name, a_slot.rounds, a_slot.version.load(), CloserName(a_closer), why));
			}
			a_slot.maxRoundRequeues = std::max(a_slot.maxRoundRequeues, a_slot.roundRequeues.load());
			a_slot.version.store(kNoRound);
		}

		/** @brief Begin's tail jumps to Submit: closes a round left open, opens one and submits. Begin's thread. */
		void Begin(List* a_list, List* a_waitFor, std::uintptr_t a_force)
		{
			auto& slot = Insert(a_list);
			Retire(slot);
			Close(slot, *a_list, Closer::Begin);
			if (a_list == g_frameList.load(std::memory_order_relaxed)) {
				g_frameRounds.fetch_add(1, std::memory_order_acq_rel);
			} else if (a_list == g_sceneList.load(std::memory_order_relaxed)) {
				g_barrierRan.store(0, std::memory_order_relaxed);
				g_barrierOpen.store(true, std::memory_order_release);
			}
			const auto entries = a_list->jobArray.size();
			slot.expected = entries - ((entries && (a_list->flags & kEndMarker)) ? 1 : 0);
			slot.maxEntries = std::max(slot.maxEntries, slot.expected);
			slot.priority = a_list->overallPriority;
			slot.ranAtOpen = slot.ran.load();
			slot.signOffsAtOpen = slot.signOffs.load();
			slot.lateAtOpen = slot.late.load();
			slot.dispatchedAtOpen = slot.dispatched;
			slot.roundTasks = 0;
			slot.roundRequeues.store(0);
			slot.roundWaits.store(0);
			++slot.rounds;
			slot.version.store(Version(*a_list));
			EngineTrace::ListBegins(IndexOf(slot), slot.rounds, slot.expected);
			g_submit(a_list, a_waitFor, a_force);
		}

		/** @brief Every RunJobsInternal call: one sign-up and its sign-off. Wakes the list's waiters when it made progress. */
		std::uint32_t RunJobs(List* a_list, Site a_site, void* a_state)
		{
			++g_siteCalls[a_site];
			auto* slot = Find(a_list);
			if (!slot)
				Fail(fmt::format("list '{}' ran before any counted Begin", NameOf(*a_list)));
			// RunJobsInternal's own first check: a state of an older version runs nothing.
			const bool current = StateVersion(a_state) == Version(*a_list);
			if (current)
				++slot->inside;
			const auto outer = t_ran;
			t_ran = 0;
			++t_depth;
			// No batch limit: the engine's limit only interleaves the lists one JobThread holds.
			const auto status = [&] {
				const EngineTrace::RunScope traced;
				return (a_site == kInline ? g_runInline : g_run)(a_list, 0, a_state, 0);
			}();
			--t_depth;
			const auto ran = t_ran;
			t_ran = outer;
			if (status & kStale) {
				if (ran)
					Fail(fmt::format("list '{}': a stale worker state ran {} entries", slot->name, ran));
				++slot->stale;
			} else {
				if (!current)
					Fail(fmt::format("list '{}': a worker ran at version {}, the list was at a newer one", slot->name, StateVersion(a_state)));
				if (status & kStalled)
					++slot->stalls;
				if (status & kWakeStalled)
					++slot->stallWakes;
				++slot->signOffs;
			}
			if (current)
				--slot->inside;
			if (!(status & kStale) && ((status & kWakeStalled) || LastSignalCount(*a_list) <= 0))
				Progress(*slot);
			return status;
		}

		/** @brief Submit's inline run (a list asking for no workers, or forced): the Begin thread runs it alone. */
		std::uint32_t RunInline(List* a_list, std::uintptr_t, void* a_state, std::uintptr_t)
		{
			if (auto* slot = Find(a_list))
				++slot->inlined;
			return RunJobs(a_list, kInline, a_state);
		}

		/** @brief The JobThreads' RunJobsInternal calls (the worker loop; SE's ThreadProc). No list reaches a JobThread now. */
		[[noreturn]] std::uint32_t RunOnJobThread(List* a_list, std::uintptr_t, void*, std::uintptr_t)
		{
			Fail(fmt::format("a JobThread ran list '{}': every list runs as tasks, so none should reach the JobThreads' rings", NameOf(*a_list)));
		}

		/** @brief What a task carries: its list's slot and round, and where in the list it starts. */
		struct ListTask
		{
			Slot* slot = nullptr;
			std::uint64_t round = 0;
			std::int32_t version = 0;
			std::uint32_t entry = 0;
			std::uint32_t signal = 0;
		};

		void RunTask(const ListTask& a_task);

		void Enqueue(const ListTask& a_task, ::RenderGraph::Frame::Executor::HostOrder a_order = ::RenderGraph::Frame::Executor::HostOrder::Last)
		{
			auto& executor = ::RenderGraph::Frame::SharedExecutor();
			// Never cancelled: the scheduler is never shut down.
			static const auto scope = executor.CreateScope("Skyrim job lists");
			if (!executor.DispatchHostJob(scope, "Skyrim job list", [a_task](const org::async::TaskContext&) { RunTask(a_task); }, a_order))
				Fail("the scheduler refused a job list's task");
		}

		/**
		* @brief A state passed a sync point that others stalled at (0x10): enqueues a task for each of them from where it is, as the
		* engine's worker loop pushes the list back into its ring. Fatal past the round's bound.
		*/
		void Requeue(Slot& a_slot, const List& a_list, const State& a_state, std::uint64_t a_round)
		{
			const auto stalled = StalledCount(a_list, a_state.signal - 1);
			if (!stalled)
				return;
			// Each stall ends a task and each pass enqueues one per stall, so the tasks alive stay at the dispatched ones plus the
			// waiters' stalls, and a waiter stalls at most once per sync point passed plus once. Over the list's sync points that
			// bounds the round's re-enqueues.
			const std::uint64_t syncs = a_list.numSyncs;
			const auto bound = syncs * a_slot.roundTasks + syncs * (syncs + 1) * a_slot.roundWaits.load();
			const auto requeued = a_slot.roundRequeues.fetch_add(stalled) + stalled;
			if (requeued > bound)
				Fail(fmt::format("list '{}' (round {}): {} tasks re-enqueued at its sync points, more than the bound of {} ({} sync points, {} tasks, {} waits)",
					a_slot.name, a_slot.rounds, requeued, bound, syncs, a_slot.roundTasks, a_slot.roundWaits.load()));
			a_slot.requeues += stalled;
			// Ahead of the queued lists: the list is under way and someone waits for it, as a JobThread's re-push runs it before new lists.
			for (auto n = stalled; n; --n)
				Enqueue({ &a_slot, a_round, a_state.version, a_state.entry, a_state.signal }, ::RenderGraph::Frame::Executor::HostOrder::First);
		}

		/**
		* @brief Runs a_state on a_list until the list is done for it or it stalls at a sync point, re-enqueueing the tasks of the
		* sync points it passes. Returns the last status.
		*/
		std::uint32_t RunState(Slot& a_slot, List& a_list, State& a_state, Site a_site, std::uint64_t a_round)
		{
			for (;;) {
				const auto status = RunJobs(&a_list, a_site, &a_state);
				if (status & kWakeStalled)
					Requeue(a_slot, a_list, a_state, a_round);
				if (status & (kDone | kStalled | kStale))
					return status;
				if (!(status & (kRan | kWakeStalled)))
					Fail(fmt::format("list '{}': RunJobsInternal ran nothing and did not stop (status {:#x}, entry {}, claimed {})", a_slot.name, status, a_state.entry,
						CurrentJob(a_list)));
			}
		}

		/**
		* @brief The per-thread state a JobThread has before its first job (BSThread's start path), set up on a host
		* thread before its first Skyrim job: the scrap heap, and a stand-in BSThread whose start event installs Havok's memory router
		* (pre-registered with the JobThreads' 0x32000 stack). The stop event goes out when the thread exits.
		*/
		struct Worker
		{
			struct StandIn  // BSThread's layout (CommonLib's RE::BSThread)
			{
				std::uintptr_t vtable = 0;
				::CRITICAL_SECTION lock{};
				HANDLE thread = nullptr;
				HANDLE ownerThread = nullptr;
				DWORD threadID = 0;
				DWORD ownerThreadID = 0;
				bool initialized = false;
			};
			static_assert(sizeof(StandIn) == sizeof(RE::BSThread) && offsetof(StandIn, thread) == 0x30 && offsetof(StandIn, threadID) == 0x40 &&
						  offsetof(StandIn, initialized) == 0x48);

			std::unique_ptr<StandIn> standIn;

			// The engine's BSThreadEvent source, or 0 before it is made.
			static std::uintptr_t Source() { return *reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(523670, 410209).address()); }

			// BSThreadEvent: the thread, 0 at its start and 1 at its stop, sent through the engine's source as BSThread's entry does.
			static void Send(std::uintptr_t a_source, StandIn* a_thread, std::uint32_t a_type)
			{
				struct
				{
					void* thread;
					std::uint32_t type;
				} event{ a_thread, a_type };
				using SendFn = void (*)(std::uintptr_t, void*);
				static REL::Relocation<SendFn> send{ REL::RelocationID(67164, 68462) };
				send(a_source + 8, &event);
			}

			void Prepare()
			{
				if (standIn)
					return;
				if (const auto onStart = *reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(523798, 410358).address()))
					Fail(fmt::format("the JobThread start callback is set ({:#x}); it expects a JobThread, and Skyrim's jobs run on the scheduler's host threads", onStart));
				const auto source = Source();
				if (!source)
					Fail("the engine's BSThread event source is not made yet, so a worker cannot set up Havok's thread memory");
				std::ignore = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
				auto made = std::make_unique<StandIn>();
				made->vtable = RE::VTABLE_BSThread[0].address();
				::InitializeCriticalSection(&made->lock);
				if (!::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(), &made->thread, 0, FALSE, DUPLICATE_SAME_ACCESS))
					Fail(fmt::format("a worker's thread handle could not be duplicated ({})", ::GetLastError()));
				made->threadID = ::GetCurrentThreadId();
				made->initialized = true;
				using PreRegisterFn = void (*)(void*, std::uint32_t);
				static REL::Relocation<PreRegisterFn> preRegister{ REL::RelocationID(77203, 79091) };
				preRegister(made.get(), 0x32000);
				Send(source, made.get(), 0);
				standIn = std::move(made);
				++g_workers;
			}

			~Worker()
			{
				if (!standIn)
					return;
				if (const auto source = Source())
					Send(source, standIn.get(), 1);
				::CloseHandle(standIn->thread);
				::DeleteCriticalSection(&standIn->lock);
			}
		};
		thread_local Worker t_worker;

		/** @brief One task: joins its list's round, signs up, runs the list from its start and signs off. A host thread. */
		void RunTask(const ListTask& a_task)
		{
			t_worker.Prepare();
			auto& slot = *a_task.slot;
			if (!Join(slot, a_task.round)) {
				++slot.late;
				return;
			}
			auto& list = *const_cast<List*>(slot.list.load());
			SignUp(list);
			State state;
			state.version = a_task.version;
			state.signal = a_task.signal;
			state.entry = state.claimSnapshot = a_task.entry;
			state.priority = list.overallPriority;
			RunState(slot, list, state, kTask, a_task.round);
			SignOff(list);
			Leave(slot);
		}

		/**
		* @brief The dispatch point (Submit's call to NotifyJobThreadForBegin): the list becomes tasks on the scheduler's host threads,
		* as many as it asks for workers, at most one per entry and one per host thread.
		*/
		void Dispatch(List* a_list)
		{
			auto* slot = Find(a_list);
			if (!slot || slot->version.load() != Version(*a_list))
				Fail(fmt::format("list '{}' was dispatched outside a counted Begin", NameOf(*a_list)));
			if (a_list->waitForGuard)
				Fail(fmt::format("list '{}' waits for another list (Begin's second argument); no engine caller does that and the task dispatch does not", slot->name));
			const auto tasks = std::min({ a_list->usedThreads, slot->expected, ::RenderGraph::Frame::SharedExecutor().HostJobs() });
			++slot->dispatched;
			slot->wakes += a_list->usedThreads;
			slot->tasks += tasks;
			slot->roundTasks = tasks;
			const auto round = slot->rounds;
			slot->taskRound.store(round);
			for (auto n = tasks; n; --n)
				Enqueue({ slot, round, Version(*a_list), 0, 0 });
		}

		/**
		* @brief JobList::Finish's wait (Wait, replaced whole). A host thread (a job waiting on a list it began) runs the list's
		* unclaimed entries itself, as a JobThread helps; any other thread, the main thread among them, runs none. Then it
		* blocks on the list's progress until the last signal group is done. It never runs another list's entries and never spins.
		*/
		void Wait(List* a_list)
		{
			// The engine's early returns, in its order.
			if (a_list->jobArray.empty()) {
				a_list->flags |= kFlagDone;
				return;
			}
			if ((a_list->flags & kFlagDone) || a_list->signalJobCountArray.empty())
				return;
			auto* slot = Find(a_list);
			if (!slot)
				Fail(fmt::format("list '{}' was waited for before any counted Begin", NameOf(*a_list)));
			++slot->waits;
			slot->roundWaits.fetch_add(1);
			slot->waiters.fetch_add(1);
			// Some jobs branch on the main thread (they do the work at once there, else queue it), so only the threads that run jobs
			// help.
			const bool helps = ::RenderGraph::Frame::Executor::OnHostThread();
			if (helps)
				++slot->hostWaits;
			const bool traced = EngineTrace::On();
			EngineTrace::ListWaitRow wait{ .start = traced ? EngineTrace::Now() : 0, .round = slot->rounds, .list = IndexOf(*slot), .helps = helps };
			for (;;) {
				// Read the progress count before the done check. A worker that ends the list after the check bumps the count past
				// seen, so the wait below returns. Read after the check, the bump could land in between and the wait never end.
				const auto seen = slot->progress.load();
				if (LastSignalCount(*a_list) <= 0)
					break;
				if (helps) {
					// From the claim cursor, in the signal group the markers before it open, as the engine's helping waiter starts.
					State state;
					state.version = Version(*a_list);
					state.entry = state.claimSnapshot = static_cast<std::uint32_t>(CurrentJob(*a_list));
					for (std::uint32_t i = 0; i < state.entry; ++i)
						if (reinterpret_cast<std::uintptr_t>(a_list->jobArray[i].data) == g_signal)
							++state.signal;
					state.priority = a_list->overallPriority;
					SignUp(*a_list);
					RunState(*slot, *a_list, state, kWaiter, slot->taskRound.load());
					SignOff(*a_list);
					if (LastSignalCount(*a_list) <= 0)
						break;
				}
				// Entries other threads hold, or a sync point they have to pass first.
				const auto start = std::chrono::steady_clock::now();
				const auto blockedFrom = traced ? EngineTrace::Now() : 0;
				slot->progress.wait(seen);
				if (traced)
					wait.blocked += EngineTrace::Now() - blockedFrom;
				++slot->blocks;
				slot->blockedNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
			}
			slot->waiters.fetch_sub(1);
			Retire(*slot);
			Atomic(a_list->version).fetch_add(1);
			// Nobody else signs up now; the engine's own wait, kept as it is.
			while (Atomic(a_list->numThreadsSignedUp).load() > 0)
				::WaitForSingleObjectEx(a_list->threadSignOffEvent.event, INFINITE, FALSE);
			if (traced) {
				wait.end = EngineTrace::Now();
				EngineTrace::ListWaited(wait);
			}
			Close(*slot, *a_list, Closer::Wait);
			g_clear(a_list);
			a_list->flags |= kFlagDone;
		}

		/** @brief JobList::CallClear's body: clears a list without waiting for it. */
		void CallClear(RE::BSJobs::JobList* a_list)
		{
			auto* list = a_list->jobList;
			if (!list)
				return;
			if (auto* slot = Find(list)) {
				// A Wait on another thread ends the round itself: it lets its entries finish, closes the round and clears the list.
				// Closing it here as well would close a round whose last entries still run.
				if (slot->waiters.load())
					while (slot->version.load() != kNoRound)
						std::this_thread::yield();
				Retire(*slot);
				Close(*slot, *list, Closer::Clear);
			}
			g_clear(list);
		}

		/** @brief Main's init makes the JobThreads (JobThread init, iMaxJobThreads as its count): one, which no list reaches. */
		void InitJobThreads(void* a_priorities, std::uint32_t a_prioritiesCount, std::uint32_t a_maxThreads)
		{
			logger::info("[EngineJobs] JobThread init asked for {} (iMaxJobThreads); it makes 1: the job lists run as tasks", a_maxThreads);
			g_initThreads(a_priorities, a_prioritiesCount, 1);
		}

		void Report()
		{
			if (!g_installed)
				return;
			std::vector<const Slot*> used;
			for (const auto& slot : g_slots)
				if (slot.list.load() && slot.rounds)
					used.push_back(&slot);
			std::ranges::sort(used, [](const Slot* a, const Slot* b) { return a->ran.load() > b->ran.load(); });
			std::uint64_t ran = 0, markers = 0, signOffs = 0, rounds = 0, stale = 0, tasks = 0, requeues = 0, late = 0, waits = 0, blocks = 0, blockedNanoseconds = 0;
			nlohmann::json lists = nlohmann::json::array();
			for (const auto* slot : used) {
				const auto slotRan = slot->ran.load(), slotMarkers = slot->markers.load(), slotSignOffs = slot->signOffs.load();
				ran += slotRan;
				markers += slotMarkers;
				signOffs += slotSignOffs;
				rounds += slot->rounds;
				stale += slot->stale.load();
				tasks += slot->tasks;
				requeues += slot->requeues.load();
				late += slot->late.load();
				waits += slot->waits.load();
				blocks += slot->blocks.load();
				blockedNanoseconds += slot->blockedNanoseconds.load();
				logger::info(
					"[EngineJobs] list '{}': {} rounds ({} dispatched as {} tasks for {} asked workers, {} inline), {} jobs and {} markers, {} sign-offs, {} stalls, {} stall "
					"wakes, {} re-enqueued (at most {} a round), {} late tasks, {} stale; {} waits ({} on host threads), {} blocked for {:.1f} ms; up to {} entries, "
					"priority {}",
					slot->name, slot->rounds, slot->dispatched, slot->tasks, slot->wakes, slot->inlined, slotRan - slotMarkers, slotMarkers, slotSignOffs, slot->stalls.load(),
					slot->stallWakes.load(), slot->requeues.load(), slot->maxRoundRequeues, slot->late.load(), slot->stale.load(), slot->waits.load(), slot->hostWaits.load(),
					slot->blocks.load(), slot->blockedNanoseconds.load() / 1e6, slot->maxEntries, slot->priority);
				lists.push_back({ { "name", slot->name }, { "rounds", slot->rounds }, { "dispatched", slot->dispatched }, { "tasks", slot->tasks }, { "wakes", slot->wakes },
					{ "inline", slot->inlined }, { "jobs", slotRan - slotMarkers }, { "markers", slotMarkers }, { "sign_offs", slotSignOffs }, { "stalls", slot->stalls.load() },
					{ "stall_wakes", slot->stallWakes.load() }, { "requeues", slot->requeues.load() }, { "max_round_requeues", slot->maxRoundRequeues }, { "late", slot->late.load() },
					{ "stale", slot->stale.load() }, { "waits", slot->waits.load() }, { "host_waits", slot->hostWaits.load() }, { "blocks", slot->blocks.load() }, { "blocked_ms", slot->blockedNanoseconds.load() / 1e6 } });
			}
			// The line cs-test reads.
			logger::info(
				"[EngineJobs] {} lists, {} rounds, {} jobs and {} markers, {} sign-offs, {} stale; every round matched the engine's bookkeeping; frame-job checks {} ({} skipped while "
				"the serving thread ran)",
				used.size(), rounds, ran - markers, markers, signOffs, stale, g_frameChecks, g_frameChecksSkipped);
			logger::info(
				"[EngineJobs] {} tasks on {} workers, {} re-enqueued at sync points, {} late; {} waits, {} blocked for {:.1f} ms; RunJobsInternal calls: Submit inline {}, tasks {}, "
				"waiters {}",
				tasks, g_workers.load(), requeues, late, waits, blocks, blockedNanoseconds / 1e6, g_siteCalls[kInline].load(), g_siteCalls[kTask].load(), g_siteCalls[kWaiter].load());
			logger::info("[EngineJobs] render-safe barrier: {} of {} frame rounds, after {} entries of list 4; checked at {} update ends", g_renderSafeRounds.load(),
				g_frameRounds.load(), g_barrierEntries, g_barrierChecks);
			::Testing::SetReport("engine_jobs", { { "lists", std::move(lists) }, { "rounds", rounds }, { "jobs", ran - markers }, { "markers", markers }, { "sign_offs", signOffs },
													{ "stale", stale }, { "frame_checks", g_frameChecks }, { "tasks", tasks }, { "workers", g_workers.load() }, { "requeues", requeues },
													{ "late", late }, { "waits", waits }, { "blocks", blocks }, { "blocked_ms", blockedNanoseconds / 1e6 },
													{ "frame_rounds", g_frameRounds.load() }, { "render_safe_rounds", g_renderSafeRounds.load() } });
		}

		/** @brief "Wait For Shadow Culling" (AE 0x1406d2800, SE 0x140640130): mov edx,5; lea ecx,[rdx-4]; jmp WaitForJobTask. */
		bool IsShadowCullingWait(std::uintptr_t a_fn)
		{
			for (std::uint32_t i = 0, n = g_watchedCount.load(std::memory_order_acquire); i < n; ++i)
				if (g_watched[i].thunk == a_fn)
					a_fn = g_watched[i].original;
			static constexpr std::array<std::uint8_t, 9> kBody = { 0xBA, 0x05, 0x00, 0x00, 0x00, 0x8D, 0x4A, 0xFC, 0xE9 };
			if (std::memcmp(reinterpret_cast<const void*>(a_fn), kBody.data(), kBody.size()) != 0)
				return false;
			const auto wait = REL::RelocationID(68167, 69516).address();
			return a_fn + 13 + *reinterpret_cast<const std::int32_t*>(a_fn + 9) == wait;
		}

		/**
		* @brief Finds the serving thread's seven lists (BSTArray of JobList*, SE 516843 / AE 403104) and list 4's shadow-culling
		* wait. Fatal unless the array holds seven lists and list 4 has that wait exactly once, after at least one entry.
		*/
		void ResolveServingLists()
		{
			const auto at = REL::RelocationID(516843, 403104).address();
			const auto* lists = *reinterpret_cast<const std::uintptr_t* const*>(at);
			const auto count = *reinterpret_cast<const std::uint32_t*>(at + 0x10);
			if (!lists || count != 7)
				Fail(fmt::format("the serving thread's lists are not made at kDataLoaded ({} lists), so the render-safe barrier cannot be found", lists ? count : 0));
			const auto* frame = *reinterpret_cast<const List* const*>(lists[0]);
			const auto* scene = *reinterpret_cast<const List* const*>(lists[3]);
			if (!frame || !scene)
				Fail("a serving list has no body at kDataLoaded");
			std::uint32_t wait = UINT32_MAX, waits = 0;
			for (std::uint32_t i = 0; i < scene->jobArray.size(); ++i)
				if (IsShadowCullingWait(reinterpret_cast<std::uintptr_t>(scene->jobArray[i].func))) {
					wait = std::min(wait, i);
					++waits;
				}
			if (waits != 1 || !wait)
				Fail(fmt::format("list 4 ('{}') has {} shadow-culling waits (first at entry {}); the render-safe barrier needs exactly one, after the list's first entry",
					NameOf(*scene), waits, wait));
			g_barrierEntries = wait;
			g_frameList.store(frame, std::memory_order_release);
			g_sceneList.store(scene, std::memory_order_release);
			logger::info("[EngineJobs] render-safe barrier: list 4 ('{}') after its {} entries before 'Wait For Shadow Culling'; frame rounds counted at list 1 ('{}')",
				NameOf(*scene), wait, NameOf(*frame));
		}

		/**
		* @brief Where the call or jump (a_opcode) at a_site goes: a_engine, or another plugin's hook, which CS's replacement calls in its
		* place (logged). Fatal otherwise.
		*/
		std::uintptr_t ChainedTarget(std::string_view a_what, std::uintptr_t a_site, std::uint8_t a_opcode, std::uintptr_t a_engine)
		{
			namespace CodeCheck = RenderGraph::Engine::CodeCheck;
			CodeCheck::RequireOpcode("engine jobs", a_what, a_site, a_opcode);
			const auto target = CodeCheck::BranchTarget(a_site);
			if (target == a_engine || CodeCheck::FollowJumps(target) == a_engine)
				return target;
			if (CodeCheck::InGameCode(target) || !CodeCheck::IsHook(target))
				CodeCheck::RequireBranch("engine jobs", a_what, a_site, a_opcode, a_engine);
			logger::info("[EngineJobs] {} at {:#x} is hooked by {}; CS calls through it", a_what, CodeCheck::Offset(a_site), CodeCheck::ModuleName(target));
			return target;
		}

		/** @brief A call CS's replacement never makes: a_engine, or another plugin's hook, which then does not run (logged). */
		void RequireReplacedCall(std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_engine, std::string_view a_effect)
		{
			RenderGraph::Engine::CodeCheck::RequireSkippingCall("engine jobs", a_what, a_site, a_engine, "always (the job lists run as tasks)", a_effect);
		}

		/**
		* @brief A function CS replaces whole. Its entry must hold a_bytes, or another plugin's hook, which then does not run (logged).
		* Returns whether the entry holds the engine's bytes.
		*/
		bool RequireReplacedEntry(std::string_view a_what, std::uintptr_t a_function, std::span<const std::uint8_t> a_bytes)
		{
			namespace CodeCheck = RenderGraph::Engine::CodeCheck;
			if (CodeCheck::NoteSkippedEntry("engine jobs", a_what, a_function, "always (CS replaces the function)"))
				return false;
			CodeCheck::RequireBytes("engine jobs", a_what, a_function, a_bytes);
			return true;
		}

		/** @brief Called by the job stub after each entry RunJobsInternal ran. Any thread. */
		void OnEntry(const List* a_list, const void* a_state)
		{
			if (!t_depth)
				Fail(fmt::format("list '{}': an entry ran outside a counted RunJobsInternal call", NameOf(*a_list)));
			auto* slot = Find(a_list);
			if (!slot)
				Fail(fmt::format("list '{}': an entry ran before any counted Begin", NameOf(*a_list)));
			const auto round = slot->version.load();
			if (round == kNoRound || static_cast<std::int32_t>(round) != StateVersion(a_state))
				Fail(fmt::format("list '{}': an entry ran at version {} outside its round ({})", slot->name, StateVersion(a_state), round == kNoRound ? "none open" : fmt::format("open at {}", round)));
			const auto& entry = a_list->jobArray[StateEntry(a_state)];
			const auto data = reinterpret_cast<std::uintptr_t>(entry.data);
			const bool marker = data == g_signal || data == g_sync;
			EngineTrace::EntryEnds(IndexOf(*slot), slot->rounds, reinterpret_cast<std::uintptr_t>(entry.func), t_depth, marker);
			if (marker)
				++slot->markers;
			++slot->ran;
			++t_ran;
			// The render-safe barrier: the last of list 4's entries before its shadow-culling wait. Each runs once per round.
			if (a_list == g_sceneList.load(std::memory_order_relaxed) && StateEntry(a_state) < g_barrierEntries &&
				g_barrierRan.fetch_add(1, std::memory_order_acq_rel) + 1 == g_barrierEntries && g_barrierOpen.exchange(false, std::memory_order_acq_rel)) {
				const auto barrier = g_renderSafeRounds.fetch_add(1, std::memory_order_acq_rel) + 1;
				StallProbe::OnLookHop(StallProbe::LookHop::Barrier, static_cast<float>(barrier));
				if (const auto fn = g_renderSafeFn.load(std::memory_order_acquire))
					fn(barrier);
			}
			if (const auto watched = g_watchedCount.load(std::memory_order_acquire)) {
				const auto fn = reinterpret_cast<std::uintptr_t>(entry.func);
				for (std::uint32_t i = 0; i < watched; ++i)
					if (g_watched[i].thunk == fn) {
						++g_watched[i].seen;
						break;
					}
			}
		}

		/**
		* @brief Writes the job stub: RunJobsInternal's job call (mov edx,[rbx+0x10]; mov rax,[rdi]; add rdx,rdx; mov rcx,[rax+rdx*8+8];
		* call [rax+rdx*8]), then OnEntry(list in rdi, state in rbx). It has unwind data, so stack walks pass through it.
		*/
		std::uintptr_t PlaceJobStub(SKSE::Trampoline& a_trampoline)
		{
			std::vector<std::uint8_t> code = {
				0x48, 0x83, 0xEC, 0x28,        // sub rsp, 0x28
				0x8B, 0x53, 0x10,              // mov edx, [rbx+0x10]
				0x48, 0x8B, 0x07,              // mov rax, [rdi]
				0x48, 0x03, 0xD2,              // add rdx, rdx
				0x48, 0x8B, 0x4C, 0xD0, 0x08,  // mov rcx, [rax+rdx*8+8]
				0xFF, 0x14, 0xD0,              // call [rax+rdx*8]
				0x48, 0x89, 0xF9,              // mov rcx, rdi
				0x48, 0x89, 0xDA,              // mov rdx, rbx
				0x48, 0xB8                     // mov rax, imm64
			};
			const auto onEntry = reinterpret_cast<std::uintptr_t>(&OnEntry);
			for (int i = 0; i < 8; ++i)
				code.push_back(static_cast<std::uint8_t>(onEntry >> (i * 8)));
			code.insert(code.end(), { 0xFF, 0xD0,                // call rax
										0x48, 0x83, 0xC4, 0x28,  // add rsp, 0x28
										0xC3 });                 // ret
			while (code.size() % 4)
				code.push_back(0xCC);
			const auto codeSize = static_cast<std::uint32_t>(code.size());
			// UNWIND_INFO: version 1, a 4-byte prolog, one code: UWOP_ALLOC_SMALL of 0x28 at offset 4 (padded to two codes).
			const std::array<std::uint8_t, 8> unwind = { 0x01, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00 };
			// The unwind data must be 4-byte aligned: the block starts on 16 bytes.
			const auto raw = reinterpret_cast<std::uintptr_t>(a_trampoline.allocate(codeSize + unwind.size() + sizeof(RUNTIME_FUNCTION) + 15));
			auto* mem = reinterpret_cast<std::uint8_t*>(Util::AlignUp<std::uintptr_t>(raw, 16));
			std::memcpy(mem, code.data(), codeSize);
			std::memcpy(mem + codeSize, unwind.data(), unwind.size());
			auto* function = reinterpret_cast<RUNTIME_FUNCTION*>(mem + codeSize + unwind.size());
			function->BeginAddress = 0;
			function->EndAddress = codeSize;
			function->UnwindData = codeSize;
			if (!::RtlAddFunctionTable(function, 1, reinterpret_cast<DWORD64>(mem)))
				Fail("the job stub's unwind data could not be registered");
			return reinterpret_cast<std::uintptr_t>(mem);
		}
	}

	void Install()
	{
		if (Supported() && TurnedOff()) {
			// The lane's hooks expect the lists on the host threads.
			if (Switches::Value("CS_SIM_LANE") != "off")
				Fail("CS_ENGINE_JOBS=0 needs CS_SIM_LANE=off");
			logger::info("[EngineJobs] CS_ENGINE_JOBS=0: Skyrim's JobThreads run its job lists");
			return;
		}
		if (!Supported()) {
			if (!REL::Module::IsVR())
				logger::info("[EngineJobs] the job sites are checked for {} only; this runtime is {}, so Skyrim's JobThreads run its job lists",
					Util::Runtime::Names(Util::Runtime::kAll), REL::Module::get().version().string());
			return;
		}
		const bool se = !REL::Module::IsAE();
		static SKSE::Trampoline trampoline("CS engine jobs");
		trampoline.create(1024);

		const auto begin = REL::RelocationID(67991, 69352).address();
		const auto submit = REL::RelocationID(68008, 69376).address();
		const auto wait = REL::RelocationID(68009, 69377).address();
		const auto runJobs = REL::RelocationID(68010, 69378).address();
		const auto run = REL::RelocationID(68012, 69380).address();
		const auto notify = REL::RelocationID(68047, 69398).address();
		const auto clear = REL::RelocationID(68054, 69404).address();
		const auto callClear = REL::RelocationID(67994, 69355).address();
		const auto initThreads = REL::RelocationID(67999, 69362).address();
		g_signal = REL::RelocationID(523799, 410353).address();
		g_sync = REL::RelocationID(523800, 410354).address();

		// Check every site before writing any.
		const auto beginJumpA = begin + 0xB, beginJumpB = begin + 0x13;
		const auto submitRun = submit + REL::Relocate(0xC1, 0x1D2), submitNotify = submit + REL::Relocate(0xDF, 0x1F3);
		const auto workerRun = run + REL::Relocate(0x22C, 0x35C);
		// SE's JobThread::ThreadProc inlines the worker loop and calls RunJobsInternal itself; AE's calls the loop.
		const auto threadRun = se ? REL::ID(68058).address() + 0x313 : 0;
		const auto jobCall = runJobs + REL::Relocate(0xC0, 0xC7);
		// Main's init: mov r8d,[iMaxJobThreads]; xor edx,edx; xor ecx,ecx; call JobThread init.
		const auto initCall = REL::RelocationID(35548, 36547).address() + REL::Relocate(0x642, 0x9B2);
		// Begin's jumps, Submit's inline run and the JobThread init are called through by CS's replacements, so another plugin's hook on them
		// still runs. Submit's dispatch and the JobThreads' runs are never made, and Wait and CallClear are replaced whole: a hook there does
		// not run (logged once each).
		const auto submitA = ChainedTarget("JobList::Begin's first jump to Submit", beginJumpA, 0xE9, submit);
		const auto submitB = ChainedTarget("JobList::Begin's second jump to Submit", beginJumpB, 0xE9, submit);
		if (submitA != submitB)
			Fail(fmt::format("JobList::Begin's two jumps to Submit go to different code ({} and {}); CS calls one Submit for both",
				RenderGraph::Engine::CodeCheck::ModuleName(submitA), RenderGraph::Engine::CodeCheck::ModuleName(submitB)));
		const auto runInline = ChainedTarget("Submit's inline RunJobsInternal call", submitRun, 0xE8, runJobs);
		RequireReplacedCall("Submit's NotifyJobThreadForBegin call", submitNotify, notify, "does not run (CS dispatches the list as tasks)");
		RequireReplacedCall("the worker loop's RunJobsInternal call", workerRun, runJobs, "does not run (no list reaches the JobThreads)");
		if (threadRun)
			RequireReplacedCall("JobThread::ThreadProc's RunJobsInternal call", threadRun, runJobs, "does not run (no list reaches the JobThreads)");
		const auto initTarget = ChainedTarget("Main's init's JobThread init call", initCall, 0xE8, initThreads);
		// push rbx; sub rsp,0x20; cmp dword [rcx+0x10],0
		RequireReplacedEntry("JobList's Wait", wait, std::array<std::uint8_t, 10>{ 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x83, 0x79, 0x10, 0x00 });
		// mov rcx,[rcx]; test rcx,rcx; jnz Clear; ret
		if (RequireReplacedEntry("JobList::CallClear", callClear, std::array<std::uint8_t, 8>{ 0x48, 0x8B, 0x09, 0x48, 0x85, 0xC9, 0x0F, 0x85 }) &&
			(callClear + 12 + *reinterpret_cast<const std::int32_t*>(callClear + 8) != clear || *reinterpret_cast<const std::uint8_t*>(callClear + 12) != 0xC3))
			Fail("JobList::CallClear does not jump to Clear (another mod patched it)");
		// mov edx,[rbx+0x10]; mov rax,[rdi]; add rdx,rdx; mov rcx,[rax+rdx*8+8]; call [rax+rdx*8]. An indirect call through the job's
		// own pointer, rewritten inline, so it needs the engine's bytes: no call target to chain through.
		static constexpr std::array<std::uint8_t, 17> kJobCall = { 0x8B, 0x53, 0x10, 0x48, 0x8B, 0x07, 0x48, 0x03, 0xD2, 0x48, 0x8B, 0x4C, 0xD0, 0x08, 0xFF, 0x14, 0xD0 };
		RenderGraph::Engine::CodeCheck::RequireBytes("engine jobs", "RunJobsInternal's job call", jobCall, kJobCall);

		g_submit = reinterpret_cast<SubmitFn>(submitA);
		g_run = reinterpret_cast<RunFn>(runJobs);
		g_runInline = reinterpret_cast<RunFn>(runInline);
		g_clear = reinterpret_cast<ListFn>(clear);
		g_initThreads = reinterpret_cast<InitThreadsFn>(initTarget);
		std::ignore = trampoline.write_branch<5>(beginJumpA, &Begin);
		std::ignore = trampoline.write_branch<5>(beginJumpB, &Begin);
		std::ignore = trampoline.write_call<5>(submitRun, &RunInline);
		std::ignore = trampoline.write_call<5>(submitNotify, &Dispatch);
		std::ignore = trampoline.write_call<5>(workerRun, &RunOnJobThread);
		if (threadRun)
			std::ignore = trampoline.write_call<5>(threadRun, &RunOnJobThread);
		std::ignore = trampoline.write_call<5>(initCall, &InitJobThreads);
		// Wait is replaced whole: Finish jumps to it and the list's destructor calls it. Its entry's 5 bytes end inside sub; the
		// rest is never reached, so the boundary check is skipped.
		std::ignore = trampoline.write_branch<5>(wait, &Wait, true);
		// Its entry's 5 bytes end inside test rcx,rcx; the rest is never reached either.
		std::ignore = trampoline.write_branch<5>(callClear, &CallClear, true);
		// The job call becomes a call to the stub, padded with an 8-byte and a 4-byte NOP.
		const auto stub = PlaceJobStub(trampoline);
		std::array<std::uint8_t, 17> patch = { 0xE8, 0, 0, 0, 0, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x1F, 0x40, 0x00 };
		const auto rel = static_cast<std::int64_t>(stub) - static_cast<std::int64_t>(jobCall + 5);
		if (rel < INT32_MIN || rel > INT32_MAX)
			Fail("the job stub is out of a call's reach");
		const auto rel32 = static_cast<std::int32_t>(rel);
		std::memcpy(patch.data() + 1, &rel32, 4);
		REL::safe_write(jobCall, patch.data(), patch.size());

		// Its waits block now instead of spinning on SwitchToThread, so the main thread may run above the workers it waits for.
		// Plugin load runs on the main thread.
		if (!::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
			logger::warn("[EngineJobs] raising the main thread failed ({})", ::GetLastError());

		g_installed = true;
		::Testing::RegisterExitReport(Report);
		logger::info(
			"[EngineJobs] Skyrim's job lists run as tasks on the scheduler and their waits help, then block ({}); counted at Begin, each RunJobsInternal call, each entry and the "
			"clears; the main thread (thread {}) runs above normal",
			se ? "SE" : "AE", ::GetCurrentThreadId());
	}

	void LogEngineState()
	{
		if (!g_installed)
			return;
		const auto read = [](std::uintptr_t a_address) { return *reinterpret_cast<const std::uint64_t*>(a_address); };
		const auto threads = static_cast<std::uint32_t>(read(REL::RelocationID(523793, 410356).address()));
		// iMaxJobThreads:General, the Setting's value at +8.
		const auto maxThreads = static_cast<std::uint32_t>(read(REL::RelocationID(508784, 380745).address() + 8));
		const auto onCreate = read(REL::RelocationID(523797, 410357).address());
		const auto onStart = read(REL::RelocationID(523798, 410358).address());
		logger::info("[EngineJobs] {} JobThreads (iMaxJobThreads {}); JobThread callbacks: create {:#x}, start {:#x}; lists run on {} host threads", threads, maxThreads, onCreate,
			onStart, ::RenderGraph::Frame::SharedExecutor().HostJobs());
		if (threads != 1)
			Fail(fmt::format("Main's init made {} JobThreads, not 1", threads));
		// Without host threads no list runs, and the first load waits for its lists forever.
		if (::RenderGraph::Frame::SharedExecutor().HostJobs() == 0)
			Fail("the scheduler has no host threads for Skyrim's job lists");
		ResolveServingLists();
		if (!::RenderGraph::Engine::MainTick::Add("the render-safe barrier's check", [] { CheckBarriers(); }))
			Fail("the frame-job wait is not hooked, so a missed render-safe barrier would go unseen");
	}

	unsigned HostThreads(unsigned a_workers) noexcept
	{
		// Half the workers, at least two (the main thread does not help, and one thread is too few even at 4 CPUs) and at most the
		// six the lists ask for. With two free CPUs (4 CPUs), three: with two host threads the lists' jobs wait for one beside idle
		// workers. At 6 CPUs a third makes no difference. By the runtime, not by whether Install ran yet: the scheduler can be made
		// before it (a feature's load starting the shader compiles), and a scheduler made without host threads runs no list, so the
		// first load's waits never return.
		if (!Supported() || TurnedOff())
			return 0u;
		return a_workers == 2 ? 3u : std::clamp(a_workers / 2, 2u, kListThreads);
	}

	bool InJob() noexcept { return t_depth != 0; }

	bool Installed() noexcept { return g_installed; }

	const char* ListName(std::uint32_t a_list) noexcept
	{
		return a_list < g_slots.size() && g_slots[a_list].list.load(std::memory_order_acquire) ? g_slots[a_list].name : "";
	}

	std::uintptr_t EngineFunction(std::uintptr_t a_function) noexcept
	{
		for (std::uint32_t i = 0, n = g_watchedCount.load(std::memory_order_acquire); i < n; ++i)
			if (g_watched[i].thunk == a_function)
				return g_watched[i].original;
		return a_function;
	}

	void WatchFrameJob(std::uintptr_t a_thunk, std::uintptr_t a_original, const std::atomic<std::uint64_t>* a_calls, const char* a_name)
	{
		const auto count = g_watchedCount.load(std::memory_order_relaxed);
		if (!g_installed || count == g_watched.size())
			return;
		auto& watched = g_watched[count];
		watched.thunk = a_thunk;
		watched.original = a_original;
		watched.calls = a_calls;
		watched.name = a_name;
		g_watchedCount.store(count + 1, std::memory_order_release);
	}

	void OnUpdateEnd()
	{
		const auto count = g_watchedCount.load(std::memory_order_acquire);
		if (!count)
			return;
		// The serving thread has joined this update's lists when it is idle; only then are both counts final.
		const auto* serving = RE::JobListManager::ServingThread::GetSingleton();
		if (!serving || serving->GetServingThreadRuntimeData().states[1] != RE::JobListManager::kNone || serving->GetServingThreadRuntimeData().bProcessing) {
			++g_frameChecksSkipped;
			return;
		}
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& watched = g_watched[i];
			const auto calls = watched.calls->load();
			const auto seen = watched.seen.load();
			if (calls != seen)
				Fail(fmt::format("the stall probe's {} ran {} times, the dispatch hook saw {}", watched.name, calls, seen));
		}
		++g_frameChecks;
	}

	void SetRenderSafeCallback(RenderSafeFn a_fn) noexcept { g_renderSafeFn.store(a_fn, std::memory_order_release); }

	std::uint64_t FrameRounds() noexcept { return g_frameRounds.load(std::memory_order_acquire); }

	std::uint64_t RenderSafeRounds() noexcept { return g_renderSafeRounds.load(std::memory_order_acquire); }

	void CheckBarriers()
	{
		if (!g_installed)
			return;
		// Final only once the serving thread is idle: its lists are joined.
		const auto* serving = RE::JobListManager::ServingThread::GetSingleton();
		if (!serving || serving->GetServingThreadRuntimeData().states[1] != RE::JobListManager::kNone || serving->GetServingThreadRuntimeData().bProcessing)
			return;
		const auto frames = g_frameRounds.load(std::memory_order_acquire), barriers = g_renderSafeRounds.load(std::memory_order_acquire);
		if (frames != barriers)
			Fail(fmt::format("{} frame-job rounds began and {} render-safe barriers fired: an update's list 4 ran without its barrier", frames, barriers));
		++g_barrierChecks;
	}
}
