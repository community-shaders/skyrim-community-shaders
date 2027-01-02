
#include "LocalContactShadows.h"

#include "Features/LightLimitFix.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "SceneDepth.h"
#include "Utils/Game.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"

#include <optional>
#include <utility>

namespace
{
	constexpr const char* kClientId = "cs.screen-space-shadows.local-contact";
	constexpr const char* kShader = "ScreenSpaceShadows/LocalContactCS.hlsl";
	constexpr std::int32_t kOrder = 110;

	// LOCAL_CONTACT_RESOURCES
	struct Block
	{
		SharedConstants::Handles shared;
		ShaderBindings::Latch constants;
		ShaderBindings::Handle sceneDepth, traceTexture, output;
	};

	using RenderGraph::Frame::Inputs;

	/** @brief Occlusion and view depth. Its size is the declaration's. */
	constexpr D3D11_TEXTURE2D_DESC kStorage{ .Width = 1,
		.Height = 1,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16_FLOAT,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };

	bool Traced(const Inputs& a_in)
	{
		return globals::features::lightLimitFix.loaded && a_in.Get(globals::features::screenSpaceShadows.localContact.LocalContactEnable);
	}

	/** @brief Made at setup and kept. */
	struct Fixed
	{
		RenderGraph::Programs::Fixed<ComputeProgram> trace, blur;
		RenderGraph::Frame::DeclaredTexture2D result, traced;
	};

	struct Frame
	{
		ScreenSpaceShadows::LocalContactData data{};
		std::uint32_t width = 0, height = 0;  // half the render size
	};

	/** @brief Without a light the passes still write, so the result reads as unoccluded. */
	Frame FrameNow()
	{
		const auto size = Util::RenderSize();
		Frame frame{ .width = (static_cast<std::uint32_t>(size.x) + 1) / 2, .height = (static_cast<std::uint32_t>(size.y) + 1) / 2 };
		auto& shadows = globals::features::screenSpaceShadows;
		shadows.GatherContactLights(frame.data);
		auto& constants = frame.data.constants;
		constants.FullSize = size;
		constants.OutputSize = float2{ static_cast<float>(frame.width), static_cast<float>(frame.height) };
		constants.Strength = shadows.localContact.LocalContactStrength.Adopted();
		return frame;
	}

	/** @brief The registration for a new scene depth, when a revision starts. */
	bool MakeClient(const std::shared_ptr<const Fixed>& a_fixed, const RenderGraph::AnchorPasses::Bind& a_depth, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, kOrder);
		const auto frame = builder.EachRun(&FrameNow);
		builder.Add(Dispatch{ .name = "trace",
			.program = a_fixed->trace.Get(),
			.bindings = { Bind::Shared(), Bind::Latch<ScreenSpaceShadows::LocalContactData>(), a_depth, Bind::Unused(), Bind::Uav(*a_fixed->traced) },
			.prepare = [frame](Run<ScreenSpaceShadows::LocalContactData>& a_run) {
				a_run.Dispatch(frame->data, { ((frame->width + 1) / 2 + 7) / 8, ((frame->height + 1) / 2 + 7) / 8 });
			} });
		builder.Add(Dispatch{ .name = "blur",
			.program = a_fixed->blur.Get(),
			.bindings = { Bind::Shared(), Bind::Latch<ScreenSpaceShadows::LocalContactData>(), a_depth, Bind::Srv(*a_fixed->traced), Bind::Uav(*a_fixed->result) },
			.prepare = [frame](Run<ScreenSpaceShadows::LocalContactData>& a_run) {
				a_run.Dispatch(frame->data, { (frame->width + 7) / 8, (frame->height + 7) / 8 });
			} });

		builder.Finish(a_client);
		logger::info("[ORG] Local contact shadows: a client for the next revision");
		return true;
	}
}

struct LocalContactShadows::Impl
{
	std::shared_ptr<const Fixed> fixed;
	RenderGraph::Frame::DeclaredClient client;
};

LocalContactShadows::LocalContactShadows() = default;
LocalContactShadows::~LocalContactShadows() = default;

void LocalContactShadows::Setup()
{
	if (!BeginSetup())
		return;
	using namespace RenderGraph::Frame;
	const auto& enable = globals::features::screenSpaceShadows.localContact.LocalContactEnable;
	auto fixed = std::make_shared<Fixed>();

	const auto queue = [](const wchar_t* a_define) {
		ComputeProgram::Desc desc{ .source = kShader, .entry = L"main", .constantWords = ShaderBindings::Words<Block>() };
		// The depth texture's HLSL type follows Terrain Blending.
		if (globals::features::terrainBlending.loaded)
			desc.defines.emplace_back(L"TERRAIN_BLENDING", L"");
		if (a_define)
			desc.defines.emplace_back(a_define, L"");
		return RenderGraph::Programs::Queue("ScreenSpaceShadows", std::move(desc));
	};
	fixed->trace = queue(nullptr);
	fixed->blur = queue(L"BLUR");

	// Written whole every frame, but published, and only a texture that never shares memory can be.
	fixed->result = DeclareTexture2D(std::string(kTextureId), RenderSized(kStorage, 2),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::None }, ExistsWhen(DependsOn(enable), &Traced));
	fixed->traced = DeclareTexture2D("ScreenSpaceShadows::LocalContactTrace", RenderSized(kStorage, 4), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient },
		ExistsWhen(DependsOn(enable), &Traced));
	PublishedResources::Publish(*fixed->result);

	auto made = std::make_unique<Impl>();
	made->fixed = fixed;
	made->client = DeclareClient<RenderGraph::AnchorPasses::Bind>(
		kClientId, SceneDepth::PrepassDependencies(DependsOn(enable)),
		[](const Inputs& a_in) -> std::optional<RenderGraph::AnchorPasses::Bind> {
			if (!Traced(a_in))
				return std::nullopt;
			return SceneDepth::PrepassBind(a_in);
		},
		[shared = std::shared_ptr<const Fixed>(fixed)](const RenderGraph::AnchorPasses::Bind& a_depth, FrameAnchors::ClientDesc& a_client) { return MakeClient(shared, a_depth, a_client); });
	impl = std::move(made);
}
