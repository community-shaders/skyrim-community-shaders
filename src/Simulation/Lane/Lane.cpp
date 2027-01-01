// The simulation lane's state, the pass rule, the lane step's time and the public API.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"
#include "Simulation/Lane/Physics.h"

#include <algorithm>
#include <atomic>
#include <string>

namespace Simulation::Lane
{
	using namespace detail;

	namespace
	{
		std::atomic<std::uint32_t> g_rate{ kRateDefault };
		// BSTimer::Update clamps one update to 1/6 s.
		constexpr float kMaxStepSeconds = 1.0f / 6.0f;
		float g_accGame = 0.0f, g_accReal = 0.0f;
		// Real time against a fixed grid of lane periods. A pass steps the lane when its end is the nearest to the next grid point.
		float g_phase = 0.0f;

		float Period() { return 1.0f / static_cast<float>(GetRate()); }

		/** @brief Whether a pass of a_real seconds steps the lane. Its own delta is the best guess of the next one's length. */
		bool StepsLane(float a_real) { return g_phase + 1.5f * a_real >= Period(); }
	}

	namespace detail
	{
		bool g_installed = false;
		Pass g_pass;
		// The frame jobs skip the player's parts, which ran on the main thread.
		std::atomic<bool> g_chainDecoupled{ false };
		// The pass skips the lane's call sites. Main thread.
		bool g_mainOnly = false;
		// A lane pass whose tail runs beside the main passes that follow. Main thread.
		bool g_overlapPass = false;
		// The inline player 3D update runs, which must not wait for stage 7.
		thread_local bool t_inline3D = false;
		std::atomic<std::uint64_t> g_totalPasses{ 0 }, g_totalLane{ 0 }, g_totalMainOnly{ 0 };

		float* g_frameAnimTime = nullptr;    // Main::QFrameAnimTime (SE 516940 / AE 403447)
		std::uint32_t* g_complex = nullptr;  // gSceneComplexCounter (SE 516932 / AE 403438)
		float* g_havokFrameDelta = nullptr;  // the first global bhkWorld::SetFrameDelta stores

		// The foot IK raycast DB (BGSFootIkRaycastInterfaceDB) keeps a flag per actor, set by the ground raycasts in its animation update. While it is set,
		// the movement (SE 42528, AE 43691) and the 3D update's root motion (SE 42527, AE 43690) do not follow the controller's height. The Player
		// animation job (SE 38099, AE 39055) clears every flag right before the player's animation. With the lane the player animates on the main thread,
		// so its flag is cleared there, and the job's clear leaves it alone (FootIk::Clear).
		namespace FootIk
		{
			std::atomic<std::uint32_t> g_playerHandle{ 0 };

			/** @brief Null when the player has no entry. An entry is 0x38 bytes: the handle at +0x08, a free mark at +0x2E, the flag at +0x30. */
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

		/** @brief As the movement and Player animation jobs run them. */
		void PlayerMovementAndAnimation()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists)
				return;
			// As the movement queue (SE 40296, AE 41306) does for the player's entry when ProcessLists +0x1E5 (run movement) is set.
			const bool runMovement = *reinterpret_cast<const bool*>(reinterpret_cast<std::uintptr_t>(lists) + 0x1E5);
			if (player->GetActorRuntimeData().currentProcess && runMovement) {
				static const auto multiplier = Fn<float (*)(void*)>(REL::RelocationID(43104, 44301));
				static const auto move = Fn<void (*)(RE::Actor*, float)>(REL::RelocationID(36359, 37350));
				void* vats = RE::VATS::GetSingleton();
				move(player, *g_delta * (vats ? multiplier(vats) : 1.0f));
			}
			// The Player animation job: the player's part of the foot IK clear, then its tail call, which updates the graph and the pose.
			FootIk::g_playerHandle.store(player->GetHandle().native_handle(), std::memory_order_relaxed);
			if (auto* flag = FootIk::PlayerFlag())
				*flag = 0;
			static const auto animate = Fn<void (*)(RE::ProcessLists*)>(REL::RelocationID(40358, 41371));
			animate(lists);
		}

		/** @brief The player's part of Non render-safe AI. */
		void Player3D()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists || !player->Get3D())
				return;
			static const auto counter = Fn<void (*)(RE::ProcessLists*, bool)>(REL::RelocationID(40365, 41379));
			static const auto update3D = Fn<void (*)(RE::PlayerCharacter*)>(REL::RelocationID(39446, 40522));
			static const auto equips = Fn<void (*)(RE::AIProcess*, RE::Actor*)>(REL::RelocationID(38789, 39814));
			// The world-pass counter, which the job raises around its actors and the player. The mount's pass needs it.
			counter(lists, true);
			t_inline3D = true;
			update3D(player);
			if (auto* process = player->GetActorRuntimeData().currentProcess)
				equips(process, player);
			t_inline3D = false;
			counter(lists, false);
		}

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
			// As UpdateTimeManager tells the Havok world.
			static const auto setFrameDelta = Fn<void (*)(float, bool, bool)>(REL::RelocationID(76017, 77850));
			const auto* vats = RE::VATS::GetSingleton();
			const bool vatsMode = vats && *reinterpret_cast<const std::int32_t*>(reinterpret_cast<std::uintptr_t>(vats) + 0x20) == 4;
			setFrameDelta(game, *g_complex != 0, vatsMode);
			Physics::KeepLaneStepTime();
			Tail::g_laneGame = game;
			Tail::g_laneReal = real;
			// For the tail's reads, since main-only passes write their own deltas while it runs.
			if (g_overlapPass) {
				auto& copies = Tail::g_cave.copies;
				copies[Tail::kDeltaCopy] = copies[Tail::kAnimCopy] = game;
				copies[Tail::kHavokCopy] = *g_havokFrameDelta;
				copies[Tail::kStepCopy] = g_havokFrameDelta[-1];
				copies[Tail::kStepSizeCopy] = g_havokFrameDelta[1];
				Tail::g_cave.laneOn = 1;
				auto* player = RE::PlayerCharacter::GetSingleton();
				Tail::g_playerHandle = player ? player->GetHandle().native_handle() : 0;
				Tail::g_step.store(true, std::memory_order_release);
			}
		}

		/** @brief After the frame-job wait, when nothing else runs. */
		void LeaveLaneTime()
		{
			*g_delta = g_pass.mainGame;
			*g_realDelta = g_pass.mainReal;
			*g_frameAnimTime = g_pass.mainGame;
		}

		/** @brief Decides whether the pass steps the lane. */
		void BeginPass()
		{
			g_pass = {};
			g_pass.active = true;
			g_pass.main = RE::Main::GetSingleton();
			g_pass.mainGame = *g_delta;
			g_pass.mainReal = *g_realDelta;
			Simulation::detail::SetFrameSeconds(g_pass.mainGame);
			g_accGame += g_pass.mainGame;
			g_accReal += g_pass.mainReal;
			const float period = Period();
			g_pass.lane = StepsLane(g_pass.mainReal);
			g_phase += g_pass.mainReal;
			if (g_pass.lane) {
				// After a long pass the grid does not catch up with a burst of steps.
				g_phase = std::clamp(g_phase - period, -0.5f * period, 0.5f * period);
			}
			g_mainOnly = !g_pass.lane;
			g_overlapPass = g_pass.lane && Physics::TailStepAllowed();
			g_chainDecoupled.store(true, std::memory_order_release);
		}

		void TexturesWritten()
		{
			RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
			Simulation::detail::NoteTextureFlip();
		}
	}

	std::uint32_t GetRate() noexcept { return g_rate.load(std::memory_order_relaxed); }

	void SetRate(std::uint32_t a_rate) noexcept { g_rate.store(std::clamp(a_rate, kRateMin, kRateMax), std::memory_order_relaxed); }

	bool NextPassStepsLane() noexcept { return StepsLane(*g_realDelta); }

	bool MainOnlyPass() noexcept { return g_mainOnly; }

	bool InPass() noexcept { return g_pass.active; }

	bool MainPollsInput() noexcept { return g_mainOnly || (g_pass.active && g_overlapPass); }

	bool TailOutstanding() noexcept { return Tail::g_outstanding.load(std::memory_order_acquire); }

	bool StepUnsealed() noexcept { return Tail::g_step.load(std::memory_order_acquire); }

	std::uint64_t TailJoins() noexcept { return Tail::g_joins.load(std::memory_order_acquire); }

	void JoinTail() { Tail::Join(); }

	void StepProperBegins() noexcept
	{
		// The step writes only Havok state, so the read window may open while it runs.
		if (Tail::t_holdsGate)
			Tail::g_gate.unlock_shared();
	}

	void StepProperEnds() noexcept
	{
		if (Tail::t_holdsGate)
			Tail::g_gate.lock_shared();
	}

	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept
	{
		if (!Tail::g_step.load(std::memory_order_acquire) || Tail::OnMainThread())
			return false;
		Tail::g_afterRagdollsArg.store(a_arg, std::memory_order_relaxed);
		Tail::g_afterRagdolls.store(a_call, std::memory_order_release);
		return true;
	}

	void CaptureBegins() { Tail::CloseWindow(); }

	void SetAfterWriter(void (*a_callback)()) { Tail::g_afterWriter = a_callback; }

	bool InWriter() noexcept { return Tail::t_writerDepth != 0; }

	std::string DescribeState()
	{
		json j;
		j["variant"] = "lane";
		j["rate"] = GetRate();
		j["pass"] = { { "unpaused", g_pass.active }, { "lane", g_pass.lane }, { "mainSeconds", g_pass.mainGame }, { "laneSeconds", g_pass.laneGame } };
		j["passes"] = { { "all", g_totalPasses.load() }, { "lane", g_totalLane.load() }, { "mainOnly", g_totalMainOnly.load() } };
		auto& tail = j["tail"];
		tail["allowed"] = Physics::TailStepAllowed();
		tail["running"] = TailOutstanding();
		tail["steps"] = Tail::g_stats.steps.load();
		tail["joins"] = Tail::g_stats.joins.load();
		tail["joinsWaited"] = Tail::g_stats.joinsWaited.load();
		tail["joinWaitMs"] = Tail::g_stats.joinWaitNs.load() / 1e6;
		tail["longestMs"] = Tail::g_stats.longestNs.load() / 1e6;
		tail["readWindows"] = Tail::g_stats.windows.load();
		tail["readWindowsWaited"] = Tail::g_stats.windowsWaited.load();
		return j.dump(1);
	}

	std::string StatsLine()
	{
		const auto& s = Tail::g_stats;
		const auto joins = s.joins.load();
		return fmt::format(
			"[Lane] {} passes, {} lane steps, {} main-only; {} overlapped steps, the longest tail {:.3f} ms; {} joins ({} waited), join wait {:.3f} ms mean; read windows {} ({} waited)",
			g_totalPasses.load(), g_totalLane.load(), g_totalMainOnly.load(), s.steps.load(), s.longestNs.load() / 1e6, joins, s.joinsWaited.load(),
			joins ? s.joinWaitNs.load() / 1e6 / joins : 0.0, s.windows.load(), s.windowsWaited.load());
	}
}
