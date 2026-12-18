// Shadow mask: the shadow masks drawn by the render graph.
// The points are in ShadowMaskPoints.cpp, the draws are computed in ShadowMaskNative.cpp, the graph side is ShadowMaskDraws.cpp.

#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>
#include <string>

namespace DCLF::Features::ShadowMask
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			InstallHooks();
			logger::info("[DCLF] shadow mask: the shadow masks are drawn at the EngineDraws anchor (world and menu scenes)");
		}

		std::string Status()
		{
			return ShadowMaskDraws::Status();
		}
	}

	const char* NameOf(View a_view)
	{
		return a_view == View::Menu ? "menu" : "world";
	}

	Api::Feature Feature()
	{
		return { .name = "shadow mask", .install = &Install, .preflight = &PreflightHooks, .status = &Status };
	}
}
