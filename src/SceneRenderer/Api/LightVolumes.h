#pragma once

// The frame's local shadow lights: cull volumes that BuildDraws tests each object against for its main-pass shadow mask, and the point
// light table that Lighting reads without Light Limit Fix. Features/LocalLights defines the functions.

#include <cstdint>
#include <vector>

namespace SceneRenderer::Draws
{
	struct GpuShadowVolume;
}

namespace SceneRenderer::Api
{
	/**
	 * @brief A row of the point light table: what the engine's SetupGeometry (AE 107313) writes to PointLightPosition and PointLightColor.
	 * color is the NiLight's diffuse times its fade and the BSLight's lodDimmer. affectsLand is BSLight +0x61.
	 */
	struct PointLight
	{
		float position[3]{};
		float radius = 0.0f;
		float color[3]{};
		std::uint32_t shadowMaskIndex = ~0u;  // ~0u for a plain light
		bool affectsLand = false;
	};

	/** @brief Objects with these property flags take only affectsLand volumes. */
	std::uint64_t LandscapeLightFlags();
	/** @brief Render thread, once per colour commit. Appends one volume per shadowmap descriptor, in the order their mask bits combine. */
	void SampleLightVolumes(std::vector<Draws::GpuShadowVolume>& a_out);
	/** @brief Whether Lighting draws read the point light table. Constant for the session. */
	bool PointLightsActive();
	/** @brief Shadow lights first, in mask bit order, then plain lights. Returns how many were written, at most a_capacity. */
	std::uint32_t SamplePointLights(PointLight* a_out, std::uint32_t a_capacity);
}
