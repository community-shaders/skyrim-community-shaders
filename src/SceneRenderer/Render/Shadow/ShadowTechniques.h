#pragma once

#include <cstdint>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief How many of the techniques came from each source. */
	struct DerivedUtilityTechniques
	{
		std::vector<std::uint32_t> techniques;  // sorted, each once
		std::uint32_t casterBases = 0;          // caster techniques before the mode bits
		std::uint32_t shadow = 0;               // shadow view techniques
		std::uint32_t occlusion = 0;            // occlusion map techniques
	};

	/**
	 * @brief Any thread, after the features installed. Every Utility technique DCLF's shadow, occlusion and refraction pipelines can ask for.
	 * The engine never loads most of them, so no Community Shaders compile task asks for them.
	 */
	DerivedUtilityTechniques EnumerateDerivedUtilityTechniques();
}
