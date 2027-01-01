// The simulation lane's overlapped tail: its state, the hooks that defer or gate its work, the join and the install.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"
#include "Simulation/Lane/Physics.h"

#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/SideEffects.h"
#include "Utils/AtomicStats.h"
#include "Utils/Clocks.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <string>

namespace Simulation::Lane::detail::Tail
{
	// A lane pass returns from its frame-job wait once list 4's rows before Cell animations are done. The rest of list 4 (the Havok step, ragdolls) and
	// lists 5-7 then run on the host threads beside the main passes that follow, and the next lane pass joins them.
	// Only NPC work may run beside the main thread. Jobs with engine-wide effects run on the main thread instead: the head jobs (Garbage, Ref movement,
	// Havok reset) at list 4's end, the others at the join, as do EntryBatchEnd's flush and WaterCollisions.
	std::atomic<bool> g_step{ false };         // the running lane step is overlapped
	std::atomic<bool> g_outstanding{ false };  // the tail runs beside the main thread
	std::atomic<std::uint64_t> g_joins{ 0 };
	void* g_stages = nullptr;                    // BSThreadStagesManager, from the reset call
	bool g_resetSkipped = false;                 // main thread: this pass did not reset the stage events
	float g_laneGame = 0.0f, g_laneReal = 0.0f;  // the overlapped step's time, for the join's work

	std::uint32_t g_playerHandle = 0;
	std::atomic<void (*)(void*)> g_afterRagdolls{ nullptr };
	std::atomic<void*> g_afterRagdollsArg{ nullptr };

	Stats g_stats;
	std::atomic<std::int64_t> g_releaseNs{ 0 }, g_lastWriterEndNs{ 0 };

	bool OnMainThread() { return ::FrameAnchors::IsMainThread(); }

	namespace
	{
		std::atomic<std::uint32_t> g_list4Done{ 0 }, g_headDone{ 0 };
		std::array<std::atomic<std::uint32_t>, kJobs> g_deferred{};
		// Non render-safe AI's two calls after its actor list.
		std::atomic<bool> g_aiPending{ false }, g_postAiPending{ false };
		std::atomic<std::uint32_t> g_preStep{ 0 };          // Cell animations was reached: list 4's rows before it are done
		bool g_headRun = false;                             // main thread: this step's head jobs ran
		std::atomic<bool> g_playerRagdollPending{ false };  // the player's Ragdoll post physics waits for the join

		/** @brief TLS +0x880 is the thread's stage event set: 1 on the main thread, 0 on job threads. */
		class AsJobThread
		{
		public:
			AsJobThread() :
				set(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(RE::GetStaticTLSData()) + 0x880)),
				saved(std::exchange(set, 0u))
			{}
			~AsJobThread() { set = saved; }
			AsJobThread(const AsJobThread&) = delete;
			AsJobThread& operator=(const AsJobThread&) = delete;

		private:
			std::uint32_t& set;
			std::uint32_t saved;
		};

		class LaneTimeScope
		{
		public:
			LaneTimeScope()
			{
				*g_delta = g_laneGame;
				*g_realDelta = g_laneReal;
				*g_frameAnimTime = g_laneGame;
			}
			~LaneTimeScope()
			{
				*g_delta = game;
				*g_realDelta = real;
				*g_frameAnimTime = anim;
			}
			LaneTimeScope(const LaneTimeScope&) = delete;
			LaneTimeScope& operator=(const LaneTimeScope&) = delete;

		private:
			const float game = *g_delta, real = *g_realDelta, anim = *g_frameAnimTime;
		};
	}

	/** @brief Whether the serving thread's work-done event (+0x60) is set. */
	bool Finished()
	{
		auto* serving = RE::JobListManager::ServingThread::GetSingleton();
		if (!serving)
			return true;
		const auto done = *reinterpret_cast<HANDLE*>(reinterpret_cast<std::uintptr_t>(serving) + 0x60);
		return ::WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
	}

	namespace
	{
		/**
		 * @brief A job of lists 4-7 that does not run beside the main thread. Host threads.
		 *
		 * Post process, IO and (on AE 1.7.104) Garbage set and put back the calling thread's render-unsafe bit (TLS +0x688). On the main thread that never
		 * races a clear, since only that thread clears it (SideEffects::ReleaseWriters).
		 */
		template <Job J>
		struct JobStub
		{
			static void thunk(void* a_data)
			{
				if (g_step.load(std::memory_order_acquire)) {
					g_deferred[J].fetch_add(1, std::memory_order_acq_rel);
					return;
				}
				func(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief List 4's end, on the serving thread, which waits here for the head jobs (RunHead). */
		struct ListFourEnd
		{
			static void thunk(void* a_data)
			{
				if (g_step.load(std::memory_order_acquire)) {
					g_list4Done.store(1, std::memory_order_release);
					g_list4Done.notify_all();
					g_headDone.wait(0, std::memory_order_acquire);
				}
				func(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Non render-safe AI's ProcessLists call after its actor list. */
		struct NrsProcessLists
		{
			static void thunk(RE::ProcessLists* a_lists, float a_delta)
			{
				if (g_step.load(std::memory_order_acquire)) {
					g_aiPending.store(true, std::memory_order_release);
					return;
				}
				func(a_lists, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Non render-safe AI's Main::PostAIJobUpdate: queued 3D attaches, grass, the task queue. */
		struct NrsPostAi
		{
			static void thunk(RE::Main* a_main)
			{
				if (g_step.load(std::memory_order_acquire)) {
					g_postAiPending.store(true, std::memory_order_release);
					return;
				}
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		enum class Writer
		{
			Particles,
			AnimatedCellObjects
		};
		template <Writer W>
		struct WriterJob
		{
			static void thunk(void* a_data)
			{
				const WriterScope scope;
				func(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Non render-safe AI's job for one actor: its world pass, bodies, face and lights. */
		struct ActorJob
		{
			static void thunk(std::uint32_t a_handle)
			{
				const WriterScope scope;
				func(a_handle);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief List 4's first row after its sync. Reaching it releases the lane pass and starts the tail. The writer span lets go during the step proper,
		 * which writes only Havok state.
		 */
		struct CellAnimations
		{
			static void thunk(void* a_data)
			{
				if (!g_step.load(std::memory_order_acquire)) {
					func(a_data);
					return;
				}
				g_releaseNs.store(Util::ClockNs(), std::memory_order_relaxed);
				g_lastWriterEndNs.store(0, std::memory_order_relaxed);
				// Before the release: this job's writer span and the main thread's next pass must see the tail outstanding.
				g_outstanding.store(true, std::memory_order_release);
				const auto phases = Physics::PlayerPhases();
				g_preStep.store(1, std::memory_order_release);
				g_preStep.notify_all();
				Physics::WaitStepDue(phases);
				const WriterScope scope;
				func(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The player's waits for the join, since the main thread's Player3D writes the player's 3D beside the tail. */
		struct RagdollActor
		{
			static std::uintptr_t thunk(std::uintptr_t a_handle, std::uintptr_t a_b, std::uintptr_t a_c, std::uintptr_t a_d)
			{
				if (!g_step.load(std::memory_order_acquire))
					return func(a_handle, a_b, a_c, a_d);
				if (g_playerHandle && static_cast<std::uint32_t>(a_handle) == g_playerHandle) {
					g_playerRagdollPending.store(true, std::memory_order_release);
					return 0;
				}
				const WriterScope scope;
				return func(a_handle, a_b, a_c, a_d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Reads the entry count (+0x50) of BGSSaveLoadManager's save queue (+0x370 SE, +0x3B8 AE). */
		bool SaveOrLoadQueued()
		{
			auto* manager = RE::BGSSaveLoadManager::GetSingleton();
			if (!manager)
				return false;
			return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(manager) + REL::Relocate(0x3C0, 0x408)) != 0;
		}

		/** @brief What ProcessQueuedMove (AE 40438) acts on: queuedTargetLoc.isValid and the go-to-jail flag. Both moved by 8 bytes on AE 1.7.104. */
		bool MoveQueued()
		{
			const auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player)
				return false;
			const auto base = reinterpret_cast<std::uintptr_t>(player);
			return *reinterpret_cast<const std::uint8_t*>(base + Util::VersionedRelocation::Select(0x682, 0x68A, 0x692)) != 0 ||
			       (*reinterpret_cast<const std::uint8_t*>(base + Util::VersionedRelocation::Select(0xBDC, 0xBE4, 0xBEC)) & 0x40) != 0;
		}
	}

	/**
	 * @brief Whether the pass starts with a save, a load or a queued move (a cell change), which reads or replaces what the tail writes. A pause that
	 * begins later in the pass joins in UpdatePlayer.
	 */
	bool SpecialPass()
	{
		static const auto* loading = reinterpret_cast<const std::uint8_t*>(REL::RelocationID(514186, 400336).address());
		return *loading != 0 || SaveOrLoadQueued() || MoveQueued();
	}

	namespace
	{
		/** @brief Main thread. The head jobs, with the lane step's time, then list 5 may start. */
		void RunHead()
		{
			if (g_headRun || !g_list4Done.load(std::memory_order_acquire))
				return;
			g_headRun = true;
			{
				const AsJobThread asJob;
				const LaneTimeScope laneTime;
				JobStub<kGarbage>::func(nullptr);
				JobStub<kRefMovement>::func(nullptr);
				JobStub<kHavokReset>::func(nullptr);
			}
			g_headDone.store(1, std::memory_order_release);
			g_headDone.notify_all();
		}

		// Main::UpdateHousekeeping runs one of seven cases per update, by this counter.
		std::int32_t* g_housekeepingCase = nullptr;
		constexpr std::int32_t kFaceGenCase = 2;
		bool g_faceGenOwed = false;  // main thread

		/**
		 * @brief The housekeeping round robin. Its FaceGen case (BSFaceGenManager, AE 26826) races the tail's BSFaceGenNiNode updates (SE 26417, AE 26998),
		 * so beside a tail it waits for the join and this update runs no case.
		 */
		struct Housekeeping
		{
			static void thunk(RE::Main* a_main)
			{
				if (*g_housekeepingCase == kFaceGenCase && g_outstanding.load(std::memory_order_acquire) && OnMainThread()) {
					g_faceGenOwed = true;
					*g_housekeepingCase = kFaceGenCase + 1;
					return;
				}
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void RunOwedFaceGen()
		{
			if (!std::exchange(g_faceGenOwed, false))
				return;
			const auto next = *g_housekeepingCase;
			*g_housekeepingCase = kFaceGenCase;
			Housekeeping::func(RE::Main::GetSingleton());
			*g_housekeepingCase = next;
		}

		std::uint32_t g_batchEndsOwed = 0;  // main thread
		void* g_batchWorld = nullptr;       // main thread: the world those batches were begun on

		/**
		 * @brief Main::Update's add and remove batch end at its entry (bhkWorld SE 76072, AE 77906). Its flush takes the world's write lock, but Cell
		 * animations reads bodies and the water phantoms' overlap lists outside that lock, so beside the tail the batch stays open until the join. The
		 * tail's step still flushes the queued removes at its own start (AE 77851 +0x97), before Cell animations goes on; InstallBatchQueues keeps those
		 * flushes from dropping the waiting adds.
		 */
		struct EntryBatchEnd
		{
			static void thunk(void* a_world, bool a_flag)
			{
				if (a_world && !a_flag && g_outstanding.load(std::memory_order_acquire) && OnMainThread() && (!g_batchWorld || g_batchWorld == a_world)) {
					g_batchWorld = a_world;
					++g_batchEndsOwed;
					return;
				}
				func(a_world, a_flag);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void RunOwedBatchEnds()
		{
			for (; g_batchEndsOwed; --g_batchEndsOwed)
				EntryBatchEnd::func(g_batchWorld, false);
			g_batchWorld = nullptr;
		}

		/**
		 * @brief The water collision update at the end of Cell animations. It reads the water phantoms, their zones and bodies outside the world's lock,
		 * while the main thread adds and removes them and frees a detached cell's zones. So the tail leaves it to the join, and lists 5-7 see the water
		 * state of the step before.
		 */
		struct WaterCollisions
		{
			static void thunk(float a_delta)
			{
				if (g_step.load(std::memory_order_acquire) && !OnMainThread() && g_outstanding.load(std::memory_order_acquire)) {
					g_waterDelta.store(a_delta, std::memory_order_relaxed);
					g_waterOwed.store(true, std::memory_order_release);
					return;
				}
				func(a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static inline std::atomic<float> g_waterDelta{ 0.0f };
			static inline std::atomic<bool> g_waterOwed{ false };
		};

		void RunOwedWaterCollisions()
		{
			if (!WaterCollisions::g_waterOwed.exchange(false, std::memory_order_acq_rel))
				return;
			const LaneTimeScope laneTime;
			WaterCollisions::func(WaterCollisions::g_waterDelta.load(std::memory_order_relaxed));
		}
	}

	/** @brief Main thread. The deferred jobs run in the lists' order with the step's time, then the sync point. */
	void Join()
	{
		if (!g_outstanding.load(std::memory_order_acquire) || !OnMainThread())
			return;
		const auto start = Util::ClockNs();
		const bool waited = !Finished();
		// The writers wait while a read window is open, and the step for a player phase. Neither may hold the join.
		CloseWindow();
		Physics::JoinBegin();
		g_list4Done.wait(0, std::memory_order_acquire);
		RunHead();
		RenderGraph::Engine::MainTick::WaitForFrameJobsOriginal();
		Physics::JoinEnd();
		g_stats.joinWaitNs.fetch_add(Util::ClockNs() - start, std::memory_order_relaxed);
		if (const auto release = g_releaseNs.load(std::memory_order_relaxed)) {
			const auto end = std::max(g_lastWriterEndNs.load(std::memory_order_relaxed), release);
			Util::AtomicMax(g_stats.longestNs, end - release);
		}
		g_outstanding.store(false, std::memory_order_release);
		g_joins.fetch_add(1, std::memory_order_release);
		g_step.store(false, std::memory_order_release);
		g_list4Done.store(0, std::memory_order_relaxed);
		g_headDone.store(0, std::memory_order_relaxed);
		g_preStep.store(0, std::memory_order_relaxed);
		g_headRun = false;
		g_cave.laneOn = 0;
		// First, as vanilla ends the batch before that pass's frame jobs. The engine takes an open batch for a load in progress and then does not move a
		// body that a death turns dynamic to its world (bhkBlendCollisionObject::Func43, AE 78910): a kill in Post process would leave shields and other
		// loose bodies frozen.
		RunOwedBatchEnds();
		{
			const AsJobThread asJob;
			const LaneTimeScope laneTime;
			Physics::AtJoin();
			if (g_playerRagdollPending.exchange(false, std::memory_order_acq_rel))
				RagdollActor::func(g_playerHandle, 0, 0, 0);
			if (const auto call = g_afterRagdolls.exchange(nullptr, std::memory_order_acq_rel))
				call(g_afterRagdollsArg.load(std::memory_order_relaxed));
			for (auto n = g_deferred[kVmRenderSafe].exchange(0); n; --n)
				JobStub<kVmRenderSafe>::func(nullptr);
			for (auto n = g_deferred[kIo].exchange(0); n; --n)
				JobStub<kIo>::func(nullptr);
			if (g_aiPending.exchange(false, std::memory_order_acq_rel)) {
				static const auto counter = Fn<void (*)(RE::ProcessLists*, bool)>(REL::RelocationID(40365, 41379));
				auto* lists = RE::ProcessLists::GetSingleton();
				counter(lists, true);
				// The job read its delta after the lane pass put the main pass's back.
				NrsProcessLists::func(lists, g_laneGame);
				counter(lists, false);
			}
			if (g_postAiPending.exchange(false, std::memory_order_acq_rel))
				NrsPostAi::func(RE::Main::GetSingleton());
			for (auto n = g_deferred[kPostProcess].exchange(0); n; --n)
				JobStub<kPostProcess>::func(nullptr);
			for (auto n = g_deferred[kFaceMorphing].exchange(0); n; --n)
				JobStub<kFaceMorphing>::func(nullptr);
		}
		RunOwedFaceGen();
		// Sky, Shared particles, Update grass.
		Snapshot::SideEffects::AtFrameJobsJoined();
		{
			const AsJobThread asJob;
			for (auto n = g_deferred[kPostReset].exchange(0); n; --n)
				JobStub<kPostReset>::func(nullptr);
		}
		for (auto& count : g_deferred)
			count.store(0, std::memory_order_relaxed);
		// After the batch ends, so no phantom it lists holds freed zones.
		RunOwedWaterCollisions();
		TexturesWritten();
		Simulation::detail::SyncPoint(g_laneGame, g_laneReal);
		g_stats.joins.fetch_add(1, std::memory_order_relaxed);
		if (waited)
			g_stats.joinsWaited.fetch_add(1, std::memory_order_relaxed);
		if (!g_pass.active)
			g_chainDecoupled.store(false, std::memory_order_release);
	}

	namespace
	{
		/**
		 * @brief True skips the engine's wait. An overlapped lane pass waits for list 4's rows before Cell animations, a pass beside a tail for nothing.
		 */
		bool WaitHook()
		{
			if (g_overlapPass && g_step.load(std::memory_order_acquire)) {
				g_preStep.wait(0, std::memory_order_acquire);
				g_stats.steps.fetch_add(1, std::memory_order_relaxed);
				// At a capped rate list 4 may already have ended.
				RunHead();
				return true;
			}
			if (g_outstanding.load(std::memory_order_acquire)) {
				if (!g_pass.active)
					::RenderGraph::Fatal("simulation lane", "a paused pass reached its frame-job wait beside a running step");
				RunHead();
				return true;
			}
			return false;
		}

		/** @brief A tail that is done is joined here, so the idle callbacks can run at a main-only pass too. */
		bool Busy()
		{
			if (g_outstanding.load(std::memory_order_acquire) && Finished())
				Join();
			return g_outstanding.load(std::memory_order_acquire);
		}

		/**
		 * @brief A read window lasts from here to the stage reset: plugins that detour the entry write to the engine there (CBPC its NPC physics bones,
		 * which the tail's world pass reads and writes).
		 */
		struct MainUpdate
		{
			static void thunk(RE::Main* a_main)
			{
				// Start list 5 now if list 4 has ended, not at the next tick or join.
				if (g_step.load(std::memory_order_acquire))
					RunHead();
				OpenWindow(WindowSite::Entry);
				func(a_main);
				CloseWindow();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief A quit to the main menu, after Main::Update. It unloads the world, whose portal graphs the tail reads, and a quit from an unpaused menu, a
		 * script or the console finds the tail outstanding.
		 */
		struct ResetGame
		{
			static void thunk(RE::Main* a_main)
			{
				Join();
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief Main::Update's last call. IED and SDS jump from the epilogue behind it to code that writes actor 3D, so the tail's writers wait from here
		 * until Main::Update returns.
		 */
		struct LastCall
		{
			static void thunk(void* a_this)
			{
				func(a_this);
				OpenWindow(WindowSite::Epilogue);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Update's "frame jobs running" test before its own UI pump. The tail has no UI job, so the main thread pumps beside it. */
		struct UiPumpGate
		{
			static bool thunk(std::uint32_t a_state)
			{
				if (a_state == 0 && g_outstanding.load(std::memory_order_acquire) && OnMainThread())
					return false;
				return func(a_state);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// The caves compare thread ids. Install runs on the main thread.
		g_cave.mainThread = ::GetCurrentThreadId();
		namespace Check = RenderGraph::Engine::CodeCheck;
		// Every check comes before the first patch. Each thunk calls whatever its call held, which may be another plugin's hook.
		const auto uiGate = InMainUpdate(0x5BA, 0xA7A, 0xA8C);
		const auto nrsLists = At(REL::RelocationID(38133, 39089), 0x177, 0x18F);
		const auto nrsPostAi = At(REL::RelocationID(38133, 39089), 0x1C5, 0x1DD);
		const auto housekeeping = InMainUpdate(0x44E, 0x7F6, 0x808);
		const auto entryBatchEnd = InMainUpdate(0x90, 0xAB, 0xAB);
		Check::RequireChainedCall("simulation lane", "Main::Update's UI gate", uiGate, REL::RelocationID(34551, 35406).address());
		Check::RequireChainedCall("simulation lane", "Non render-safe AI's lists", nrsLists, REL::RelocationID(40370, 41384).address());
		Check::RequireChainedCall("simulation lane", "Non render-safe AI's post AI", nrsPostAi, REL::RelocationID(35586, 36592).address());
		Check::RequireChainedCall("simulation lane", "Main::Update's housekeeping", housekeeping, REL::RelocationID(35568, 36567).address());
		Check::RequireChainedCall("simulation lane", "Main::Update's entry batch end", entryBatchEnd, REL::RelocationID(76072, 77906).address());
		const auto lastCall = InMainUpdate(0x754, 0xC37, 0xC49);
		Check::RequireChainedCall("simulation lane", "Main::Update's last call", lastCall, REL::RelocationID(100571, 107306).address());
		// Main::Update's TexcoordOffset flip (`xor dword [rip+d], 1`) becomes CS's, since the tail's controllers pick the buffer to write by the index.
		const auto flip = REL::RelocationID(35565, 36564).address() + REL::Relocate(0x210, 0x227);
		{
			const auto* b = reinterpret_cast<const std::uint8_t*>(flip);
			const auto target = flip + 7 + *reinterpret_cast<const std::int32_t*>(flip + 2);
			if (b[0] != 0x83 || b[1] != 0x35 || b[6] != 0x01 ||
				target != reinterpret_cast<std::uintptr_t>(&RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer)) {
				const auto patch = Check::ForeignBranchIn(flip - 4, flip + 7);
				RenderGraph::Fatal("simulation lane", fmt::format("Main::Update's texture transform flip at {:#x} is {}", Check::Offset(flip),
														  patch ? fmt::format("patched by {}", Check::ModuleName(Check::BranchTarget(patch))) : "not the engine's code, and no plugin's hook covers it"));
			}
		}
		// SetFrameDelta stores the step time just below the frame delta, and the psi-step size just above it.
		PatchReads(g_delta, g_frameAnimTime, g_havokFrameDelta, g_havokFrameDelta - 1, g_havokFrameDelta + 1);
		stl::write_thunk_call<UiPumpGate>(uiGate);
		stl::write_thunk_call<NrsProcessLists>(nrsLists);
		stl::write_thunk_call<NrsPostAi>(nrsPostAi);
		g_housekeepingCase = reinterpret_cast<std::int32_t*>(REL::RelocationID(517026, 403534).address());
		stl::write_thunk_call<Housekeeping>(housekeeping);
		stl::write_thunk_call<EntryBatchEnd>(entryBatchEnd);
		stl::write_thunk_call<LastCall>(lastCall);
		bool ok = true;
		const auto detour = [&]<class T>(T*, REL::RelocationID a_id) {
			stl::detour_thunk<T>(a_id);
			ok = ok && T::func.address() != 0;
		};
		detour(static_cast<ListFourEnd*>(nullptr), REL::RelocationID(38120, 39076));
		detour(static_cast<JobStub<kGarbage>*>(nullptr), REL::RelocationID(38121, 39077));
		detour(static_cast<JobStub<kRefMovement>*>(nullptr), REL::RelocationID(38122, 39078));
		detour(static_cast<JobStub<kHavokReset>*>(nullptr), REL::RelocationID(38129, 39085));
		detour(static_cast<JobStub<kPollControls>*>(nullptr), REL::RelocationID(38135, 39091));
		detour(static_cast<JobStub<kPostProcess>*>(nullptr), REL::RelocationID(38136, 39092));
		detour(static_cast<JobStub<kFaceMorphing>*>(nullptr), REL::RelocationID(38139, 39096));
		detour(static_cast<JobStub<kPostReset>*>(nullptr), REL::RelocationID(38142, 39099));
		detour(static_cast<WriterJob<Writer::Particles>*>(nullptr), REL::RelocationID(38132, 39088));
		detour(static_cast<WriterJob<Writer::AnimatedCellObjects>*>(nullptr), REL::RelocationID(38143, 39100));
		detour(static_cast<ActorJob*>(nullptr), REL::RelocationID(40430, 41446));
		detour(static_cast<MainUpdate*>(nullptr), REL::RelocationID(35565, 36564));
		detour(static_cast<ResetGame*>(nullptr), REL::RelocationID(35593, 36601));
		detour(static_cast<StageReset*>(nullptr), REL::RelocationID(68163, 69510));
		detour(static_cast<CellAnimations*>(nullptr), REL::RelocationID(38111, 39067));
		detour(static_cast<RagdollActor*>(nullptr), REL::RelocationID(40431, 41447));
		detour(static_cast<JobStub<kVmRenderSafe>*>(nullptr), REL::RelocationID(38117, 39073));
		detour(static_cast<JobStub<kIo>*>(nullptr), REL::RelocationID(38128, 39084));
		detour(static_cast<WaterCollisions*>(nullptr), REL::RelocationID(31305, 32089));
		ok = ok && InstallBatchQueues();
		if (!ok)
			RenderGraph::Fatal("simulation lane", "a job of the overlapped tail could not be detoured after its call sites were patched");
		static constexpr std::uint8_t kNops[7] = { 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 };
		REL::safe_write(flip, kNops, sizeof(kNops));
		RenderGraph::Engine::MainTick::SetWaitHook(&WaitHook, &Busy);
		logger::info("[Lane] tail: the Havok step, Ragdoll post physics and lists 5-7 of a lane step run beside the main passes that follow; {} frame-delta reads patched", g_cavesPatched);
	}
}
