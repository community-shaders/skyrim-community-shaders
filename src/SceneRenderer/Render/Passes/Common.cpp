#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Resources/ExternalTextureResource.h>

namespace SceneRenderer::Draws
{
	RenderGraph::BufferRef RecordingBufferRef(const org::RecordingContext& a_recording, const org::ResourceBindingToken& a_binding)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		return host ? RenderGraph::MakeBufferRef(org::host::Device(*host), a_recording.Resolve(a_binding).GetHandle(), 0, std::source_location::current()) :
		              RenderGraph::BufferRef{};
	}

	void RegisterPlain(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, std::shared_ptr<org::Resource> a_resource)
	{
		a_graph.RegisterResource(std::move(a_id), std::move(a_resource));
	}

	void Register(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, const FrameAnchors::Texture& a_texture)
	{
		if (const auto& slot = a_texture.Slot()) {
			if (!a_graph._resolverMap.contains(a_id))
				a_graph.RegisterResolver(std::move(a_id), slot);
		} else if (a_texture.Plain()) {
			a_graph.RegisterResource(std::move(a_id), a_texture.Plain());
		}
	}

	void RegisterSceneBuffers(org::RenderGraph& a_graph, const SceneBuffers& a_scene)
	{
		if (a_scene.pool) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.index-pool"), a_scene.pool->indices);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.pool-firsts"), a_scene.pool->firsts);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.pool-copies"), a_scene.pool->copies);
		}
		Register(a_graph, org::ResourceIdentifier("cs.dclf.draw-ids"), ::RenderGraph::AnchorPasses::TextureOf(*a_scene.drawIds));
		if (const auto& foliage = a_scene.foliage) {
			for (const auto* buffer : { &foliage->records, &foliage->tables, &foliage->pixels })
				Register(a_graph, org::ResourceIdentifier((*buffer)->Name()), (*buffer)->BufferVersions());
			Register(a_graph, org::ResourceIdentifier("cs.dclf.foliage-posed"), foliage->posed);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.foliage-numbers"), foliage->numbers);
		}
		// The visibility readback is made only with the root state buffers' rows, which are among the features' resources.
		Extensions::RegisterSceneResources(a_graph, a_scene.sceneResources);
		if (a_scene.visibilityEvents) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-events"), a_scene.visibilityEvents);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-root-reported"), a_scene.visibilityRootReported);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-object-reported"), a_scene.visibilityObjectReported);
		}
	}

	std::shared_ptr<org::RenderPass> MakeLatchedCopiesPass(const GraphConditions& a_conditions, std::function<std::vector<LatchedTarget>()> a_targets,
		std::function<LatchedSource(const org::PassPrepareContext&)> a_source, std::atomic<std::shared_ptr<const std::vector<const void*>>>* a_declared)
	{
		// Nothing in a CPU frame reads the zeroed count lists.
		return org::MakeLatchedCopiesPass(!a_conditions.cpuPipeline, std::move(a_targets), std::move(a_source), a_declared);
	}

	void DeclareFrameBuffers(org::PassBuilder& a_builder, const Resources& a_resources, FrameRecordKind a_kind)
	{
		if (a_kind == FrameRecordKind::Depth) {
			// A depth commit fills nothing from t16 up (ResolveFrameTextures). The Z-prepass shaders read only the record's own buffers and the
			// frame textures registered for them (Api::FrameTexture::depth).
			Extensions::DeclareGraphTextures(a_builder, Extensions::DepthGraphTextureIds());
		} else {
			for (const auto& frameBuffer : a_resources.frameBuffers)
				a_builder.ShaderResource(frameBuffer.copy, std::span<const org::SrvView>{});
			// By their published ids, which orders the reads after the producers' writes.
			Extensions::DeclareGraphTextures(a_builder, Extensions::ColourGraphTextureIds());
			// Whichever HDR downsample level the engine names this frame.
			Extensions::DeclareGraphTextures(a_builder, Extensions::CharacterLightGraphTextureIds());
		}
		// The frame record's shaders read t117 and t121-t123 and the payload's rows.
		FrameValues::Get().DeclareReads(a_builder);
		DeclarePayloadReads(a_builder);
	}

	void DeclarePayloadReads(org::PassBuilder& a_builder)
	{
		PayloadPools::DeclareReads(a_builder);
	}
}
