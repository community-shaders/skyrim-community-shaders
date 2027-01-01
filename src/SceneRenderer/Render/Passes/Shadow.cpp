// The shadow views' and occlusion maps' graph extension: their resources, the shadow epoch's scheduled passes and its index pool copies.

#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/IndexPoolPass.h"

#include <Render/RenderGraph/RenderGraph.h>

namespace SceneRenderer::Draws
{
	std::shared_ptr<org::RenderPass> MakeShadowIndexPoolPass(const std::shared_ptr<ShadowResources>& a_resources)
	{
		return MakeIndexPoolPass(a_resources->pool, [shadow = a_resources](const org::PassPrepareContext& a_preparation) {
			const auto frame = CurrentShadowFrame(a_preparation);
			return IndexPoolLatch{ frame ? frame->latch : nullptr, frame ? frame->latchLayout.PoolOffset() : 0u };
		});
	}

	std::unique_ptr<org::IRenderGraphExtension> MakeShadowExtension(std::shared_ptr<const BuildState> a_build)
	{
		if (!a_build || !a_build->shadow || !a_build->shadowSlots)
			return nullptr;
		auto registers = [resources = a_build->shadow, slots = a_build->shadowSlots](org::RenderGraph& a_graph) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow.constants"), resources->constants);
			RegisterSceneBuffers(a_graph, *resources->scene);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow.view-blocks"), resources->viewBlocks.buffer);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow.caster-rows"), resources->casterRows);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow.caster-firsts"), resources->casterFirsts);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.shadow.caster-rows-used"), resources->casterRowsUsed);
			// Use the build state's slots and maps, never the live vectors the render thread grows.
			for (std::size_t s = 0; s < slots->drawArgs.size(); ++s) {
				if (slots->OwnsDrawArgs(s))
					Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.shadow.draw-args{}", s)), slots->drawArgs[s]);
				Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.shadow.draw-count{}", s)), slots->count[s]);
				Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.shadow.bucket-counts{}", s)), slots->bucketCounts[s]);
			}
			for (std::uint32_t i = 0; i < kShadowDepthTargets; ++i)
				Register(a_graph, org::ResourceIdentifier(fmt::format("cs.dclf.shadow.depth{}", i)), slots->depth[i]);
		};
		return MakeEpochExtension(std::move(a_build), Api::EpochShape::Shadow, {}, std::move(registers));
	}
}
