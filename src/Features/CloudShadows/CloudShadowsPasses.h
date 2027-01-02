#pragma once

#include "RenderGraph/Port.h"

#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <string>
#include <string_view>

namespace FrameAnchors
{
	class Texture;
}

/**
 * @brief The sky's face draws also write their occlusion: all clouds into one cubemap, and with Physical Sky the clouds up to each layer
 * into that layer's. A changed cubemap of all clouds is copied into the occlusion cubemap that most readers sample.
 * Any failure or refusal is fatal. Render thread.
 */
class CloudShadowsPasses : public RenderGraph::Port<CloudShadowsPasses>
{
public:
	static constexpr std::string_view kName = "Cloud Shadows";

	static constexpr std::string_view kOcclusionId = "CloudShadows::Occlusion";

	/** @brief The cubemap of all clouds as the faces draw it. Its faces may belong to several updates (CloudShadows::OcclusionCurrent). */
	static constexpr std::string_view kTotalId = "CloudShadows::Total";

	/** @brief Null before setup. */
	FrameAnchors::Texture ImportTotal() const;

	/** @brief Whether each layer has a cubemap: with Physical Sky, from setup on. */
	static bool HasLayers();

	/** @brief Null without HasLayers. */
	static FrameAnchors::Texture ImportLayer(int a_layer);

	/** @brief Empty without HasLayers. */
	static std::string PublishedLayerId(int a_layer);

	/** @brief Makes cubemaps of the reflection cubemap's shape, which live as long as the game. */
	void Setup(const D3D11_TEXTURE2D_DESC& a_reflections);

	/** @brief Empties the cubemap of all clouds in the next ReflectionsPrepass run, before its copy. */
	void QueueClear();

	/** @brief Clouds draw again, so a clear that did not run yet would wipe them. */
	void CancelClear();

	/** @brief Copies the cubemap of all clouds in the next ReflectionsPrepass run. */
	void QueueOcclusionCopy();

	~CloudShadowsPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<CloudShadowsPasses>;
	CloudShadowsPasses();

	std::shared_ptr<Impl> impl;
};
