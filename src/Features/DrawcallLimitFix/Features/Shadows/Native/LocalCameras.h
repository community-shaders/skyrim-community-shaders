#pragma once

// Ports of the work CalculateActiveShadowCasterLights (AE 107137, SE 100419) does for each shadow light. Each makes the same writes to the
// light, its cameras, accumulators, culling process and the engine's globals as the function it names, with the same order of float
// operations. Called in the light selection: in the game half for the world, in a menu scene's render for its lights.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <cstdint>

namespace RE
{
	class BSShadowLight;
	class BSShadowFrustumLight;
	class BSShadowParabolicLight;
	class NiCamera;
}

namespace DCLF::Features::Shadows::Native
{
	/**
	 * @brief BSShadowFrustumLight::UpdateCamera (vtable slot 0x10; AE 108618, SE 101615). Writes frustrumCull (+0x5C) and lodDimmer, and
	 * returns whether the light is visible. With a_inView the view test's result goes there and culls nothing: the light is visible unless
	 * its own tests (hidden, no camera, LOD fade) fail.
	 */
	bool UpdateFrustumCamera(RE::BSShadowFrustumLight& a_light, const RE::NiCamera& a_viewCamera, bool* a_inView = nullptr);

	/** @brief BSShadowParabolicLight::UpdateCamera (vtable slot 0x10; AE 108625, SE 101622). Results as UpdateFrustumCamera's. */
	bool UpdateParabolicCamera(RE::BSShadowParabolicLight& a_light, const RE::NiCamera& a_viewCamera, bool* a_inView = nullptr);

	/**
	 * @brief The focus host's focus cameras (AE 107601, SE 100817): one orthographic camera per focus target, looking along the light's
	 * first camera and sized to the target's bound, with a port that shrinks with the target's distance from a_worldCamera.
	 */
	void UpdateFocusCameras(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera);

	/**
	 * @brief Projects a kept light's sphere into projectedBoundingBox (+0x544..+0x550, in screen pixels), its scissor rectangle. With the
	 * camera inside the sphere that is the whole screen, and the bit a_shadowLightCount (gLastFrameEnabledShadowCasterLightsCount2 before
	 * the light's Accumulate) is set in the engine's camera-inside mask.
	 */
	void ProjectLightRect(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, std::uint32_t a_shadowLightCount);

	/**
	 * @brief Gives the light's shadow map slices back (vtable slot 0x0C; BSShadowLight AE 107600 / SE 100816, BSShadowParabolicLight
	 * AE 108628 / SE 101625, BSShadowDirectionalLight AE 108491 / SE 101497).
	 */
	void ReturnShadowmaps(RE::BSShadowLight& a_light);

	/** @brief A light not kept: clears its portal entry visibility and returns its shadow maps. */
	void ReleaseLight(RE::BSShadowLight& a_light);

	/**
	 * @brief Accumulate (vtable slot 9; BSShadowFrustumLight AE 108615 / SE 101612, BSShadowParabolicLight AE 108626 / SE 101623,
	 * BSShadowDirectionalLight AE 108488) without its cull and pass registration. Sets the first accumulator's light index (+0x160) and mask
	 * bit (+0x164), gives a two-sided paraboloid's culling process its back accumulator, and advances a_globalCount by the light's views.
	 */
	void AccumulateBookkeeping(RE::BSShadowLight& a_light, std::uint32_t& a_globalCount);

	/** @brief The focus accumulation (AE 107603, SE 100819) without its registration, since DCLF draws the focus views from its own tables. */
	void PrepareFocusAccumulators(RE::BSShadowLight& a_light);
}
