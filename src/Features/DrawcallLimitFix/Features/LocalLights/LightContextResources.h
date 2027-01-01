#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::LocalLights
{
	/** @brief The portal-strict lights' gates: their publication at each commit, and the cull bindings and CPU culls that read it. */
	void RegisterStrictGates(Api::InstallContext& a_context);
}
