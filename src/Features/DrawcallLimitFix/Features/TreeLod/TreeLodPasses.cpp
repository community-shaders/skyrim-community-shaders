#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/LinearDispatch.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>
#include <rhi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	/**
	 * @brief Tree LOD's cull in the depth segment's two phases. Phase 1 tests every instance against the frustum and last frame's HZB.
	 * Phase 2 retests phase 1's occluded instances against this frame's HZB. a_conditions is the build's.
	 */
	static std::shared_ptr<org::RenderPass> MakeTreeLodCullPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const DCLF::Features::TreeLod::TreeLodTables> a_tables,
		std::uint32_t a_phase, RenderGraphRuntime::Segment a_segment, const GraphConditions& a_conditions)
	{
		using Constants = DCLF::Features::TreeLod::TreeLodCullConstants;
		org::services::DispatchPassDesc<Constants> desc;
		desc.declare = [resources = a_resources, tables = a_tables](org::PassBuilder& a_builder, auto& a_views) {
			a_views.Bind(&Constants::shapesIndex, a_builder.ShaderResource(*tables->shapes).View());
			a_views.Bind(&Constants::instancesIndex, a_builder.ShaderResource(*tables->instances).View());
			a_views.Bind(&Constants::drawIndex, a_builder.ShaderResource(tables->draw).View());
			a_views.Bind(&Constants::visibleIndex, a_builder.UnorderedAccess(*tables->visible).View());
			if (resources->hzb)
				a_views.Bind(&Constants::hzbIndex, a_builder.ShaderResource(resources->hzb).View());
		};
		desc.prepare = [resources = std::move(a_resources), tables = std::move(a_tables), a_phase, a_segment, conditions = a_conditions](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<Constants> dispatch;
			const auto frame = CurrentFrame(a_preparation, a_segment);
			const std::uint64_t shapes = std::min({ NamedUnitsOf(a_preparation, tables->shapes), NamedUnitsOf(a_preparation, tables->instances),
				NamedUnitsOf(a_preparation, tables->visible) });
			if (!shapes || !frame || !frame->latch)
				return dispatch;
			dispatch.kernel = tables->cull;
			dispatch.latch = frame->latch;
			auto& constants = dispatch.constants;
			constants.phase = a_phase;
			const std::uint64_t records = shapes * DCLF::TreeInstances::kMaxGroupInstances;
			constants.retestOffset = static_cast<std::uint32_t>(sizeof(DCLF::TreeInstances::VisibleHeader) + records * sizeof(std::uint32_t));
			if (Draws::OcclusionTested(conditions, *resources, *frame)) {
				constants.hzbSizePacked = (resources->hzbWidth & 0xFFFF) | (resources->hzbHeight << 16);
				constants.hzbMips = resources->hzbMips;
			} else {
				dispatch.LeaveOut(&Constants::hzbIndex);
			}
			// Dispatched for full capacity; the shader stops at the real counts.
			dispatch.Groups(::RenderGraph::LinearGroups(
				static_cast<std::uint32_t>((records + DCLF::Features::TreeLod::kTreeLodCullGroup - 1) / DCLF::Features::TreeLod::kTreeLodCullGroup)));
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}

namespace DCLF::Features::TreeLod
{
	namespace
	{
		std::shared_ptr<const void> CullSetup(const Api::PassSetup& a_setup)
		{
			return SharedTablesOf(a_setup.scene);
		}

		// No tree LOD in an interior: its passes are left out. Phase 2's retest only runs with the HZB rebuilt this frame.
		template <std::uint32_t Phase>
		std::shared_ptr<org::RenderPass> MakeCull(const Api::PassContext& a_context)
		{
			if (a_context.Interior() || (Phase == 2 && !a_context.PhaseTwo()))
				return nullptr;
			return Draws::MakeTreeLodCullPass(a_context.Main(), a_context.State<TreeLodTables>(), Phase, a_context.segment, a_context.Conditions());
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "tree-lod.cull", .passName = "cs.dclf.z.tree-lod-cull", .make = &MakeCull<1>, .setup = &CullSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "tree-lod.cull-phase2", .passName = "cs.dclf.tree-lod-cull-phase2", .make = &MakeCull<2>, .setup = &CullSetup });
	}
}
