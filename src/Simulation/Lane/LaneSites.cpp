// The simulation lane's hooks in Main::Update and the frame jobs, and their install.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"
#include "Simulation/Lane/Physics.h"

#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "Utils/FrameTiming.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>

namespace Simulation::Lane
{
	using namespace detail;

	namespace detail
	{

		/** @brief Main::Update's calls that only lane passes make. The last five exist on AE only. */
		enum class Call
		{
			StartFrameJobs,
			Trees,
			WaitForList1,
			Projectiles,
			Hazards,
			MagicCasters,
			ImageSpace,  // SE only. AE's block has ImageSpaceGate
			ScreenSplatter,
			Grid,
			PendingProjectiles,
			TempNodes,
			ProcessLists,
			LevelChecks,
			MoveQueue,
			PackageLocations,
			AnimPositions,
			SyncPositions,
			Count
		};
		/** @brief The ones that take the delta. */
		enum class DeltaCall
		{
			InterfaceEffects,
			TempEffects,
			Count
		};
		enum class PlayerPart
		{
			Animation,
			Movement,
			Update3D,
			Equips
		};

		/** @brief For the capture's timeline, in the enums' order. */
		constexpr std::array kCallNames{ "start the frame jobs", "tree manager", "wait for list 1 (job event 0x18)", "projectiles", "hazards", "magic casters", "ImageSpace block",
			"screen splatter", "grid update", "pending projectiles", "temp node roots", "process lists", "AE queue 1", "AE queue 2", "AE queue 3", "AE queue 4", "AE queue 5" };
		constexpr std::array kDeltaCallNames{ "interface effects", "temp effects" };
		static_assert(kCallNames.size() == static_cast<std::size_t>(Call::Count) && kDeltaCallNames.size() == static_cast<std::size_t>(DeltaCall::Count));

		/** @brief A call or jump site by its function's id and offset, for sites whose AE offset is the same on 1.6.1170 and 1.7.104. */
		std::uintptr_t At(REL::RelocationID a_function, std::ptrdiff_t a_se, std::ptrdiff_t a_ae)
		{
			return a_function.address() + (REL::Module::IsAE() ? a_ae : a_se);
		}

		/** @brief a_ae17 is AE 1.7.104's offset. */
		std::uintptr_t InMainUpdate(std::ptrdiff_t a_se, std::ptrdiff_t a_ae, std::ptrdiff_t a_ae17)
		{
			return REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(a_se, a_ae, a_ae17);
		}
	}

	namespace
	{
		void PollInput()
		{
			static const auto poll = Fn<void (*)(RE::BSInputDeviceManager*, float)>(REL::RelocationID(67315, 68617));
			if (auto* manager = RE::BSInputDeviceManager::GetSingleton())
				poll(manager, *g_realDelta);
		}

		/** @brief The first call of both a running and a paused pass after the engine chose between them. */
		struct UpdatePlayer
		{
			/** @brief The player's main iteration. It never runs beside the tail's Havok step. */
			static void RunPhase(RE::Main* a_main)
			{
				const Physics::WorldHold world;
				// First, so that the player, Camera Latency Fix's look and the free camera all move by it in this pass.
				if (MainPollsInput())
					PollInput();
				func(a_main);
				PlayerMovementAndAnimation();
				Physics::PlayerPhaseEnds();
			}
			static void thunk(RE::Main* a_main)
			{
				if (!g_pass.active) {
					// A paused pass runs Papyrus, the task queues and the garbage collector inline, which needs the engine to itself.
					Tail::JoinAndReset();
					func(a_main);
					return;
				}
				if (g_pass.lane)
					return;  // ClearLists ran it before the frame jobs
				RunPhase(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The first call of an unpaused pass. */
		struct ClearLists
		{
			static void thunk()
			{
				BeginPass();
				if (g_mainOnly)
					return;
				Tail::JoinAndReset();
				// Nothing runs beside the main thread until the frame jobs start. Running the idle callbacks here saves the tick a wait for this pass's tail.
				RenderGraph::Engine::MainTick::RunIdle();
				// With the main pass's delta, before any frame job reads it.
				UpdatePlayer::RunPhase(g_pass.main);
				EnterLaneTime();
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief UpdateTimeManager. An unpaused pass runs it after the frame-job wait, since the lane's jobs read the delta. */
		struct TimeManager
		{
			static void thunk(RE::Main* a_main)
			{
				if (!g_pass.active)
					func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <Call C>
		struct LaneCall
		{
			static std::uintptr_t thunk(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d)
			{
				if (g_mainOnly)
					return 0;
				return func(a, b, c, d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <DeltaCall C>
		struct LaneCallDelta
		{
			static void thunk(void* a_this, float a_delta)
			{
				// Until the capture, for HDT-SMP's bone writes.
				if constexpr (C == DeltaCall::TempEffects)
					Tail::OpenWindow(Tail::WindowSite::TempEffects);
				if (g_mainOnly)
					return;
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The menu test that gates AE's ImageSpace block. "Open" skips the block. */
		struct ImageSpaceGate
		{
			static bool thunk(void* a_ui, void* a_name) { return g_mainOnly || func(a_ui, a_name); }
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Skipped while the main thread runs the part. Job threads. */
		template <PlayerPart P>
		struct PlayerInChain
		{
			static std::uintptr_t thunk(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d)
			{
				if (g_chainDecoupled.load(std::memory_order_acquire))
					return 0;
				return func(a, b, c, d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The player 3D update's wait for stage 7, which the inline call must not wait for. */
		struct Player3DWait
		{
			static void thunk(std::uint32_t a_set, std::uint32_t a_event)
			{
				if (!t_inline3D)
					func(a_set, a_event);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Main::GetShaderTimerValue, the shader timers' callback. On a lane pass the wind and the shaders must still move by the main pass's deltas (timers
		// 1 and 3). It returns one of the two globals unchanged, so the comparison is exact.
		using ShaderTimerFn = float (*)(std::int32_t, bool);
		ShaderTimerFn g_shaderTimer = nullptr;
		float ShaderTimer(std::int32_t a_index, bool a_menu)
		{
			float value = g_shaderTimer(a_index, a_menu);
			if ((a_index == 1 || a_index == 3) && g_pass.active && g_pass.lane) {
				if (value == *g_delta)
					value = g_pass.mainGame;
				else if (value == *g_realDelta)
					value = g_pass.mainReal;
			}
			return value;
		}

		/** @brief The first callback after the frame-job wait. Main thread. */
		void AtFrameJobsJoined()
		{
			if (!g_pass.active)
				return;
			if (g_pass.lane)
				LeaveLaneTime();
			// A rider's 3D follows its mount's, which the tail's world pass updates.
			if (Tail::g_outstanding.load(std::memory_order_acquire)) {
				if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->IsOnMount())
					Tail::Join();
			}
			Player3D();
			// The engine's frame-time smoothing drops the longest of the last samples. Short main-only passes alternate with longer lane passes, so the
			// smoothed deltas would sum to less than the wall clock.
			auto* smoothing = reinterpret_cast<std::uint8_t*>(REL::RelocationID(508788, 380751).address());
			const auto userSmoothing = *smoothing;
			*smoothing = 0;
			TimeManager::func(g_pass.main);
			*smoothing = userSmoothing;
			g_totalPasses.fetch_add(1, std::memory_order_relaxed);
			FrameTiming::OnMainPass(g_pass.lane);
			if (g_pass.lane) {
				g_totalLane.fetch_add(1, std::memory_order_relaxed);
				// An overlapped step ends at its join.
				if (!g_overlapPass) {
					TexturesWritten();
					Simulation::detail::SyncPoint(g_pass.laneGame, g_pass.laneReal);
				}
			} else {
				g_totalMainOnly.fetch_add(1, std::memory_order_relaxed);
			}
			g_pass.active = false;
			g_mainOnly = false;
			if (!Tail::g_outstanding.load(std::memory_order_acquire))
				g_chainDecoupled.store(false, std::memory_order_release);
		}
	}

	namespace detail::FootIk
	{
		namespace
		{
			/** @brief Keeps the player's flag, whose animation ran on the main thread. Job thread. */
			struct Clear
			{
				static void thunk(void* a_db)
				{
					if (!g_chainDecoupled.load(std::memory_order_acquire)) {
						func(a_db);
						return;
					}
					auto* flag = PlayerFlag();
					const std::uint8_t kept = flag ? *flag : 0;
					func(a_db);
					if (flag)
						*flag = kept;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		}
	}

	void Install()
	{
		g_havokFrameDelta = reinterpret_cast<float*>(REL::RelocationID(512262, 389090).address());
		g_frameAnimTime = reinterpret_cast<float*>(REL::RelocationID(516940, 403447).address());
		g_complex = reinterpret_cast<std::uint32_t*>(REL::RelocationID(516932, 403438).address());

		struct Site
		{
			std::uintptr_t at;
			const char* name;
		};
		const bool ae = REL::Module::IsAE();
		const Site clear{ InMainUpdate(0x281, 0x29A, 0x29A), "the dynamic lists' clear" };
		const Site start{ InMainUpdate(0x286, 0x29F, 0x29F), "StartFrameJobs" };
		const Site player{ InMainUpdate(0x28E, 0x2A7, 0x2A7), "Main::UpdatePlayer" };
		const Site trees{ InMainUpdate(0x2BB, 0x2D6, 0x2E9), "BSTreeManager" };
		const Site w1{ InMainUpdate(0x2CC, 0x2E7, 0x2FA), "WaitForJobTask(0, 0x18)" };
		const Site projectiles{ InMainUpdate(0x2D8, 0x2F3, 0x306), "the projectile update" };
		const Site hazards{ InMainUpdate(0x2E4, 0x2FF, 0x312), "the hazards' update" };
		const Site casters{ InMainUpdate(0x2F0, 0x30B, 0x31E), "the magic casters' update" };
		const Site imageSpace{ InMainUpdate(0x31A, 0x325, 0x338), "the ImageSpace block" };
		const Site splatter{ InMainUpdate(0x3EF, 0x72D, 0x73F), "the screen splatter" };
		const Site interfaceEffects{ InMainUpdate(0x403, 0x741, 0x753), "the interface effects" };
		const Site grid{ InMainUpdate(0x47B, 0x825, 0x837), "the grid update" };
		const Site tempEffects{ InMainUpdate(0x53C, 0x8E6, 0x8F8), "the temp effects" };
		const Site finishProjectiles{ InMainUpdate(0x548, 0x8F2, 0x904), "the pending projectiles" };
		const Site tempNodes{ InMainUpdate(0x554, 0x8FE, 0x910), "the temp-node root update" };
		const Site timeManager{ InMainUpdate(0x5E3, 0xAA8, 0xABA), "UpdateTimeManager" };
		// One call on SE (35569), six on AE.
		const std::array<Site, 6> lists{ {
			{ InMainUpdate(0x446, 0x7B2, 0x7C4), "the process-list group" },
			{ ae ? InMainUpdate(0, 0x7BE, 0x7D0) : 0, "ProcessQueuedLevelChecks" },
			{ ae ? InMainUpdate(0, 0x7CA, 0x7DC) : 0, "the process lists' move queue" },
			{ ae ? InMainUpdate(0, 0x7D6, 0x7E8) : 0, "the package locations queue" },
			{ ae ? InMainUpdate(0, 0x7E2, 0x7F4) : 0, "the anim position queue" },
			{ ae ? InMainUpdate(0, 0x7EE, 0x800) : 0, "the sync position queue" },
		} };
		const Site playerAnim{ At(REL::RelocationID(38099, 39055), 0x1B, 0x1B), "the Player animation job's tail call" };
		const Site footIkClear{ At(REL::RelocationID(38099, 39055), 0xB, 0xB), "the Player animation job's foot IK clear" };
		const Site playerMove{ At(REL::RelocationID(40296, 41306), 0x185, 0x189), "the player's movement job queue" };
		const Site player3D{ At(REL::RelocationID(38133, 39089), 0x183, 0x19B), "Non render-safe AI's player 3D update" };
		const Site playerEquips{ At(REL::RelocationID(38133, 39089), 0x196, 0x1AE), "Non render-safe AI's player equips" };
		const Site player3DWait{ At(REL::RelocationID(39446, 40522), 0xA1, 0xA1), "the player 3D update's stage wait" };

		// A call may go to another plugin's hook, which the thunk calls through. The jump's thunk takes whatever target it holds.
		namespace Check = RenderGraph::Engine::CodeCheck;
		for (const auto& site : { clear, start, player, trees, w1, projectiles, hazards, casters, imageSpace, splatter, interfaceEffects, grid, tempEffects, finishProjectiles,
				 tempNodes, timeManager, footIkClear, playerMove, player3D, playerEquips, player3DWait, lists[0], lists[1], lists[2], lists[3], lists[4], lists[5] })
			if (site.at)
				Check::RequireChainedCall("simulation lane", site.name, site.at);
		Check::Require("simulation lane", playerAnim.name, Check::BranchProblem(playerAnim.at, 0xE9));
		// A plugin that loaded before CS and hooked a site CS skips is inside the thunk's call, so it is skipped too.
		for (const auto& site : { clear, start, trees, w1, projectiles, hazards, casters, imageSpace, splatter, interfaceEffects, grid, tempEffects, finishProjectiles, tempNodes,
				 lists[0], lists[1], lists[2], lists[3], lists[4], lists[5] })
			if (site.at)
				Check::NoteSkippedHook("simulation lane", site.name, site.at, "on main-only passes", "runs at the simulation rate rather than every pass");
		for (const auto& site : { playerAnim, playerMove, player3D, playerEquips })
			Check::NoteSkippedHook("simulation lane", site.name, site.at, "in the frame jobs, where the main thread calls the engine's function instead",
				"does not run");

		stl::write_thunk_call<ClearLists>(clear.at);
		stl::write_thunk_call<LaneCall<Call::StartFrameJobs>>(start.at);
		stl::write_thunk_call<UpdatePlayer>(player.at);
		stl::write_thunk_call<LaneCall<Call::Trees>>(trees.at);
		stl::write_thunk_call<LaneCall<Call::WaitForList1>>(w1.at);
		stl::write_thunk_call<LaneCall<Call::Projectiles>>(projectiles.at);
		stl::write_thunk_call<LaneCall<Call::Hazards>>(hazards.at);
		stl::write_thunk_call<LaneCall<Call::MagicCasters>>(casters.at);
		if (ae)
			stl::write_thunk_call<ImageSpaceGate>(imageSpace.at);
		else
			stl::write_thunk_call<LaneCall<Call::ImageSpace>>(imageSpace.at);
		stl::write_thunk_call<LaneCall<Call::ScreenSplatter>>(splatter.at);
		stl::write_thunk_call<LaneCallDelta<DeltaCall::InterfaceEffects>>(interfaceEffects.at);
		stl::write_thunk_call<LaneCall<Call::Grid>>(grid.at);
		stl::write_thunk_call<LaneCallDelta<DeltaCall::TempEffects>>(tempEffects.at);
		stl::write_thunk_call<LaneCall<Call::PendingProjectiles>>(finishProjectiles.at);
		stl::write_thunk_call<LaneCall<Call::TempNodes>>(tempNodes.at);
		stl::write_thunk_call<TimeManager>(timeManager.at);
		stl::write_thunk_call<LaneCall<Call::ProcessLists>>(lists[0].at);
		if (ae) {
			stl::write_thunk_call<LaneCall<Call::LevelChecks>>(lists[1].at);
			stl::write_thunk_call<LaneCall<Call::MoveQueue>>(lists[2].at);
			stl::write_thunk_call<LaneCall<Call::PackageLocations>>(lists[3].at);
			stl::write_thunk_call<LaneCall<Call::AnimPositions>>(lists[4].at);
			stl::write_thunk_call<LaneCall<Call::SyncPositions>>(lists[5].at);
		}
		stl::write_thunk_jmp<PlayerInChain<PlayerPart::Animation>>(playerAnim.at);
		stl::write_thunk_call<FootIk::Clear>(footIkClear.at);
		stl::write_thunk_call<PlayerInChain<PlayerPart::Movement>>(playerMove.at);
		stl::write_thunk_call<PlayerInChain<PlayerPart::Update3D>>(player3D.at);
		stl::write_thunk_call<PlayerInChain<PlayerPart::Equips>>(playerEquips.at);
		stl::write_thunk_call<Player3DWait>(player3DWait.at);
		// First, since the time manager must run before the per-pass sky and grass jobs read the delta.
		if (!RenderGraph::Engine::MainTick::AddFirst("the simulation lane's sync point", AtFrameJobsJoined))
			RenderGraph::Fatal("simulation lane", "the frame-job wait could not be hooked");
		g_installed = true;
		Tail::Install();
		logger::info("[Lane] installed at {} Hz: Main::Update split into the main iteration and the lane step, on a fixed grid", GetRate());
	}

	void OnDataLoaded()
	{
		if (!g_installed)
			return;
		auto* slot = reinterpret_cast<ShaderTimerFn*>(REL::RelocationID(527658, 414570).address());
		if (!*slot || *slot == &ShaderTimer) {
			logger::warn("[Lane] the shader timers' callback is not set; its deltas follow the lane step on lane passes");
			return;
		}
		g_shaderTimer = *slot;
		*slot = &ShaderTimer;
	}
}
