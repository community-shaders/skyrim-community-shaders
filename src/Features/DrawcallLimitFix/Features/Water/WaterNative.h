#pragma once

// The draws of the water DCLF's epochs do not draw: the wading displacement mesh (its mask pass in the mask batch, its surface in
// geometry group 10), and any water the scene path refuses. They are computed from the tracked water shapes, GetRenderPasses' port
// and the water port's constants (Features/Water/Port).

#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>
#include <vector>

namespace DCLF::Features::Water::Native
{
	/** @brief What a batch's draws share, read at the batch's point. */
	struct BatchInputs
	{
		View view = View::Surface;
		std::uint32_t first = 0, last = 0;  // RenderBatches' technique range
		std::int32_t group = -1;            // its geometry group, or -1
		std::uint32_t depthFormat = 0;
		const void* directionalShadow = nullptr;  // kDirectionalShadowBytes, the batch's t98 record
		Integrations::PhysicalSky::OrgHandles physSky{};
	};

	/**
	 * @brief Render thread, at a water batch's point. The draws of the tracked water shapes DCLF's epochs do not draw this
	 * frame (refused, or not claimed yet) that the main camera sees, with GetRenderPasses' passes in the batch's range and group, in the
	 * batch's order. False, with a_why, when a pass cannot be computed.
	 */
	bool BuildScene(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);
	/** @brief At install: the game half takes the tracked water shapes into the frame ticket (TicketPart::WaterScene), for BuildScene. */
	void RegisterSceneCapture();
	/** @brief Whether BuildScene has anything to draw for the batch (or a reason to report), before its inputs are read. Only the range and group are read. */
	bool SceneHasPasses(const BatchInputs& a_inputs);
}
