// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "NewFeaturePasses.h"

#include "Features/NewFeature.h"
#include "Globals.h"
#include "Utils/Game.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ProgramService.h"

namespace
{
#include "NewFeature/SaturationConstants.hlsli"

	// Also named at the PostComposite step in RenderGraph/Frame/RecipeTable.h.
	constexpr const char* kClientId = "cs.new-feature";
}

struct NewFeaturePasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	RenderGraph::Frame::DeclaredClient client;

	/** @brief Lists the passes. It does not run every frame: what changes with the frame belongs in a pass's prepare. */
	bool MakeClient(FrameAnchors::ClientDesc& a_client) const
	{
		using namespace RenderGraph::AnchorPasses;
		const auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));

		Builder builder(FrameAnchors::Anchor::PostComposite, kClientId);
		builder.Add(Dispatch{ .name = "saturation",
			.program = program.Get(),
			// In the order of the shader's NEW_FEATURE_RESOURCES.
			.bindings = { Bind::Uav(main), Bind::Constants<SaturationConstants>() },
			// Every frame the client is active. Adopted is the value of the frame being drawn. The plain setting may already be the next
			// frame's.
			.prepare = [](Run<SaturationConstants>& a_run) {
				a_run.Dispatch({ .Saturation = globals::features::newFeature.settings.Saturation.Adopted() }, Util::RenderDispatchCount());
			} });

		a_client.active = [] { return globals::features::newFeature.settings.Enabled.Adopted(); };
		builder.Finish(a_client);
		return true;
	}
};

bool NewFeaturePasses::Setup()
{
	if (!BeginSetup())
		return IsActive();
	auto state = std::make_unique<Impl>();
	state->program = RenderGraph::Programs::Queue("NewFeature",
		// One word for each entry of the shader's list.
		ComputeProgram::Desc{ .source = "NewFeature/SaturationCS.hlsl", .constantWords = 2 });
	state->client = RenderGraph::Frame::DeclareClient(
		kClientId, [made = state.get()](FrameAnchors::ClientDesc& a_client) { return made->MakeClient(a_client); });
	impl = std::move(state);
	return true;
}

// After Impl's definition: Clang instantiates unique_ptr<Impl>'s deleter where these are defined.
NewFeaturePasses::NewFeaturePasses() = default;
NewFeaturePasses::~NewFeaturePasses() = default;
