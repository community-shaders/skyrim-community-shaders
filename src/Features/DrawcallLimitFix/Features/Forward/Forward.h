#pragma once

// Forward: DCLF's blended objects, sorted back to front and drawn at the main pass's blended draw point, plus refraction geometry drawn into the refraction normals. Both run in the forward epoch.
// Core owns the parts other features share: the forward ranges, the sort, and the shared epoch's submission.
// The CPU pipeline's forward site draws both, in either pipeline.
// See dclf-architecture.md, "The forward epoch".

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Forward
{
	Api::Feature Feature();

	/** @brief Finds the trigger the blended draw point fires. Install time. */
	void BindTrigger(Api::InstallContext& a_context);

	/**
	 * @brief Runs the forward epoch. Render thread, only after this frame's colour epoch has committed.
	 * Returns whether it drew the refraction normals, which the caller must then mark for the engine.
	 */
	bool SubmitForwardEpoch();

	/**
	* @brief The driver's RenderWorld: the main pass's blended draw point (the post-resolve's, SE 99939 +0x54 / +0x551, AE 106584 +0x51
	* / +0x543). a_afterWater false is the call before the water when the camera is under water. Render owner.
	*/
	void NativeBlendedDraw(bool a_afterWater);

	void RegisterReport(Api::InstallContext& a_context);
}
