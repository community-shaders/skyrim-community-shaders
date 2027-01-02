#include "ScreenSpaceShadowsPasses.h"
#include "RenderGraph/Fatal.h"

#include "Features/ScreenSpaceShadows.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "SceneDepth.h"
#include "Utils/Game.h"

#include <optional>
#include <string>
#include <utility>

namespace
{
	constexpr const char* kClientId = "cs.screen-space-shadows";

	// In RAYMARCH_RESOURCES order.
	struct RaymarchBlock
	{
		ShaderBindings::Handle depthTexture, outputTexture, pointBorderSampler, perFrame;
	};

	/** @brief The sample count a revision's values give: the multiplier at the revision's render size. */
	std::uint32_t SampleCountFor(const RenderGraph::Frame::Inputs& a_in)
	{
		const auto render = a_in.Get(RenderGraph::Frame::Vars::RenderSize());
		return ScreenSpaceShadows::ScaleSampleCount(a_in.Get(globals::features::screenSpaceShadows.bendSettings.SampleCount),
			float2{ static_cast<float>(render.width), static_cast<float>(render.height) });
	}

	/** @brief A disabled feature keeps the clear, since readers Load t45 by pixel. */
	struct Shape
	{
		std::shared_ptr<const ComputeProgram> program;  // null while disabled: no raymarch
		RenderGraph::AnchorPasses::Bind depth;

		bool operator==(const Shape&) const = default;
	};

	/** @brief Made at setup and kept. */
	struct Fixed
	{
		RenderGraph::Frame::DeclaredTexture2D output;
		org::OwnedDescriptorBinding sampler;
	};

	/** @brief The registration for a new shape, when a revision starts. */
	bool MakeClient(const std::shared_ptr<const Fixed>& a_fixed, const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, 100);
		builder.Add(Clear{ .name = "clear",
			.target = TextureOf(*a_fixed->output),
			.value = { 1.0f, 1.0f, 1.0f, 1.0f },
			.prepare = [](ClearRun& a_run) { a_run.Clear(); } });
		// Bend's dispatches write separate pixels, so they need no barrier between them.
		if (a_shape.program)
			builder.Add(Dispatch{ .name = "raymarch",
				.program = a_shape.program,
				.bindings = { a_shape.depth, Bind::Uav(*a_fixed->output),
					Bind::Handle(a_fixed->sampler.Index()), Bind::Constants<ScreenSpaceShadows::RaymarchConstants>() },
				.steps = ScreenSpaceShadows::Dispatches::kMax,
				.prepare = [](Run<ScreenSpaceShadows::RaymarchConstants>& a_run) {
					if (!ScreenSpaceShadows::SunShadowsRead())
						return;
					// The output and the dispatches cover the render size.
					const auto dispatches = globals::features::screenSpaceShadows.BuildDispatches();
					for (std::uint32_t i = 0; i < dispatches.count; ++i) {
						const auto& groups = dispatches.groups[i];
						a_run.Dispatch(dispatches.constants[i], { groups[0], groups[1], groups[2] });
					}
				} });
		builder.Finish(a_client);
		logger::info("[ORG] Screen Space Shadows: a client for the next revision ({})", a_shape.program ? "on" : "off, clear only");
		return true;
	}
}

struct ScreenSpaceShadowsPasses::Impl
{
	RenderGraph::Frame::DeclaredProgram<ComputeProgram> program;
	RenderGraph::Frame::DeclaredClient client;
};

ScreenSpaceShadowsPasses::ScreenSpaceShadowsPasses() = default;
ScreenSpaceShadowsPasses::~ScreenSpaceShadowsPasses() = default;

void ScreenSpaceShadowsPasses::Setup()
try {
	if (!BeginSetup())
		return;
	using namespace RenderGraph::Frame;
	const auto& bend = globals::features::screenSpaceShadows.bendSettings;
	auto fixed = std::make_shared<Fixed>();
	// Point, border white, since beyond the screen is far depth with no shadow.
	fixed->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::PointBorderWhite);
	// Visibility for front faces, and the reversed depth offset's for back faces, which transmission reads.
	// Published, so never aliased. Readers Load it by pixel, and Bend's dispatches write only inside the render size.
	fixed->output = DeclareTexture2D(std::string(kShadowTextureId),
		RenderSized(CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R8G8_UNORM, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	auto made = std::make_unique<Impl>();
	// Built on the programs lane, before the revision that needs them starts.
	made->program = DeclareProgram(
		"ScreenSpaceShadows::Raymarch", DependsOn(Vars::RenderSize(), bend.SampleCount), [](const Inputs& a_in) { return SampleCountFor(a_in); },
		[terrainBlending = globals::features::terrainBlending.loaded](const std::uint32_t& a_sampleCount) {
			ComputeProgram::Desc desc{ .source = "ScreenSpaceShadows/RaymarchCS.hlsl",
				.constantWords = ShaderBindings::Words<RaymarchBlock>(),
				.defines = { { L"SAMPLE_COUNT", std::to_wstring(a_sampleCount) } } };
			// The depth texture's HLSL type follows Terrain Blending.
			if (terrainBlending)
				desc.defines.push_back({ L"TERRAIN_BLENDING", L"" });
			return RenderGraph::Programs::Load(desc);
		});
	made->client = DeclareClient<Shape>(
		kClientId, SceneDepth::PrepassDependencies(DependsOn(bend.Enable, bend.SampleCount, Vars::RenderSize())),
		[self = made.get()](const Inputs& a_in) -> std::optional<Shape> {
			Shape shape;
			if (a_in.Get(globals::features::screenSpaceShadows.bendSettings.Enable))
				shape.program = self->program.For(a_in);
			shape.depth = SceneDepth::PrepassBind(a_in);
			return shape;
		},
		[fixed](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) { return MakeClient(fixed, a_shape, a_client); });
	PublishedResources::Publish(*fixed->output);
	impl = std::move(made);
	logger::info(
		"[ORG] Screen Space Shadows runs on the render graph ({} samples); its texture, program and client follow "
		"the frame revisions",
		SampleCountFor(Inputs(nullptr)));
} catch (const std::exception& e) {
	Fatal(std::format("its setup threw ({})", e.what()));
}
