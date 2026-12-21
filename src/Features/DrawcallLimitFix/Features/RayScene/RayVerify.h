#pragma once

// The ray scene's checks, all behind CS_DCLF_RAY_SCENE_VERIFY=1: a self-contained build and trace on the device ("smoke"), and a
// census of what the scene would put in the acceleration structures.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Extensions/Commits.h"

#include <string>

namespace DCLF::Features::RayScene
{
	/** @brief Install. The smoke check's resources, passes and commit hook. The schedule names the passes, so they are always registered. */
	void RegisterSmoke(Api::InstallContext& a_context);
	/** @brief Render thread. Asks for one smoke run, whose result is logged once the GPU is done with it. */
	void AskSmoke();
	/** @brief Render thread. Whether every smoke run asked for was logged. */
	bool SmokeAnswered();

	/** @brief Install. The census' commit hook. */
	void RegisterCensus(Api::InstallContext& a_context);
	/** @brief Render thread. Asks the next depth commit to log a census of its tables. */
	void AskCensus();
	bool CensusAnswered();
}
