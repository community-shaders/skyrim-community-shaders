#pragma once

// The draws of the water DCLF does not claim: the wading displacement mesh, and any water the scene path refuses.

#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>
#include <vector>

namespace DCLF::Features::Water::Native
{
	/** @brief Read at the batch's point. */
	struct BatchInputs
	{
		View view = View::Surface;
		std::uint32_t first = 0, last = 0;  // RenderBatches' technique range
		std::int32_t group = -1;            // its geometry group, or -1
		std::uint32_t depthFormat = 0;
		const void* directionalShadow = nullptr;  // Family::LitHeaders::kDirectionalShadowBytes, the batch's t98 record
		Integrations::PhysicalSky::LatchedHandles physSky{};
	};

	/**
	 * @brief The draws of the tracked water shapes that DCLF does not draw this frame and the main camera sees, in the batch's order. A shape that
	 * cannot be drawn is reported and left out. Other than Drawn, with a_why, when an input of the whole batch is missing. Render thread.
	 */
	Family::PassResult BuildScene(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);
	/** @brief TicketPart::WaterScene, for BuildScene. At install. */
	void RegisterSceneCapture();
	/** @brief Whether BuildScene has anything to draw or report. Only the range and group are read. */
	bool SceneHasPasses(const BatchInputs& a_inputs);
}
