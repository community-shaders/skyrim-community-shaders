// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGNewFeature.h"

#include "Features/NewFeature.h"
#include "Globals.h"
#include "Utils/Game.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <Render/LatchBlock.h>

namespace
{
	// Also named at the PostComposite step in RenderGraph/Frame/RecipeTable.h.
	constexpr const char* kClientId = "cs.new-feature";
	constexpr const char* kShader = "NewFeature/SaturationCS.hlsl";
	constexpr std::uint32_t kDispatchEntry = 0;

	// SaturationCS.hlsl's push block, in NEW_FEATURE_RESOURCES order.
	struct SaturationBlock
	{
		ShaderBindings::Handle mainColor;
		ShaderBindings::Latch constants;
	};

	// Mirrors SaturationConstants in SaturationCS.hlsl.
	struct SaturationConstants
	{
		float saturation = 1.0f;
	};

	/** @brief What the registration depends on. Nothing here: a setting that picks other passes or programs would be a member. */
	struct ClientKey
	{
		bool operator==(const ClientKey&) const = default;
	};
}

struct ORGNewFeature::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	std::shared_ptr<org::LatchBlock> latch;      // the values a run reads
	std::shared_ptr<RenderGraph::RunGate> gate;  // the thread groups a run dispatches
	RenderGraph::Frame::DeclaredClient client;

	/** @brief Fills in the registration. The passes are recorded once and replayed, so nothing here may depend on the frame. */
	bool MakeClient(FrameAnchors::ClientDesc& a_client) const
	{
		using namespace RenderGraph::AnchorPasses;
		const auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));

		Builder builder(FrameAnchors::Anchor::PostComposite, kClientId, 0, latch, gate);
		builder.Add(Dispatch{ .name = "saturation",
			.program = program.Get(),
			.bindings = { Bind::Uav(main), Bind::Latch(0) },
			.gate = kDispatchEntry });

		a_client.id = kClientId;
		a_client.passes = builder.TakeOrFatal(ORGNewFeature::kName);
		a_client.gates = { gate };
		// Adopted is the value of the frame being drawn. The plain setting may already be the next frame's.
		a_client.active = [] { return globals::features::newFeature.settings.Enabled.Adopted(); };
		a_client.commit = [latch = latch, gate = gate](const FrameAnchors::Point&) {
			const SaturationConstants constants{ .saturation = globals::features::newFeature.settings.Saturation.Adopted() };
			latch->WriteValue(RenderGraph::RunGate::Current(), 0, constants);
			const auto groups = Util::RenderDispatchCount();
			gate->OpenDispatch(kDispatchEntry, groups.x, groups.y, 1);
		};
		return true;
	}
};

bool ORGNewFeature::Setup()
{
	if (!BeginSetup())
		return IsActive();
	auto state = std::make_unique<Impl>();
	state->program = RenderGraph::Programs::Queue("NewFeature",
		ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<SaturationBlock>() });
	state->latch = RenderGraph::MakeLatch("cs.new-feature.latch", sizeof(SaturationConstants));
	state->gate = RenderGraph::RunGate::Create("cs.new-feature.dispatch", 1);

	using namespace RenderGraph::Frame;
	state->client = DeclareClient<ClientKey>(
		kClientId, DependsOn(),
		[](const Inputs&) -> std::optional<ClientKey> { return ClientKey{}; },
		[made = state.get()](const ClientKey&, FrameAnchors::ClientDesc& a_client) { return made->MakeClient(a_client); });
	impl = std::move(state);
	return true;
}

// After Impl's definition: Clang instantiates unique_ptr<Impl>'s deleter where these are defined.
ORGNewFeature::ORGNewFeature() = default;
ORGNewFeature::~ORGNewFeature() = default;
