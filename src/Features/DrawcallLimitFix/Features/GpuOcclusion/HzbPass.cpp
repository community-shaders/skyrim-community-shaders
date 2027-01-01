// Rebuilds the main view's depth pyramid from the main depth, with OMS's HZB pass. Core's two-phase occlusion test reads it
// (Api/DepthPyramid.h).

#include "Features/DrawcallLimitFix/Features/FeatureList.h"
#include "SceneRenderer/Extensions/DepthPyramid.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <ORGModuleServices/Passes/HzbPass.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/PixelBuffer.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::GpuOcclusion
{
	namespace
	{
		// The HZB holds raw NDC depth. Skyrim's z_ndc = A - B/w grows with distance and the test only compares order, so
		// linearising would add a step that can go wrong for no gain. Each level keeps the maximum, the farthest surface under it, so
		// a footprint with some sky never culls. Padding loads as 0, the maximum's identity, so a coarse texel across the image's
		// edge holds the farthest surface of its part inside. HzbTest.hlsli's tests stop at the image's last texel.
		constexpr float kHzbPadding = 0.0f;

		const SetupPrograms::Compute kHzbProgram{ "DCLF HZB",
			[] { return ComputeProgram::Desc{ .source = org::services::kHzbShader, .constantWords = org::services::kHzbConstantWords }; } };

		// The first-person depth comes later, which only means fewer occluders.
		std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext& a_context)
		{
			if (!a_context.PhaseTwo())
				return nullptr;
			const std::shared_ptr<Draws::Resources> resources = a_context.Main();
			const auto segment = a_context.segment;
			org::services::HzbDesc desc{};
			desc.program.kernel = Extensions::DepthPyramidState<ComputeProgram>(a_context);
			desc.program.reduction = org::services::HzbReduction::Max;
			desc.declareDepth = [resources](org::RenderPassBuilder& a_builder) { return a_builder.ShaderResource(resources->nativeDepth).View(); };
			desc.hzb = resources->hzb;
			// The first depth commit zeroes the counter, then each dispatch's last group resets it.
			desc.counter = resources->hzbScratch;
			desc.layout = { resources->hzbWidth, resources->hzbHeight, resources->hzbMips };
			desc.farValue = kHzbPadding;
			// The frame's render size. The depth image can be larger than the viewport.
			desc.source = [resources, segment](const org::PassPrepareContext& a_preparation) -> org::services::HzbSource {
				const auto frame = Draws::CurrentFrame(a_preparation, segment);
				if (!frame)
					return {};
				return { frame->width ? frame->width : resources->width, frame->height ? frame->height : resources->height };
			};
			desc.revision = [segment](std::vector<std::uint64_t>& a_out) { a_out.push_back(static_cast<std::uint64_t>(segment)); };
			return org::services::MakeHzbPass(std::move(desc));
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterPass({ .key = "gpu-occlusion.hzb", .passName = "cs.dclf.hzb", .make = &MakePass });
		}
	}

	Api::Feature Feature()
	{
		return { "gpu-occlusion", &Install };
	}
}

std::shared_ptr<const void> SceneRenderer::Api::SetUpDepthPyramid()
{
	return DCLF::Features::GpuOcclusion::kHzbProgram.Get();
}
