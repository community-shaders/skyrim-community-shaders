#pragma once

/**
 * @brief The smallest consumer of the ray scene outside DCLF: one camera ray per 8x8 tile, and a count of those that hit.
 *
 * It shows that a pass can trace the ray scene knowing only DrawcallLimitFix::GetRayScene and Common/RayScene.hlsli. The test command
 * rayprobe.verify compares its count with the one the ray scene's own agreement check made last, so it must follow a
 * rayscene.verify from the same place. The client exists only with CS_DCLF_RAY_SCENE and CS_DCLF_RAY_SCENE_VERIFY.
 */
namespace Testing::RayProbe
{
	/** @brief Render thread, at CS's setup, after the features' and before the setup's graph build. */
	void Setup();
}
