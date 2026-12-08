// The simulation lane: its state, the pass rule, the lane step's time, the sync point and the public API. See Lane.h and
// docs/development/plans/rw-b5.md. Main::Update's call sites are in LaneSites.cpp, the overlapped tail in LaneTail.cpp.

#include "Simulation/Lane.h"
#include "Simulation/LaneInternal.h"
#include "Simulation/Physics.h"
#include "Simulation/Publication.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/Switches.h"
#include "Snapshot/CopyGroup.h"
#include "Utils/FrameTiming.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <mutex>

namespace Simulation::Lane
{
	using namespace detail;

	namespace
	{
		std::atomic<std::uint32_t> g_mode{ static_cast<std::uint32_t>(Mode::Decoupled) };
		std::atomic<std::uint32_t> g_rate{ kRateDefault };
		// The engine's longest frame delta: BSTimer::Update clamps one update to 1/6 s.
		constexpr float kMaxStepSeconds = 1.0f / 6.0f;
		// A lane step at the latest after this long, whatever the rate.
		constexpr float kForceStepSeconds = 0.25f;
		// The last pass's main game seconds, for CS's readers of the frame delta (FrameSeconds).
		std::atomic<float> g_mainSeconds{ 0.0f };
		float g_accGame = 0.0f, g_accReal = 0.0f;
		// The step rule's phase: real time against a fixed grid of lane periods. A pass steps the lane when its end is the nearest to the
		// next grid point, and the grid moves on by one period, so the steps keep the configured rate however the passes fall.
		float g_phase = 0.0f;
		std::uint64_t g_steps = 0;
		// NpcGeneration: stepped at each sync point, or at each call when nothing is kept. Main thread.
		std::uint64_t g_npcGeneration = 1;
		std::uint64_t g_textureStep = 1;
		// Every flip of that buffer, in every mode: the controllers stamp their texcoord records with it (TextureFlips).
		std::atomic<std::uint64_t> g_textureFlips{ 1 };
		std::atomic<std::uint64_t> g_flipsUndone{ 0 };
		void (*g_beforeCapture)() = nullptr;  // set at install (SetBeforeCapture)
	}

	namespace detail
	{
		bool g_available = false;
		Pass g_pass;
		// The pass is decoupled: the frame jobs skip the player's parts (they ran on the main thread).
		std::atomic<bool> g_chainDecoupled{ false };
		// The pass runs no lane step: the main thread skips the lane's call sites. Main thread only.
		bool g_mainOnly = false;
		// The pass is a lane pass whose lists 5-7 run beside the main passes that follow. Main thread only.
		bool g_overlapPass = false;
		// The inline player 3D update runs: its wait for stage 7 is skipped.
		thread_local bool t_inline3D = false;
		// The texture transforms' buffer (BSShaderManager::State +0x120) flips once a lane step: at the first pass after a step's
		// list 4, where the step's controllers wrote the other buffer. Main::Update flips it every unpaused pass; a main-only pass that
		// follows no step flips it back, so the passes between two steps read the newest step's values, not two steps in turn. Main thread.
		bool g_flipOwed = true;
		Window g_window;
		std::atomic<std::uint64_t> g_totalPasses{ 0 }, g_totalLane{ 0 }, g_totalMainOnly{ 0 };
		std::atomic<std::uint64_t> g_skips{ 0 }, g_chainSkips{ 0 }, g_messages{ 0 }, g_earlyStage9{ 0 };

		// The engine's timer and time globals.
		float* g_delta = nullptr;          // BSTimer.delta (SE 523660 / AE 410199)
		float* g_realDelta = nullptr;      // BSTimer.realTimeDelta (SE 523661 / AE 410200)
		float* g_frameAnimTime = nullptr;  // Main::QFrameAnimTime (SE 516940 / AE 403447)
		std::uint32_t* g_complex = nullptr;  // gSceneComplexCounter (SE 516932 / AE 403438)
		float* g_havokFrameDelta = nullptr;  // the Havok world's frame delta: bhkWorld::SetFrameDelta's first store

		// ---- the player's main iteration ----

		// The foot IK raycast DB (BGSFootIkRaycastInterfaceDB; its pointer is SE 514961 / AE 401101). It keeps one 0x38-byte entry per
		// actor: the handle at +0x08, a free mark at +0x2E and at +0x30 the "foot IK holds the height" flag. The foot IK's ground
		// raycasts set the flag during the actor's animation update. While it is set, the movement's bhkCharacterMoveFinishEvent handler
		// (SE 0x140731a50 / AE 0x1407c8ca0) keeps the location's z instead of taking the controller's, and the 3D update's root motion
		// (SE 0x1407314a0 / AE 0x1407c8560) adds the animation's motion instead of easing toward the controller. The Player animation job
		// (SE 38099 / AE 39055) clears every flag (SE 0x1404e83d0 / AE 0x140542e40) right before the player's animation, so the player's
		// movement and 3D update always read the flag its last animation set.
		// Decoupled, the player's animation runs on the main thread every pass. The player's part of the clear runs with it
		// (PlayerMovementAndAnimation), and the job's clear on a lane step leaves the player's flag alone (FootIk::Clear). The job's clear
		// would otherwise reach the player between its animation and its next movement and 3D update.
		namespace FootIk
		{
			std::atomic<std::uint32_t> g_playerHandle{ 0 };

			/** @brief The player's flag in the DB, or null when the player has no entry. */
			std::uint8_t* PlayerFlag()
			{
				const auto handle = g_playerHandle.load(std::memory_order_relaxed);
				auto* db = *reinterpret_cast<std::uint8_t**>(REL::RelocationID(514961, 401101).address());
				if (!db || !handle)
					return nullptr;
				auto* entries = *reinterpret_cast<std::uint8_t**>(db + 0x40);
				const auto count = *reinterpret_cast<std::uint32_t*>(db + 0x50);
				for (std::uint32_t i = 0; i < count; ++i) {
					auto* entry = entries + i * 0x38;
					if (entry[0x2E] == 0 && *reinterpret_cast<std::uint32_t*>(entry + 0x08) == handle)
						return entry + 0x30;
				}
				return nullptr;
			}
		}

		/** @brief The player's movement and animation, as the movement and Player animation jobs run them. Main thread. */
		void PlayerMovementAndAnimation()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists)
				return;
			// The movement queue (SE 40296 / AE 41306): the player's entry with delta x the player's time multiplier, when
			// ProcessLists +0x1E5 (run movement) is set; UpdatePlayerMovementJob calls SE 36359 / AE 37350.
			const bool runMovement = *reinterpret_cast<const bool*>(reinterpret_cast<std::uintptr_t>(lists) + 0x1E5);
			if (player->GetActorRuntimeData().currentProcess && runMovement) {
				using Multiplier = float (*)(void*);
				using Move = void (*)(RE::Actor*, float);
				static const auto multiplier = Fn<Multiplier>(43104, 44301);
				static const auto move = Fn<Move>(36359, 37350);
				void* vats = RE::VATS::GetSingleton();
				move(player, *g_delta * (vats ? multiplier(vats) : 1.0f));
			}
			// The Player animation job: the player's part of the foot IK clear, then the job's tail call (SE 40358 / AE 41371): the graph
			// update and the pose, with its own gate.
			FootIk::g_playerHandle.store(player->GetHandle().native_handle(), std::memory_order_relaxed);
			if (auto* flag = FootIk::PlayerFlag())
				*flag = 0;
			using Animate = void (*)(RE::ProcessLists*);
			static const auto animate = Fn<Animate>(40358, 41371);
			animate(lists);
		}

		/** @brief The player's part of Non render-safe AI (SE 39446 / AE 40522, then the equip queue, SE 38789 / AE 39814). Main thread. */
		void Player3D()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists || !player->Get3D())
				return;
			using Counter = void (*)(RE::ProcessLists*, bool);
			using Update3D = void (*)(RE::PlayerCharacter*);
			using Equips = void (*)(RE::AIProcess*, RE::Actor*);
			static const auto counter = Fn<Counter>(40365, 41379);
			static const auto update3D = Fn<Update3D>(39446, 40522);
			static const auto equips = Fn<Equips>(38789, 39814);
			// The job raises the world-pass counter around its actors and the player (the mount's pass needs it).
			counter(lists, true);
			t_inline3D = true;
			update3D(player);
			if (auto* process = player->GetActorRuntimeData().currentProcess)
				equips(process, player);
			t_inline3D = false;
			counter(lists, false);
		}

		/** @brief The lane step's time in the engine's globals, for the lane's span of the pass. Main thread, before the frame jobs start. */
		void EnterLaneTime()
		{
			float game = g_accGame, real = g_accReal;
			if (real > kMaxStepSeconds) {
				game *= kMaxStepSeconds / real;
				real = kMaxStepSeconds;
			}
			g_accGame = g_accReal = 0.0f;
			g_pass.laneGame = game;
			g_pass.laneReal = real;
			*g_delta = game;
			*g_realDelta = real;
			*g_frameAnimTime = game;
			// What UpdateTimeManager tells the Havok world (SE 76017 / AE 77850).
			using SetFrameDelta = void (*)(float, bool, bool);
			static const auto setFrameDelta = Fn<SetFrameDelta>(76017, 77850);
			const auto* vats = RE::VATS::GetSingleton();
			const bool vatsMode = vats && *reinterpret_cast<const std::int32_t*>(reinterpret_cast<std::uintptr_t>(vats) + 0x20) == 4;
			setFrameDelta(game, *g_complex != 0, vatsMode);
			// The Havok split's input set keeps the step's time inputs for its step's start.
			Physics::OnLaneStepTime();
			Tail::g_laneGame = game;
			Tail::g_laneReal = real;
			// The overlapped step's copies for its tail's reads: main-only passes write their own deltas while it runs.
			if (g_overlapPass) {
				Tail::g_cave.copies[Tail::kDeltaCopy] = game;
				Tail::g_cave.copies[Tail::kAnimCopy] = game;
				Tail::g_cave.copies[Tail::kHavokCopy] = g_havokFrameDelta ? *g_havokFrameDelta : game;
				Tail::g_cave.copies[Tail::kStepCopy] = g_havokFrameDelta ? g_havokFrameDelta[-1] : game;
				Tail::g_cave.copies[Tail::kStepSizeCopy] = g_havokFrameDelta ? g_havokFrameDelta[1] : game;
				Tail::g_cave.laneOn = 1;
				// Async: this step's Havok step runs in the tail.
				const bool async = Tail::g_async && Physics::AsyncOn();
				if (async) {
					auto* player = RE::PlayerCharacter::GetSingleton();
					Tail::g_playerHandle = player ? player->GetHandle().native_handle() : 0;
				}
				Tail::g_stepAsync.store(async, std::memory_order_release);
				Tail::g_step.store(true, std::memory_order_release);
			}
		}

		/** @brief Back to the main iteration's time. Main thread, after the frame-job wait (nothing else runs). */
		void LeaveLaneTime()
		{
			*g_delta = g_pass.mainGame;
			*g_realDelta = g_pass.mainReal;
			*g_frameAnimTime = g_pass.mainGame;
		}

		/** @brief The sync point: a lane step's jobs, task pool and SKSE tasks ran. Plugins do their NPC work here. Main thread. */
		void SyncPoint(bool a_decoupled, float a_game, float a_real)
		{
			++g_steps;
			++g_npcGeneration;
			// The step's writers are done: free's structure jobs walk the scene here, and the simulation publication seals their records.
			Snapshot::CopyGroup::RunAtSyncPoint();
			Simulation::Publication::Seal(a_game, a_real);
			if (auto* messaging = SKSE::GetMessagingInterface()) {
				SimulationStepPublished message;
				message.decoupled = a_decoupled ? 1 : 0;
				message.step = g_steps;
				message.seconds = a_game;
				message.realSeconds = a_real;
				messaging->Dispatch(kSimulationStepPublished, &message, sizeof(message), nullptr);
				g_messages.fetch_add(1, std::memory_order_relaxed);
			}
		}

		/** @brief Main::Update's first unpaused call: the pass's mode and whether it steps the lane. */
		void BeginPass()
		{
			g_pass = {};
			g_pass.active = true;
			if (g_window.passes == 0 && g_window.mainOnly == 0)
				g_window.start = std::chrono::steady_clock::now();
			g_pass.main = RE::Main::GetSingleton();
			g_pass.begin = std::chrono::steady_clock::now();
			g_pass.cpuAtBegin = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Main);
			g_pass.waitAtBegin = FrameTiming::TotalWaitMs();
			g_pass.mainGame = *g_delta;
			g_pass.mainReal = *g_realDelta;
			g_mainSeconds.store(g_pass.mainGame, std::memory_order_relaxed);
			g_pass.decoupled = g_available && GetMode() == Mode::Decoupled;
			g_overlapPass = false;
			if (!g_pass.decoupled) {
				// The engine's own flip, every unpaused pass, where CS took it over.
				if (Tail::g_flipPatched)
					RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
				// Main::Update or CS flipped the buffer this pass.
				g_textureFlips.fetch_add(1, std::memory_order_release);
				// The mode changed while a tail ran: the lockstep pass runs every hook through, beside nothing.
				Tail::Join(Tail::JoinReason::Other);
				if (Tail::g_resetSkipped && Tail::g_stages) {
					Tail::StageReset::func(Tail::g_stages);
					Tail::g_resetSkipped = false;
				}
				g_chainDecoupled.store(false, std::memory_order_release);
				g_accGame = g_accReal = 0.0f;
				g_phase = 0.0f;
				g_pass.lane = true;
				g_pass.laneGame = g_pass.mainGame;
				g_pass.laneReal = g_pass.mainReal;
				return;
			}
			g_accGame += g_pass.mainGame;
			g_accReal += g_pass.mainReal;
			const float period = 1.0f / static_cast<float>(GetRate());
			// The pass's own delta is the best guess of its length: it steps when its end is nearer the grid point than the next pass's.
			g_phase += g_pass.mainReal;
			g_pass.lane = g_phase + 0.5f * g_pass.mainReal >= period || g_accReal >= kForceStepSeconds;
			if (g_pass.lane) {
				// After a long pass the grid does not catch up with a burst of steps: at most half a period stays owed.
				g_phase = std::clamp(g_phase - period, -0.5f * period, 0.5f * period);
			}
			g_mainOnly = !g_pass.lane;
			g_overlapPass = g_pass.lane && Tail::g_available;
			g_chainDecoupled.store(true, std::memory_order_release);
			// Main::Update flipped the texture transforms' buffer (SE +0x210 / AE +0x227); keep it unless a lane step wrote the other one.
			// Where CS took the flip over (async), it flips here once a lane step's controllers wrote the other buffer.
			if (Tail::g_flipPatched) {
				if (std::exchange(g_flipOwed, false)) {
					RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
					++g_textureStep;
					g_textureFlips.fetch_add(1, std::memory_order_release);
				}
			} else if (g_flipOwed) {
				g_flipOwed = false;
				++g_textureStep;
				g_textureFlips.fetch_add(1, std::memory_order_release);
			} else {
				RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
				g_flipsUndone.fetch_add(1, std::memory_order_relaxed);
			}
		}
	}

	namespace
	{
		/** @brief CS_SIM_LANE, a test override of the menu's mode: lockstep or decoupled. Any other value is fatal. */
		Mode ModeFromEnvironment(Mode a_fallback)
		{
			const auto value = Switches::Value("CS_SIM_LANE");
			if (value.empty())
				return a_fallback;
			if (value != "lockstep" && value != "decoupled")
				RenderGraph::Fatal("simulation lane", fmt::format("CS_SIM_LANE={} is not lockstep or decoupled", value));
			static std::once_flag logged;
			std::call_once(logged, [&] { logger::info("[Lane] CS_SIM_LANE={} overrides the menu's mode", value); });
			return value == "lockstep" ? Mode::Lockstep : Mode::Decoupled;
		}
	}

	Mode GetMode() noexcept
	{
		return static_cast<Mode>(g_mode.load(std::memory_order_relaxed));
	}

	void SetMode(Mode a_mode) noexcept
	{
		g_mode.store(static_cast<std::uint32_t>(ModeFromEnvironment(a_mode)), std::memory_order_relaxed);
	}

	std::uint32_t GetRate() noexcept
	{
		return g_rate.load(std::memory_order_relaxed);
	}

	void SetRate(std::uint32_t a_rate) noexcept
	{
		// CS_SIM_LANE_RATE, a test override of the menu's rate.
		if (const auto value = Switches::Value("CS_SIM_LANE_RATE"); !value.empty()) {
			a_rate = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
			static std::once_flag logged;
			std::call_once(logged, [&] { logger::info("[Lane] CS_SIM_LANE_RATE={} overrides the menu's rate", value); });
		}
		g_rate.store(std::clamp(a_rate, kRateMin, kRateMax), std::memory_order_relaxed);
	}

	bool Available() noexcept
	{
		return g_available;
	}

	float FrameSeconds() noexcept
	{
		if (g_available && GetMode() == Mode::Decoupled)
			return g_mainSeconds.load(std::memory_order_relaxed);
		return g_delta ? *g_delta : 0.0f;
	}

	void BeforePresent()
	{
		if (!g_pass.active || !g_pass.lane || RenderGraph::Engine::Native::Active() || !::FrameAnchors::IsMainThread())
			return;
		// SetJobTaskEvent (SE 68165 / AE 69514) on the main thread sets its own set's event: 1:9, as Main::DrawFrame does after the present.
		using SetJobTaskEvent = void (*)(std::uint32_t);
		static const auto setEvent = Fn<SetJobTaskEvent>(68165, 69514);
		setEvent(9);
		g_earlyStage9.fetch_add(1, std::memory_order_relaxed);
	}

	bool MainOnlyPass() noexcept
	{
		return g_mainOnly;
	}

	bool MainPollsInput() noexcept
	{
		return g_mainOnly || (g_pass.active && g_overlapPass);
	}

	bool TailOutstanding() noexcept
	{
		return Tail::g_outstanding.load(std::memory_order_acquire);
	}

	std::uint64_t TailJoins() noexcept
	{
		return Tail::g_joins.load(std::memory_order_acquire);
	}

	void JoinTail()
	{
		Tail::Join(Tail::JoinReason::Other);
	}

	void StepProperBegins() noexcept
	{
		int held = 1;
		if (!Tail::g_cellScope.compare_exchange_strong(held, 2, std::memory_order_acq_rel))
			return;
		// The step writes only Havok state: the Cell animations job's writer span lets the read window open while it runs.
		const auto s = Tail::g_gate.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if ((s & Tail::kOpen) && (s & Tail::kCountMask) == 0)
			Tail::g_gate.notify_all();
		Tail::g_stats.stepPauses.fetch_add(1, std::memory_order_relaxed);
	}

	void StepProperEnds() noexcept
	{
		int paused = 2;
		if (Tail::g_cellScope.compare_exchange_strong(paused, 1, std::memory_order_acq_rel))
			Tail::ResumeCellWriter();
	}

	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept
	{
		if (!Tail::g_stepAsync.load(std::memory_order_acquire) || Tail::OnMainThread())
			return false;
		Tail::g_afterRagdollsArg.store(a_arg, std::memory_order_relaxed);
		Tail::g_afterRagdolls.store(a_call, std::memory_order_release);
		return true;
	}

	void CaptureBegins()
	{
		if (g_beforeCapture)
			g_beforeCapture();
		Tail::CloseWindow();
	}

	void SetBeforeCapture(void (*a_callback)())
	{
		g_beforeCapture = a_callback;
	}

	void SetAfterWriter(void (*a_callback)())
	{
		Tail::g_afterWriter = a_callback;
	}

	bool InWriter() noexcept
	{
		return Tail::t_writerDepth != 0;
	}

	void NoteSceneWrite(bool a_npcRoot, std::uintptr_t a_caller) noexcept
	{
		if (!Tail::g_outstanding.load(std::memory_order_relaxed) || Tail::OnMainThread())
			return;
		if (a_npcRoot)
			Tail::g_npcRootWritesBeside.fetch_add(1, std::memory_order_relaxed);
		if (!Tail::g_reading.load(std::memory_order_acquire))
			return;
		(a_npcRoot ? Tail::g_npcRootWrites : Tail::g_nodeWrites).fetch_add(1, std::memory_order_relaxed);
		std::scoped_lock lock(Tail::g_writeCallersLock);
		++Tail::g_writeCallers[a_caller];
	}

	std::uint64_t TextureStep() noexcept
	{
		if (!g_available || GetMode() != Mode::Decoupled)
			return ++g_textureStep;
		return g_textureStep;
	}

	std::uint64_t TextureFlips() noexcept
	{
		return g_textureFlips.load(std::memory_order_acquire);
	}

	std::uint64_t NpcGeneration() noexcept
	{
		if (!g_available || GetMode() != Mode::Decoupled)
			return ++g_npcGeneration;
		return g_npcGeneration;
	}

	std::string StatsLine()
	{
		return fmt::format("[Lane] totals: {} passes, {} lane steps, {} main-only; {} lane call sites skipped, {} player parts skipped in the frame jobs, {} step messages sent, {} texture transform flips undone, {} presents released stage 9 early",
			g_totalPasses.load(), g_totalLane.load(), g_totalMainOnly.load(), g_skips.load(), g_chainSkips.load(), g_messages.load(), g_flipsUndone.load(), g_earlyStage9.load()) +
		       (g_probing ? fmt::format("; hits: {} on the player, {} on others, {} by the player, {} by projectiles", g_hitProbe.onPlayer.load(), g_hitProbe.onNpcs.load(),
										g_hitProbe.byPlayer.load(), g_hitProbe.byProjectile.load()) :
							"");
	}
}
