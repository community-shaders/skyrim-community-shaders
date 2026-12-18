#pragma once

// Fades' diagnostics: the report lines.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Fades
{
	void RegisterReport(Api::InstallContext& a_context);
}
