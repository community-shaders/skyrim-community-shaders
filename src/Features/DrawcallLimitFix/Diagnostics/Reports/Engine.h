#pragma once

#include <cstdint>
#include <string>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Reports
{
	/** @brief The entry ownership's report lines, then the features' at the same point. Render thread, Present. */
	void EntryOwnershipLines(std::uint32_t a_frame);

	/** @brief Engine releases on DCLF's threads. Empty while not installed. */
	std::string ReleaseGuardLine();
	/** @brief What Engine::Lifetime's accessors refused since the last line, and, with CS_DCLF_LIFETIME_CHECK, how many named freed objects. */
	std::string LifetimeLine();
}
