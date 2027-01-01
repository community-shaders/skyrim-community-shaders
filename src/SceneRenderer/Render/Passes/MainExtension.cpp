// Registers the main view's resources and adds the depth, colour and forward epochs' passes.

#include "SceneRenderer/Extensions/DepthPyramid.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <Render/RenderGraph/RenderGraph.h>

namespace SceneRenderer::Draws
{
	/** @brief What a main commit may latch into. */
	std::vector<LatchedTarget> MainLatchedTargets(const Resources& a_resources)
	{
		std::vector<LatchedTarget> out;
		for (const auto& buffer : { a_resources.frameConstants, a_resources.count, a_resources.retestDispatch })
			if (buffer)
				out.push_back({ buffer, nullptr });
		for (const auto& counts : a_resources.zBucketCounts)
			if (counts)
				out.push_back({ nullptr, counts });
		if (a_resources.plainCounts)
			out.push_back({ nullptr, a_resources.plainCounts });
		for (const auto& frameBuffer : a_resources.frameBuffers)
			if (frameBuffer.copy)
				out.push_back({ frameBuffer.copy, nullptr });
		// Not the next-frame frame rows, which the compute queue reads.
		Extensions::LatchSceneResources(a_resources.scene->sceneResources, [](void* a_out, const std::shared_ptr<org::Buffer>& a_buffer, const Versioned& a_versioned, std::size_t) { static_cast<std::vector<LatchedTarget>*>(a_out)->push_back({ a_buffer, a_versioned }); }, &out);
		return out;
	}

	std::unique_ptr<org::IRenderGraphExtension> MakeMainOpaqueExtension(std::shared_ptr<const BuildState> a_build)
	{
		if (!a_build || !a_build->main)
			return nullptr;
		auto registers = [resources = a_build->main](org::RenderGraph& a_graph) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.sequences"), resources->sequences);
			RegisterSceneBuffers(a_graph, *resources->scene);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.draw-count"), resources->count);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.plain-counts"), resources->plainCounts);
			// Read by address, and declared to order the readers after the latched copies.
			Register(a_graph, org::ResourceIdentifier("cs.dclf.frame-constants"), resources->frameConstants);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.z.bucket-counts"), resources->zBucketCounts[0]);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.z.bucket-counts2"), resources->zBucketCounts[1]);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow-mask"), resources->shadowMask);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility"), resources->visibility);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.frustum"), resources->frustum);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.retests"), resources->retests);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.retest-dispatch"), resources->retestDispatch);
			for (const auto& frameBuffer : resources->frameBuffers)
				Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.frame-buffer.t{}", frameBuffer.textureRegister)), frameBuffer.copy);
			for (std::uint32_t i = 0; i < resources->targetCount; ++i)
				Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.native-target{}", i)), resources->native[i]);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.native-depth"), resources->nativeDepth);
			if (resources->terrainDepth)
				Register(a_graph, org::ResourceIdentifier(Extensions::kNearTwinDepth), resources->terrainDepth);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.taa-mask"), resources->taaMask);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.refraction-normals"), resources->refractionNormals);
			if (resources->hzb) {
				Register(a_graph, org::ResourceIdentifier(Extensions::kDepthPyramid), resources->hzb);
				if (resources->hzbScratch)
					Register(a_graph, org::ResourceIdentifier(Extensions::kDepthPyramidCounter), resources->hzbScratch);
			}
		};
		return MakeEpochExtension(std::move(a_build), Api::EpochShape::Main, {}, std::move(registers));
	}
}
