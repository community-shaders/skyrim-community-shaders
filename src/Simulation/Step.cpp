// The simulation step: which variant runs, and the state both share. See Step.h.

#include "Simulation/Step.h"

#include "Diagnostics/Capture/Helpers.h"
#include "RenderGraph/Fatal.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Simulation/Publication.h"
#include "Utils/Switches.h"

#include <atomic>

namespace Simulation
{
	namespace
	{
		std::atomic<Variant> g_setting{ Variant::Lane };
		Variant g_running = Variant::Lane;  // set once, by Install
		std::atomic<float> g_frameSeconds{ 0.0f };
		std::atomic<std::uint64_t> g_textureFlips{ 1 };
		std::uint64_t g_steps = 0;  // main thread

		/** @brief The variant to run: CS_SIM_LANE (off or decoupled), a test override, or the setting. */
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

		void SetFrameSeconds(float a_game) noexcept
		{
			g_frameSeconds.store(a_game, std::memory_order_relaxed);
		}

		void NoteTextureFlip() noexcept
		{
			g_textureFlips.fetch_add(1, std::memory_order_release);
		}

		void SyncPoint(float a_game, float a_real)
		{
			++g_steps;
			// The step's writers are done: the publication seals their records.
			Publication::Seal(a_game, a_real);
			if (auto* messaging = SKSE::GetMessagingInterface()) {
				SimulationStepPublished message;
				message.decoupled = g_running == Variant::Lane ? 1 : 0;
				message.step = g_steps;
				message.seconds = a_game;
				message.realSeconds = a_real;
				messaging->Dispatch(kSimulationStepPublished, &message, sizeof(message), nullptr);
			}
		}
	}

	Variant Setting() noexcept
	{
		return g_setting.load(std::memory_order_relaxed);
	}

	void SetSetting(Variant a_variant) noexcept
	{
		g_setting.store(a_variant, std::memory_order_relaxed);
	}

	Variant Running() noexcept
	{
		return g_running;
	}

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
				return json{ { "variant", "engine update" }, { "stepping", detail::UpdateStepping() }, { "seconds", FrameSeconds() }, { "steps", NpcGeneration().value } }.dump(1);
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

	float FrameSeconds() noexcept
	{
		if (g_running == Variant::Lane)
			return g_frameSeconds.load(std::memory_order_relaxed);
		return detail::g_delta ? *detail::g_delta : 0.0f;
	}

	bool InUnpausedPass() noexcept
	{
		return g_running == Variant::Lane ? Lane::InPass() : detail::UpdateStepping();
	}

	std::uint64_t TextureFlips() noexcept
	{
		return g_textureFlips.load(std::memory_order_acquire);
	}

	Snapshot::LaneStep NpcGeneration() noexcept
	{
		return { g_steps + 1 };
	}
}
