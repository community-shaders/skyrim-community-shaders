#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps lighting shader geometry with Cast_Shadows disabled out of every shadow map.
 *
 * Vanilla only honours the flag when the "tscf" debug toggle is in its reference mode.
 * The shipped default skips non-casters for the sun cascades alone and still draws them into the
 * volumetric lighting map. Spot and omni shadow lights ignore the flag entirely.
 */
struct ShadowCasterFlagFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Caster Flag Fix"; }

	/** @brief Hooks the lighting property shadow pass builder. */
	void Install() override;

	/** @brief Whether the property is flagged to cast shadows. */
	static bool CastsShadows(const RE::BSShaderProperty* property);

private:
	/** @brief Whether the render mode draws a shadow map, as opposed to the shadow mask that receives shadows. */
	static bool IsShadowMapPass(uint32_t renderMode);
	/** @brief Whether the property draws loaded-cell terrain. */
	static bool IsTerrain(const RE::BSShaderProperty* property);

	struct BSLightingShaderProperty_GetRenderPasses_ShadowMapOrMask
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, uint32_t renderMode, RE::BSShaderAccumulator* accumulator);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
