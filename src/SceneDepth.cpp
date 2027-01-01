#include "SceneDepth.h"

#include "Deferred.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"

namespace SceneDepth
{
	namespace
	{
		std::string_view noted;
	}

	std::string_view Id()
	{
		const bool finished = globals::deferred && globals::deferred->sceneDepthFinal;
		return !finished && globals::features::terrainBlending.BlendsDepth() && TerrainBlendingPasses::Get().Holds() ? TerrainBlendingPasses::kBlendedDepth16Id : kDepthCopyId;
	}

	void Note()
	{
		noted = Id();
	}

	std::string_view NotedId()
	{
		return noted;
	}

	RenderGraph::AnchorPasses::Bind PrepassBind(const RenderGraph::Frame::Inputs& a_in)
	{
		using RenderGraph::AnchorPasses::Bind;
		if (TerrainBlendingPasses::BlendsDepthIn(a_in))
			return Bind::Published(TerrainBlendingPasses::kBlendedDepthId);
		const auto copy = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		if (!copy)
			RenderGraph::Fatal("Scene depth", "the z-prepass copy has no slot");
		return Bind::Srv(copy);
	}

	RenderGraph::Frame::Dependencies PrepassDependencies(RenderGraph::Frame::Dependencies a_own)
	{
		const auto blend = RenderGraph::Frame::DependsOn(globals::features::terrainBlending.settings.Enabled, DrawcallLimitFix::PipelineDependency());
		a_own.insert(a_own.end(), blend.begin(), blend.end());
		return a_own;
	}
}
