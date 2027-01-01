#include "Features/DrawcallLimitFix/Features/Portals/PortalBatch.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/LinearDispatch.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>

namespace DCLF::Features::Portals
{
	namespace
	{
		struct Constants
		{
			std::uint32_t queries, results, queryCount;
			std::uint32_t latchIndex, latchOffset;  // the depth latch, whose portalProgramsIndex names the programs
			std::uint32_t padding[3];
		};
		static_assert(sizeof(Constants) == 32);
	}

	std::shared_ptr<org::RenderPass> MakeBatchPass(std::shared_ptr<Draws::Resources> a_resources, std::shared_ptr<const Batch> a_batch,
		RenderGraphRuntime::Segment a_segment)
	{
		if (!a_batch)
			return nullptr;
		org::services::DispatchPassDesc<Constants> desc;
		desc.queue = Draws::AsyncComputeQueue();
		desc.declare = [resources = std::move(a_resources), batch = a_batch](org::PassBuilder& a_builder, auto& a_views) {
			a_views.Bind(&Constants::queries, a_builder.ShaderResource(*batch->queries).View());
			a_views.Bind(&Constants::results, a_builder.UnorderedAccess(*batch->results).View());
			// Late-bound: the pass may run on the compute queue, and the depth commit's upload fills the backing in this execution.
			Extensions::DeclareCullBindingPublications(a_builder, *resources->scene, { Api::CullBindingSlot::Programs });
		};
		desc.prepare = [batch = std::move(a_batch), a_segment](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<Constants> dispatch;
			const auto frame = Draws::CurrentFrame(a_preparation, a_segment);
			if (!frame || !frame->latch)
				return dispatch;
			dispatch.kernel = batch->program;
			dispatch.latch = frame->latch;
			dispatch.constants.queryCount = static_cast<std::uint32_t>(Draws::NamedUnitsOf(a_preparation, batch->queries));
			dispatch.Groups(::RenderGraph::LinearGroups((dispatch.constants.queryCount + 63) / 64));
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}
