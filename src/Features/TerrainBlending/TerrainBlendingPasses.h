#pragma once

#include "RenderGraph/Port.h"

#include <d3d11.h>
#include <memory>
#include <string_view>

namespace FrameAnchors
{
	class Texture;
}
namespace RenderGraph::Frame
{
	class Inputs;
}

/**
* @brief Terrain Blending's depth blend on the render graph.
*
* DCLF draws near terrain a second time, into the terrain depth, without the depth offset. One compute pass at DepthDone writes
* min(main, terrain) as R32 and R16 blended depths, and copies the main depth into the mask.
* Any failure is fatal. Render thread throughout.
*/
class TerrainBlendingPasses : public RenderGraph::Port<TerrainBlendingPasses>
{
public:
	static constexpr std::string_view kName = "Terrain Blending";

	static constexpr std::string_view kBlendedDepthId = "TerrainBlending::BlendedDepth";
	static constexpr std::string_view kBlendedDepth16Id = "TerrainBlending::BlendedDepth16";
	static constexpr std::string_view kMaskId = "TerrainBlending::Mask";
	static constexpr std::string_view kTerrainDepthId = "TerrainBlending::TerrainDepth";

	/** @brief At SetupResources, with the main depth's description. */
	void Setup(const D3D11_TEXTURE2D_DESC& a_mainDepth);
	/** @brief The terrain depth's slot. Empty before Setup. */
	FrameAnchors::Texture TerrainDepthGraph() const;

	/**
	* @brief Whether a_in's revision writes the blended depth. A reader takes the engine's depth otherwise, since the blended one keeps an
	* old frame. Its declaration depends on Terrain Blending's Enabled and DrawcallLimitFix::PipelineDependency().
	*/
	static bool BlendsDepthIn(const RenderGraph::Frame::Inputs& a_in);

	/** @brief Every frame, before the depth pass. a_blends: the frame blends, though one whose stage lags blends nothing. */
	void BeginFrame(bool a_blends) { blends = standsIn = a_blends; }

	/** @brief After the z-prepass. */
	void Blend();

	/** @brief After the opaque pass. Everything later, water included, reads the final depth in the prepass copy. */
	void EndOpaque() { standsIn = false; }

	/** @brief Whether the graph holds this frame's blend. The mask's readers follow it. */
	bool Holds() const { return IsActive() && blends; }

	/** @brief Whether a draw that reads the frame's depth takes the blended one: from the depth pass to the opaque pass's end. */
	bool StandsInForDepth() const { return IsActive() && standsIn; }
	~TerrainBlendingPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<TerrainBlendingPasses>;
	TerrainBlendingPasses();

	std::shared_ptr<Impl> impl;
	bool blends = false;
	bool standsIn = false;
};
