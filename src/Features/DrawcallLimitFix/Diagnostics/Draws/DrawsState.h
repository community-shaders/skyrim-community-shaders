#pragma once

// DrawsState: the draw observers' state between hook points. Render thread unless noted.

#include "DrawsView.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Observe/ParityCounter.h"
#include "SceneRenderer/Render/Internal.h"

namespace DCLF::Diagnostics
{
	/** @brief A geometry's name for the log, "?" without one. */
	inline const char* GeometryName(const RE::BSGeometry* a_geometry) { return a_geometry ? a_geometry->name.c_str() : "?"; }

	struct DrawsState
	{
		static DrawsState& Get()
		{
			static DrawsState state;
			return state;
		}

		BuildDrawsLatch colourLatch{};  // the colour commit's last culling latch

		// Resident slots whose shading row no producer sampled (written 0) at two checks running, for the same object.
		ParityCounter shading;
		std::vector<std::uint64_t> shadingUnsampledBefore;  // at the last check: the object's identity, 0 for a slot that was sampled

		// Kept store checks, each run on its store's thread.
		struct Kept
		{
			ParityCounter objects, geometry, drawBound, shadow, extras;
			// Extras rows as built, for the newest version and its predecessor.
			ankerl::unordered_dense::map<std::uint64_t, std::vector<float>> extrasMirrors;
		} kept;
	};
}
