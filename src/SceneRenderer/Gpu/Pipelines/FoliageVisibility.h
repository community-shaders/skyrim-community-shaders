#pragma once

namespace SceneRenderer
{
	struct PipelineKey;

	/**
	 * @brief The main view's trees as IDs: the Z-prepass writes each pixel's draw and triangle beside its depth, and compute passes pose the
	 * vertices of what shows and light its pixels (FoliageVisibility.hlsli). Without the device features, trees draw as every other object.
	 */
	namespace FoliageVisibility
	{
		/** @brief At install, before the engine's targets are declared, which makes the decision. */
		void Plan();

		/** @brief Any thread. Decided once from the device's features and the switch, before any stage is requested. False until then. */
		bool Supported();

		/** @brief Deferred, alpha-tested trees whose alpha is the diffuse texture's at the mesh's own coordinates. */
		bool ProgramHasStages(std::uint32_t a_pixelDescriptor, std::uint32_t a_runtimeVertex);

		/** @brief For a key of such a program: opaque draws of the main range. */
		bool KeyDrawsIds(const PipelineKey& a_key);
	}
}
