#pragma once

#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"

#include <array>
#include <string_view>

/** @brief Which published texture is the frame's scene depth. Render thread. */
namespace SceneDepth
{
	/** @brief The Z-prepass' depth, and from Deferred::DeferredPasses on the finished opaque depth. */
	inline constexpr std::string_view kDepthCopyId = "Engine::Depth::kPOST_ZPREPASS_COPY";
	/** @brief Everything Id can answer. */
	inline constexpr std::array kIds{ TerrainBlendingPasses::kBlendedDepth16Id, kDepthCopyId };

	/** @brief The scene depth now: Terrain Blending's blended depth (R16_UNORM) until the opaque depth is finished, else the depth copy. */
	std::string_view Id();

	/** @brief Keeps Id's answer for NotedId, with each shared data upload. */
	void Note();
	/** @brief The scene depth that graph passes read with the shared data. Empty before the first upload. */
	std::string_view NotedId();

	/**
	* @brief For a client's key: the depth the Z-prepass left. Terrain Blending's blended depth (R32_FLOAT) in the revisions that blend, else
	* the engine's copy, since an import is not ordered after its writer. Fatal if there is none.
	*/
	RenderGraph::AnchorPasses::Bind PrepassBind(const RenderGraph::Frame::Inputs& a_in);
	/** @brief What PrepassBind reads, after a_own. */
	RenderGraph::Frame::Dependencies PrepassDependencies(RenderGraph::Frame::Dependencies a_own = {});
}
