#pragma once

#include "EngineFix.h"

/**
 * @brief Steadies the sun's shadow cascades while keeping the engine's own shadow maps.
 *
 * Every cascade is fitted to a texel-snapped bounding sphere of its view slice, so its texel size
 * and grid stay fixed while the camera turns and shadows stop shimmering.
 */
struct ShadowCascadeStabilityFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Cascade Stability Fix"; }

	/** @brief Hooks BSShadowDirectionalLight::UpdateCamera to place the sun cascades. */
	void Install() override;

	/** @brief Cascades the engine draws for the sun at most (`iNumSplits`). */
	static constexpr uint32_t kMaxCascades = 3;

	/**
	 * @brief Reports whether terrain is left out of the cascade an accumulator fills.
	 * @param accumulator The shadow map accumulator collecting casters.
	 * @return True for the farthest sun cascade while Terrain Shadows covers the worldspace.
	 */
	static bool SkipsTerrain(const RE::BSShaderAccumulator* accumulator);

private:
	/** @brief The bounding sphere of one cascade's view slice in the light camera's basis. */
	struct Fit
	{
		float u = 0, v = 0, w = 0;  // sphere centre along the light camera's right, up and view axes
		float radius = 0;
	};

	/** @brief Runs after the engine placed every cascade camera for this frame. */
	static void OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
	/** @brief Bounding sphere of the view slice [a_near, a_far] in the light camera's basis. */
	static Fit FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far);
	/** @brief Re-places a cascade camera on a texel-snapped square and culls to that square. */
	static void PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit);
	/** @brief Size of the sun shadow map array's slices in texels. */
	static uint32_t GetShadowMapSize();

	/** @brief Accumulator of the farthest sun cascade; null with a single cascade. */
	static inline const RE::BSShaderAccumulator* farAccumulator = nullptr;
	static inline uint32_t shadowMapSize = 0;

	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
