// FadeStateCS runs in the depth epoch, beside the raster work, and makes the root states for the next frame's cull.

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"  // MakeEventReadbackPass
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/LinearDispatch.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief a_queries: the portal query stage, which writes queries instead of reading results. */
	static std::shared_ptr<org::RenderPass> MakeFadeStatePass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment, bool a_queries)
	{
		using Constants = FadeStateConstants;
		const auto fades = DCLF::Features::Fades::SharedSceneOf(*a_resources->scene);  // never null, the setup requires it
		org::services::DispatchPassDesc<Constants> desc;
		desc.queue = AsyncComputeQueue();
		desc.declare = [resources = std::move(a_resources), fades, a_queries](org::PassBuilder& a_builder, auto& a_views) {
			const auto& scene = *fades;
			if (a_queries)
				a_views.Bind(&Constants::portalQueriesIndex, a_builder.UnorderedAccess(*scene.portalBatch->queries).View());
			else
				a_views.Bind(&Constants::portalResultsIndex, a_builder.ShaderResource(*scene.portalBatch->results).View());
			a_views.Bind(&Constants::rootsIndex, a_builder.ShaderResource(*scene.fadeRoots).View());
			a_views.Bind(&Constants::statesIndex, a_builder.UnorderedAccess(*scene.fadeStates).View());
			for (std::uint32_t h = 0; h < 2; ++h)
				a_views.Bind(&Constants::outIndices, h, a_builder.UnorderedAccess(*scene.fadeStatesOut[h]).View());
			a_views.Bind(&Constants::frameIndex, a_builder.ShaderResource(scene.fadeFrameBuffer).View());
			// An upload in the same execution fills the programs, so the late-bound buffer must be declared.
			if (a_queries)
				Extensions::DeclareCullBindingPublications(a_builder, *resources->scene, { Api::CullBindingSlot::Programs });
			a_views.Bind(&Constants::rootProgramsIndex, a_builder.ShaderResource(*scene.fadeRootPrograms).View());
			a_views.Bind(&Constants::animatedIndex, a_builder.ShaderResource(*scene.fadeAnimated).View());
			if (scene.fadeEvents) {
				a_views.Bind(&Constants::eventsIndex, a_builder.UnorderedAccess(*scene.fadeEvents).View());
				a_views.Bind(&Constants::reportedIndex, a_builder.UnorderedAccess(*scene.fadeReported).View());
			}
			FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadRowSets);
		};
		// Counts are in the uploaded FadeFrame, not in the revision.
		desc.revision = [a_queries](std::vector<std::uint64_t>& a_out) { a_out.push_back(a_queries); };
		desc.prepare = [fades, a_segment, a_queries](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<Constants> dispatch;
			const auto& scene = *fades;
			const auto frame = CurrentFrame(a_preparation, a_segment);
			std::uint64_t roots = ~0ull;
			for (const auto* buffer : { &scene.fadeRoots, &scene.fadeStates, &scene.fadeStatesOut[0], &scene.fadeStatesOut[1], &scene.fadeRootPrograms, &scene.fadeAnimated })
				roots = std::min(roots, NamedUnitsOf(a_preparation, *buffer));
			if (scene.fadeReported)
				roots = std::min(roots, NamedUnitsOf(a_preparation, scene.fadeReported));
			if (!roots || !frame || !frame->latch)
				return dispatch;
			dispatch.kernel = a_queries ? scene.portalQueries : scene.fadeState;
			dispatch.latch = frame->latch;
			// Only when a staging set can hold the whole list.
			if (const auto events = static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, scene.fadeEvents));
				scene.fadeEvents && scene.fadeWriteBack && scene.fadeWriteBack->list->SetFor(events)) {
				dispatch.constants.eventCapacity = events;
			} else {
				dispatch.LeaveOut(&Constants::eventsIndex);
				dispatch.LeaveOut(&Constants::reportedIndex);
			}
			dispatch.Groups(::RenderGraph::LinearGroups(static_cast<std::uint32_t>((roots + kFadeStateGroup - 1) / kFadeStateGroup)));
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}

namespace DCLF::Features::Fades
{
	namespace
	{
		std::shared_ptr<const void> SetUpFadeState(const Api::PassSetup& a_setup) { return SharedSceneOf(a_setup.scene); }

		template <bool a_queries>
		std::shared_ptr<org::RenderPass> MakeFadeStateStage(const Api::PassContext& a_context)
		{
			return Draws::MakeFadeStatePass(a_context.Main(), a_context.segment, a_queries);
		}

		std::shared_ptr<org::RenderPass> MakePortalBatchStage(const Api::PassContext& a_context)
		{
			return Portals::MakeBatchPass(a_context.Main(), a_context.State<FadeScene>()->portalBatch, a_context.segment);
		}

		std::shared_ptr<const void> SetUpFadeEvents(const Api::PassSetup& a_setup)
		{
			auto fades = SharedSceneOf(a_setup.scene);
			return fades && fades->fadeEvents && fades->fadeWriteBack ? fades : nullptr;
		}

		std::shared_ptr<org::RenderPass> MakeFadeEventsStage(const Api::PassContext& a_context)
		{
			const auto fades = a_context.State<FadeScene>();
			return Draws::MakeEventReadbackPass(a_context.Main()->scene, fades->fadeEvents, fades->fadeWriteBack->list);
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "fades.portal-evaluate", .passName = "cs.dclf.z.fade-portal-evaluate", .queue = Api::PassQueue::Compute, .make = &MakePortalBatchStage, .setup = &SetUpFadeState });
		a_context.RegisterPass({ .key = "fades.portal-queries", .passName = "cs.dclf.z.fade-portal-queries", .queue = Api::PassQueue::Compute, .make = &MakeFadeStateStage<true>, .setup = &SetUpFadeState });
		a_context.RegisterPass({ .key = "fades.state", .passName = "cs.dclf.z.fade-state", .queue = Api::PassQueue::Compute, .make = &MakeFadeStateStage<false>, .setup = &SetUpFadeState });
		a_context.RegisterPass({ .key = "fades.events", .passName = "cs.dclf.z.fade-events", .kind = Api::PassKind::Copy, .make = &MakeFadeEventsStage, .setup = &SetUpFadeEvents });
	}
}
