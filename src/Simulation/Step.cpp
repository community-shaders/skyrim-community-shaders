// Which simulation variant runs, and the state both share.

#include "Simulation/Step.h"

#include "Diagnostics/Capture/Helpers.h"
#include "RenderGraph/Fatal.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Simulation/Publication.h"
#include "Utils/Switches.h"

#include <atomic>
#include <vector>

namespace Simulation
{
	namespace
	{
		std::atomic<Variant> g_setting{ Variant::Lane };
		Variant g_running = Variant::Lane;  // set once, by Install
		std::atomic<float> g_frameSeconds{ 0.0f };
		std::atomic<std::uint64_t> g_textureFlips{ 1 };
		std::vector<SimulationInterface::StepCallback> g_stepCallbacks;  // main thread

		Variant Choose()
		{
			const auto value = Switches::Value("CS_SIM_LANE");
			if (value.empty())
				return Setting();
			if (value != "off" && value != "decoupled")
				RenderGraph::Fatal("simulation", fmt::format("CS_SIM_LANE={} is not off or decoupled", value));
			logger::info("[Simulation] CS_SIM_LANE={} overrides the setting", value);
			return value == "off" ? Variant::EngineUpdate : Variant::Lane;
		}
	}

	namespace detail
	{
		float* g_delta = nullptr;
		float* g_realDelta = nullptr;

		void SetFrameSeconds(float a_game) noexcept { g_frameSeconds.store(a_game, std::memory_order_relaxed); }

		void NoteTextureFlip() noexcept { g_textureFlips.fetch_add(1, std::memory_order_release); }

		void SyncPoint(float a_game, float a_real)
		{
			Publication::Seal(a_game, a_real);
			const SimulationStep step{ .step = Publication::SealedStep(), .seconds = a_game, .realSeconds = a_real };
			for (const auto callback : g_stepCallbacks)
				callback(&step);
		}
	}

	Variant Setting() noexcept { return g_setting.load(std::memory_order_relaxed); }

	void SetSetting(Variant a_variant) noexcept { g_setting.store(a_variant, std::memory_order_relaxed); }

	Variant Running() noexcept { return g_running; }

	void Install()
	{
		detail::g_delta = reinterpret_cast<float*>(REL::RelocationID(523660, 410199).address());
		detail::g_realDelta = reinterpret_cast<float*>(REL::RelocationID(523661, 410200).address());
		g_running = Choose();
		const bool lane = g_running == Variant::Lane;
		Diagnostics::Capture::RegisterSnapshot("simulation.json", Diagnostics::Capture::Thread::Game, Diagnostics::Capture::Moment::StartAndEnd,
			[](std::string_view) {
				if (g_running == Variant::Lane)
					return Lane::DescribeState();
				return json{ { "variant", "engine update" }, { "stepping", detail::UpdateStepping() }, { "seconds", FrameSeconds() }, { "steps", Publication::SealedStep() } }.dump(1);
			});
		// The menu can't be reached from a stop at load, so the message names the setting in the file.
		const RenderGraph::FatalHint hint(fmt::format("To play {} the simulation lane, set \"Mode\" of \"Simulation Lane\" to \"{}\" under \"Advanced\" in Community Shaders' settings file.",
			lane ? "without" : "with", lane ? "Off" : "Decoupled"));
		if (!lane) {
			detail::InstallUpdateStep();
			return;
		}
		// The Havok split first: the lane reads whether it is installed.
		Physics::Install();
		Lane::Install();
	}

	void OnDataLoaded()
	{
		SimulationInterface message;
		message.decoupled = g_running == Variant::Lane ? 1 : 0;
		message.addStepCallback = [](SimulationInterface::StepCallback a_callback) {
			if (a_callback)
				g_stepCallbacks.push_back(a_callback);
		};
		if (auto* messaging = SKSE::GetMessagingInterface())
			messaging->Dispatch(kSimulationInterface, &message, sizeof(message), nullptr);
	}

	float FrameSeconds() noexcept
	{
		if (g_running == Variant::Lane)
			return g_frameSeconds.load(std::memory_order_relaxed);
		return detail::g_delta ? *detail::g_delta : 0.0f;
	}

	bool InUnpausedPass() noexcept { return g_running == Variant::Lane ? Lane::InPass() : detail::UpdateStepping(); }

	std::uint64_t TextureFlips() noexcept { return g_textureFlips.load(std::memory_order_acquire); }

	Snapshot::LaneStep NpcGeneration() noexcept { return { Publication::SealedStep() + 1 }; }
}
