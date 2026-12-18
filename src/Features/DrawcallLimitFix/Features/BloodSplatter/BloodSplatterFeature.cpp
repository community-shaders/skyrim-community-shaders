// Blood splatter: the screen blood drawn by the render graph.

#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>

namespace DCLF::Features::BloodSplatter
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			InstallHooks();
			logger::info("[DCLF] blood splatter: the screen blood is drawn at the EngineDraws anchor");
		}

		std::string Status()
		{
			return BloodSplatterDraws::Status();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "blood splatter", .install = &Install, .preflight = &PreflightHooks, .status = &Status };
	}
}
