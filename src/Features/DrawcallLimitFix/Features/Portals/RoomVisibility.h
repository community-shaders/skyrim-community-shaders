#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::RoomVisibility
{
	/**
	 * @brief Main::IsRoomVisible (AE 36618) answered from DCLF's portal walk (PortalViews::RoomVisible). Its three callers run on job threads.
	 * From the first walk on, the engine's function is skipped.
	 */
	void Install();
	bool Installed();
	/** @brief Before any hook is written. DCLF answers in the engine's place, so each call must be the engine's own. */
	void Preflight();
}
