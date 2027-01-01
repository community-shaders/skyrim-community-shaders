#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	/** @brief A world fact that classification reads. One feature samples each, and a fact without its feature is false. */
	enum class ClassifyInput : std::uint8_t
	{
		LightLimitFix,          // loaded: its clusters light the effects, and its rooms key the room index
		ParticleSpritesHidden,  // the particle light sprites are not drawn
		SkinnedTranslucency,    // Extended Translucency's default model is for skinned meshes only
		TerrainHeld,            // Terrain Blending draws the terrain after the opaque objects
		Count
	};

	/** @brief sample may run on any thread and reads only the feature's own state. A change drops the classification caches. */
	struct ClassifyInputContribution
	{
		ClassifyInput input = ClassifyInput::Count;
		bool (*sample)() = nullptr;
	};
}
