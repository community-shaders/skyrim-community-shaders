#pragma once

// Holds the world objects that Physical Sky's active storms replace out of every view, such as the game's flat ash plume over Red
// Mountain. A storm names them by a node or reference above them, or by an effect's source texture. The sky root's objects are not the
// scene's: the sky's own capture leaves those out (Features/Sky/SkyNative.cpp).

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Integrations::PhysicalSky::StormReplacement
{
	/** @brief Game thread, after PhysicalSky::skyReplacement was published: the next scene pass judges every object again. */
	void Changed();
	void Register(Api::InstallContext& a_context);
}
