#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::TreeWind::TreeList
{
	/**
	 * @brief Detours the tree manager's list loop (AE 27094, from AE 27093 on the main thread), around which TreeAnimation sets the owned trees'
	 * cull results.
	 */
	void Install();
	/** @brief Before any hook is written. It must be a CALL, as the thunk chains. */
	void Preflight();
}
