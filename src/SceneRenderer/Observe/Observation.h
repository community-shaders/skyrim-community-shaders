#pragma once

#include <cstdint>

namespace DCLF::Diagnostics
{
	/**
	 * @brief Which subjects this run observes, from the CS_DCLF_* switches.
	 * Read once before the first frame, so nothing changes under a running frame. No switch changes what the main path does.
	 */
	struct Observation
	{
		// Parity checks compare a live path against a reference and flag each mismatch with "<-".
		bool parity = false;  // CS_DCLF_PARITY: set parity, the kept stores against a rebuild, and the mirror's probe every frame

		// Statistics.
		bool stats = false;         // CS_DCLF_STATS, the periodic report
		bool releaseGuard = false;  // CS_DCLF_RELEASE_GUARD, engine releases on DCLF's threads
	};

	const Observation& Observe();

	/** @brief Parity checks run every 60 frames or passes. */
	constexpr bool ParityDue(std::uint64_t a_serial) { return a_serial % 60 == 0; }
}
