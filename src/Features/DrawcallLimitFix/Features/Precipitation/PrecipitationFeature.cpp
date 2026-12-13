// Precipitation: the rain and snow drawn by the render graph in graph mode. The capture and each pass's constants are
// PrecipitationNative.cpp, the graph side PrecipitationDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "RenderGraph/Engine/Native/Native.h"

#include <string>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			if (!Enabled())
				return;
			InstallSetup();
			RegisterNativeCapture();
			logger::info("[DCLF] precipitation: on (graph mode): the rain and snow are drawn at the EngineDraws anchor after the forward epoch");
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
		return { .name = "precipitation", .install = &Install, .status = &Status };
	}
}
