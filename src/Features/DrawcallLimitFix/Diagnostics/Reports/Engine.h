#pragma once

#include <cstdint>
#include <string>

namespace DCLF::Reports
{

	/** @brief The primary cull's report lines. Render thread, Present. */
	void PrimaryCullLines(std::uint32_t a_frame);

	/** @brief Entries with engine-drawn parts the engine's culls took per frame, over the window PrimaryCullLines just took. Render thread. */
	double CutMixedPerFrame();

	/** @brief Engine releases on DCLF's threads. Empty while not installed. */
	std::string ReleaseGuardLine();
	/** @brief What Engine::Lifetime's accessors refused since the last line, and, with CS_DCLF_LIFETIME_CHECK, how many named freed objects. */
	std::string LifetimeLine();
}
