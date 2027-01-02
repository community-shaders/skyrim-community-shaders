#include "Features/CameraLatencyFix/UpdateChain.h"

#include "EnginePorts/CodeCheck.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Simulation/Lane/Lane.h"

#include <atomic>

namespace CameraLatency::UpdateChain
{
	namespace
	{
		// The early poll ran and the job has not run since. Main thread sets it; the job (serving thread) clears it in the same update, since
		// Main::Update joins the frame jobs before the next one.
		std::atomic<bool> g_polledEarly{ false };

		void PollInputDevices(RE::BSInputDeviceManager* a_manager, float a_delta)
		{
			static REL::Relocation<void(RE::BSInputDeviceManager*, float)> poll{ REL::RelocationID(67315, 68617) };
			poll(a_manager, a_delta);
		}

		/** @brief Main::Update starts the frame jobs only when the game is neither paused nor frozen. */
		bool FrameJobsRun()
		{
			const auto* ui = RE::UI::GetSingleton();
			auto* main = RE::Main::GetSingleton();
			return ui && main && ui->numPausesGame == 0 && !main->GetRuntimeData().freezeTime;
		}

		/** @brief The tail jump to PollInputDevices that ends the serving thread's "Poll controls" job. */
		std::uintptr_t PollJumpSite()
		{
			return REL::RelocationID(35575, 36578).address() + 0x23;
		}

		// Replaces the job's tail jump.
		struct PollControlsJob
		{
			static void thunk(RE::BSInputDeviceManager* a_manager, float a_delta)
			{
				if (!g_polledEarly.exchange(false, std::memory_order_acq_rel))
					PollInputDevices(a_manager, a_delta);
			}
		};

		// PlayerCharacter::Update (VTABLE_PlayerCharacter[0] slot 0xAD), called from Main::UpdatePlayer while the game is not paused.
		struct PlayerUpdate
		{
			static void thunk(RE::PlayerCharacter* a_player, float a_delta)
			{
				// The job's frame delta (SE 523661, AE 410200), as the job passes it.
				static REL::Relocation<float*> pollDelta{ REL::RelocationID(523661, 410200) };
				// One early poll an update, and only when its frame jobs run, or they would poll again. The simulation lane polls for a pass without a
				// Poll controls job. Late look needs the poll here: the job's would set a look vector after Apply.
				auto* manager = RE::BSInputDeviceManager::GetSingleton();
				if (manager && !Simulation::Lane::MainPollsInput() && FrameJobsRun() && !g_polledEarly.load(std::memory_order_acquire)) {
					g_polledEarly.store(true, std::memory_order_release);
					PollInputDevices(manager, *pollDelta);
				}
				LateLook::Apply();
				func(a_player, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool SiteIsEngines()
	{
		return RenderGraph::Engine::CodeCheck::IsEngineBranch("CameraLatencyFix", "the Poll controls job's tail jump", PollJumpSite(), 0xE9);
	}

	void Install()
	{
		SKSE::GetTrampoline().write_branch<5>(PollJumpSite(), PollControlsJob::thunk);
		stl::write_vfunc<0xAD, PlayerUpdate>(RE::VTABLE_PlayerCharacter[0]);
		logger::info("[CameraLatencyFix] early poll: hooked PlayerCharacter::Update and the Poll controls job");
	}

	std::vector<LookHooks::OwnHook> OwnHooks()
	{
		std::vector<LookHooks::OwnHook> hooks;
		const auto poll = REL::Relocation<std::uintptr_t>{ REL::RelocationID(67315, 68617) }.address();
		hooks.push_back({ "Poll controls job's tail jump to PollInputDevices", PollJumpSite(), false, poll });
		const auto vtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_PlayerCharacter[0] }.address();
		hooks.push_back({ "PlayerCharacter::Update (vtable slot 0xAD)", vtable + 0xAD * sizeof(std::uintptr_t), true, PlayerUpdate::func.address() });
		return hooks;
	}
}
