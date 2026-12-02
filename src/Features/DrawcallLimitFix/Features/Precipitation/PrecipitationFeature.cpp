// Precipitation: the engine's rain and snow drawn by the render graph in graph mode.
// The engine side is PrecipitationCapture.cpp and the graph side PrecipitationDraws.cpp.

#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "RenderGraph/Engine/Native/Native.h"

#include "RenderGraph/Switches.h"

#include <string>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			const auto observe = a_context.RegisterSwitch({ .name = "CS_DCLF_EFFECT_PARTICLES_OBSERVE", .kind = Api::SwitchKind::Diagnostic,
				.description = "1: in guest, compares the effect particles' constants native computes with the engine's, and logs each draw's engine state once" });
			if (!Enabled())
				return;
			InstallHooks(SwitchValue(observe) == "1");
			logger::info("[DCLF] precipitation: on (graph mode): the rain and snow are drawn at the EngineDraws anchor, each draw at its place");
		}

		std::string Status()
		{
			return PrecipitationDraws::Status();
		}
	}

	bool Enabled()
	{
		static const bool enabled = ::RenderGraph::Engine::GraphMode();
		return enabled;
	}

	Api::Feature Feature()
	{
		return { .name = "precipitation", .install = &Install, .preflight = &PreflightHooks, .status = &Status };
	}
}
