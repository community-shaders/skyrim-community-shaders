// Precipitation: the rain and snow drawn by the render graph. The capture and each pass's constants are
// PrecipitationNative.cpp, the graph side PrecipitationDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"

#include <string>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			InstallSetup();
			RegisterNativeCapture();
			logger::info("[DCLF] precipitation: the rain and snow are drawn at the EngineDraws anchor after the forward epoch");
		}

		std::string Status()
		{
			return PrecipitationDraws::Status();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "precipitation", .install = &Install, .status = &Status };
	}
}
