#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/LinearDispatch.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>

#include <algorithm>
#include <cstdint>
#include <memory>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			return SharedSceneOf(a_setup.scene);
		}

		/**
		 * @brief Writes this frame's wind buffer, which next frame's draws read, on the compute queue in the depth epoch. Nothing this frame
		 * reads it, so it overlaps the raster work and readers need not declare it.
		 */
		std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext& a_context)
		{
			std::shared_ptr<const TreeWindScene> scene = a_context.State<TreeWindScene>();
			org::services::DispatchPassDesc<TreeWindConstants> desc;
			desc.queue = Draws::AsyncComputeQueue();
			desc.declare = [scene](org::PassBuilder& a_builder, auto& a_views) {
				a_views.Bind(&TreeWindConstants::frameIndex, a_builder.ShaderResource(scene->treeFrameBuffer).View());
				a_views.Bind(&TreeWindConstants::clocksIndex, a_builder.UnorderedAccess(*scene->treeClocks).View());
				for (std::uint32_t h = 0; h < 2; ++h)
					a_views.Bind(&TreeWindConstants::windIndices, h, a_builder.UnorderedAccess(*scene->treeWindRows[h]).View());
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadRowSets);
			};
			desc.prepare = [scene](const org::PassPrepareContext& a_preparation) {
				org::services::Dispatch<TreeWindConstants> dispatch;
				dispatch.kernel = scene->treeWind;
				const std::uint64_t trees = std::min({ Draws::NamedUnitsOf(a_preparation, scene->treeClocks),
					Draws::NamedUnitsOf(a_preparation, scene->treeWindRows[0]), Draws::NamedUnitsOf(a_preparation, scene->treeWindRows[1]) });
				dispatch.Groups(::RenderGraph::LinearGroups(static_cast<std::uint32_t>((trees + 1 + kTreeWindGroup - 1) / kTreeWindGroup)));
				return dispatch;
			};
			return org::services::MakeDispatchPass(std::move(desc));
		}
	}

	void RegisterPass(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "tree-wind.next-frame", .passName = "cs.dclf.z.tree-wind", .queue = Api::PassQueue::Compute, .make = &MakePass, .setup = &Setup, .cpuPipeline = true });
	}
}
