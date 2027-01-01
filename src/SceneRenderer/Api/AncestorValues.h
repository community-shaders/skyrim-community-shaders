#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	class AncestorMapSink;

	// A per-object value keyed by an engine node above the object: Light Limit Fix's room index. Integrations/LightLimitFix defines the functions.

	/** @brief The value when there is no keyed ancestor, no map entry, or the values are off. */
	inline constexpr std::int32_t kNoAncestorValue = -1;

	/** @brief Whether the feature is on, for the frame being classified. */
	bool AncestorValueOn();
	/** @brief Whether a node of class a_rtti is a key. An object's is the nearest one above it. */
	bool IsAncestorKey(const void* a_rtti);
	/** @brief Render thread, once per frame while on. Changes whenever FillAncestorMap would hand over a different map. */
	std::uint64_t AncestorMapGeneration();
	/** @brief Render thread. Core posts the copy, so the feature's map stays render-thread only. */
	void FillAncestorMap(AncestorMapSink& a_map);
}
