#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"

#include <algorithm>

namespace DCLF::Features::ShadowMask
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			InstallHooks();
			logger::info("[DCLF] shadow mask: the shadow masks are drawn at the EngineDraws anchor (world and menu scenes)");
		}
	}

	const char* NameOf(View a_view)
	{
		return a_view == View::Menu ? "menu" : "world";
	}

	Api::Feature Feature()
	{
		return { .name = "shadow mask", .install = &Install, .preflight = &PreflightHooks };
	}
}
