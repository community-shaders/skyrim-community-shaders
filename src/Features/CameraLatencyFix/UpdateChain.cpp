#include "Features/CameraLatencyFix/UpdateChain.h"

#include "Features/CameraLatencyFix.h"
#include "Globals.h"
#include "Simulation/Lane.h"

#include <atomic>

namespace CameraLatency::UpdateChain
{
	namespace
	{
		struct State
		{
			// The early poll ran in this update and the job has not run since. Set on the main thread, cleared by the job (serving
			// thread) in the same update: Main::Update joins the frame jobs before the next one.
			std::atomic<bool> polledEarly{ false };
			// Main thread.
			InputTap::TapCounts throughThis{}, throughPrevious{};
			// Through the poll of the last update that was not a simulation lane main-only pass, and whether this one is.
			InputTap::TapCounts throughLanePass{};
			bool mainOnly = false;
			std::uint64_t playerUpdates = 0, seenUpdates = 0;
			bool ranBefore = false;
			// The movement agent's gain (job threads write, the capture reads).
			std::atomic<float> rotationScale{ 0.0f };
			std::atomic<std::uint64_t> earlyPolls{ 0 }, jobSkips{ 0 }, jobPolls{ 0 };
		};

		State& Get()
		{
			static State state;
			return state;
		}

		std::atomic<bool> g_installed{ false };

		using PollInputDevices_t = void(RE::BSInputDeviceManager*, float);

		void PollInputDevices(RE::BSInputDeviceManager* a_manager, float a_delta)
		{
			static REL::Relocation<PollInputDevices_t> poll{ REL::RelocationID(67315, 68617) };
			poll(a_manager, a_delta);
		}

		/** @brief Whether this update runs the frame jobs: Main::Update starts them only when the game is neither paused nor frozen. */
		bool FrameJobsRun()
		{
			const auto* ui = RE::UI::GetSingleton();
			auto* main = RE::Main::GetSingleton();
			return ui && main && ui->numPausesGame == 0 && !main->GetRuntimeData().freezeTime;
		}

		// The serving thread's "Poll controls" job body (SE 35575, AE 36578) ends in a tail jump to PollInputDevices at +0x23.
		struct PollControlsJob
		{
			static void thunk(RE::BSInputDeviceManager* a_manager, float a_delta)
			{
				auto& state = Get();
				if (state.polledEarly.exchange(false, std::memory_order_acq_rel)) {
					state.jobSkips.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				state.jobPolls.fetch_add(1, std::memory_order_relaxed);
				PollInputDevices(a_manager, a_delta);
			}
		};

		// PlayerCharacter::Update (VTABLE_PlayerCharacter[0] slot 0xAD), called from Main::UpdatePlayer while the game is not paused.
		struct PlayerUpdate
		{
			static void thunk(RE::PlayerCharacter* a_player, float a_delta)
			{
				auto& state = Get();
				const bool tap = InputTap::Installed();
				state.throughPrevious = state.throughThis;
				if (!state.mainOnly)
					state.throughLanePass = state.throughThis;
				state.mainOnly = Simulation::Lane::MainOnlyPass();
				if (tap)
					state.throughThis = InputTap::Consumed();
				// The simulation lane's main-only pass runs no Poll controls job: the input is polled here, whatever the setting, and the
				// job's skip is left alone.
				static REL::Relocation<float*> pollDelta{ REL::RelocationID(523661, 410200) };
				if (Simulation::Lane::MainPollsInput()) {
					if (auto* manager = RE::BSInputDeviceManager::GetSingleton()) {
						PollInputDevices(manager, *pollDelta);
						state.earlyPolls.fetch_add(1, std::memory_order_relaxed);
						if (tap)
							state.throughThis = InputTap::Consumed();
					}
				}
				// One early poll an update, and only in an update whose frame jobs run (they would poll again otherwise).
				else if (globals::features::cameraLatencyFix.settings.EarlyPoll.Adopted() && FrameJobsRun() && !state.polledEarly.load(std::memory_order_acquire)) {
					// The job's frame delta (SE 523661, AE 410200), as the job passes it.
					if (auto* manager = RE::BSInputDeviceManager::GetSingleton()) {
						state.polledEarly.store(true, std::memory_order_release);
						PollInputDevices(manager, *pollDelta);
						state.earlyPolls.fetch_add(1, std::memory_order_relaxed);
						if (tap)
							state.throughThis = InputTap::Consumed();
					}
				}
				++state.playerUpdates;
				func(a_player, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// MovementHandlerAgentPlayerControls (VTABLE [1] slot 2): turns the look vector's x into the heading speed at a_data[1] + 0x18.
		struct MovementAgent
		{
			static void thunk(void* a_agent, std::uintptr_t* a_data)
			{
				const auto* controls = RE::PlayerControls::GetSingleton();
				const float look = controls ? controls->data.lookInputVec.x : 0.0f;
				func(a_agent, a_data);
				const float speed = *reinterpret_cast<const float*>(a_data[1] + 0x18);
				if (std::abs(look) > 1e-4f && speed != 0.0f)
					Get().rotationScale.store(speed / look, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install(bool a_native)
	{
		const auto jump = REL::RelocationID(35575, 36578).address() + 0x23;
		if (*reinterpret_cast<const std::uint8_t*>(jump) != 0xE9)
			SKSE::stl::report_and_fail("Camera Latency Fix: the Poll controls job has no tail jump to the input poll (another mod patched it)");
		SKSE::GetTrampoline().write_branch<5>(jump, PollControlsJob::thunk);
		stl::write_vfunc<0xAD, PlayerUpdate>(RE::VTABLE_PlayerCharacter[0]);
		if (a_native)
			stl::write_vfunc<0x2, MovementAgent>(RE::VTABLE_MovementHandlerAgentPlayerControls[1]);
		g_installed.store(true, std::memory_order_release);
		logger::info("[CameraLatencyFix] early poll: hooked PlayerCharacter::Update and the Poll controls job{}", a_native ? "; the movement agent for late look" : "");
	}

	bool Installed()
	{
		return g_installed.load(std::memory_order_acquire);
	}

	LookLatch Take()
	{
		auto& state = Get();
		const bool ran = state.playerUpdates != state.seenUpdates;
		state.seenUpdates = state.playerUpdates;
		LookLatch latch;
		latch.heading = state.throughPrevious;
		latch.headingThird = state.throughLanePass;
		latch.free = state.throughThis;
		latch.rotationScale = state.rotationScale.load(std::memory_order_relaxed);
		latch.valid = ran && state.ranBefore;
		state.ranBefore = ran;
		return latch;
	}

	ChainStats GetStats()
	{
		const auto& state = Get();
		return { state.earlyPolls.load(std::memory_order_relaxed), state.jobSkips.load(std::memory_order_relaxed), state.jobPolls.load(std::memory_order_relaxed) };
	}
}
