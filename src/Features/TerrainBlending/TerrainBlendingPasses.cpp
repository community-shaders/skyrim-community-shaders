
#include "Features/TerrainBlending/TerrainBlendingPasses.h"

#include "Features/ExtendedMaterials.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/Logging.h"

#include <Render/PassBuilders.h>

#include <utility>

TerrainBlendingPasses::TerrainBlendingPasses() = default;
TerrainBlendingPasses::~TerrainBlendingPasses() = default;

namespace
{
	constexpr const char* kClientId = "cs.terrain-blending";
	constexpr const char* kShader = "TerrainBlending/DepthBlend.hlsl";
	constexpr const char* kClearClientId = "cs.terrain-blending.terrain-depth-clear";
	// DepthBlend.hlsl's numthreads.
	constexpr std::uint32_t kGroupSize = 8;

	// DepthBlend.hlsl's resources, in list order.
	struct DepthBlendBlock
	{
		ShaderBindings::Handle blendedDepth, blendedDepth16, mask, mainDepth, terrainDepth;
	};
}

struct TerrainBlendingPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	RenderGraph::Frame::DeclaredTexture2D terrainDepth, blendedDepth, blendedDepth16, mask;
	RenderGraph::Frame::DeclaredClient clearClient, client;
	// Why a frame blended nothing, each reason logged once.
	Util::ReasonLog lagReasons{ "[ORG] Terrain Blending" };
};

namespace
{
	using Impl = TerrainBlendingPasses::Impl;
	using namespace RenderGraph::AnchorPasses;

	void MakeClearClient(const std::shared_ptr<Impl>& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		const auto depth = TextureOf(*a_impl->terrainDepth);
		Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClearClientId, -100);
		builder.Add(Custom{ .name = "clear",
			.kind = FrameAnchors::PassKind::Render,
			.declare = [depth](org::PassBuilder& a_pass) { return a_pass.DepthReadWrite(depth).View(); },
			.prepare = [](RecordRun<>& a_run) {
				// The depth pass, later in this frame, takes the same adopted values.
				if (globals::features::terrainBlending.BlendsDepth())
					a_run.Record(); },
			.record = [format = depth.Format()](const org::DeclaredViewToken& a_depth, const FrameAnchors::Texture::Size& a_size, org::PassRecordContext& a_recording) {
				rhi::DepthAttachment attachment{};
				attachment.dsv = a_recording.View(a_depth);
				attachment.resource = a_recording.Resolve(a_depth).GetHandle();
				attachment.depthLoad = rhi::LoadOp::Clear;
				attachment.depthStore = rhi::StoreOp::Store;
				attachment.stencilLoad = rhi::LoadOp::Load;
				attachment.stencilStore = rhi::StoreOp::Store;
				attachment.clear.type = rhi::ClearValueType::DepthStencil;
				attachment.clear.format = format;
				attachment.clear.depthStencil = { 1.0f, 0 };
				rhi::PassBeginInfo begin{};
				begin.depth = &attachment;
				begin.width = a_size.width;
				begin.height = a_size.height;
				begin.debugName = "TerrainBlending::ClearDepth";
				auto& commands = a_recording.Commands();
				commands.BeginPass(begin);
				commands.EndPass(); },
			.kept = true,
			.sized = { depth } });
		builder.Finish(a_client);
	}

	void MakeBlendClient(const std::shared_ptr<Impl>& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		const auto mainDepth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
		if (!mainDepth)
			RenderGraph::Fatal(TerrainBlendingPasses::kName, "the main depth cannot be imported into the render graph");
		Builder builder(FrameAnchors::Anchor::DepthDone, kClientId);
		builder.Add(Dispatch{ .name = "depth-blend",
			.program = a_impl->program.Get(),
			.bindings = { Bind::Uav(*a_impl->blendedDepth), Bind::Uav(*a_impl->blendedDepth16), Bind::Uav(*a_impl->mask), Bind::Srv(mainDepth),
				Bind::Srv(*a_impl->terrainDepth) },
			// DepthBlend skips threads past the edge, and pixels outside a dynamic-resolution viewport are never read.
			.prepare = [current = a_impl](Run<>& a_run) {
				const auto extent = RenderGraph::Frame::Revision::Adopted().Extent(current->blendedDepth);
				a_run.Dispatch({ Util::DivideRoundUp(extent[0], kGroupSize), Util::DivideRoundUp(extent[1], kGroupSize) });
			} });
		builder.Finish(a_client);
	}
}

FrameAnchors::Texture TerrainBlendingPasses::TerrainDepthGraph() const
{
	return IsActive() ? RenderGraph::AnchorPasses::TextureOf(*impl->terrainDepth) : FrameAnchors::Texture();
}

void TerrainBlendingPasses::Setup(const D3D11_TEXTURE2D_DESC& a_mainDepth)
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	using namespace RenderGraph::Frame;
	// All have the main depth's size, since the blend reads both depths at the same texels, and the near terrain draws use the main
	// depth's render area.
	const auto declare = [](std::string_view a_id, const D3D11_TEXTURE2D_DESC& a_desc) {
		auto texture = DeclareTexture2D(std::string(a_id), RenderSized(a_desc), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::None });
		PublishedResources::Publish(*texture);
		return texture;
	};
	D3D11_TEXTURE2D_DESC depth = a_mainDepth;
	depth.MipLevels = 1;
	depth.ArraySize = 1;
	depth.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
	depth.MiscFlags = 0;
	next->terrainDepth = declare(kTerrainDepthId, depth);
	const auto output = [](DXGI_FORMAT a_format) {
		return D3D11_TEXTURE2D_DESC{ .MipLevels = 1,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	};
	next->blendedDepth = declare(kBlendedDepthId, output(DXGI_FORMAT_R32_FLOAT));
	next->blendedDepth16 = declare(kBlendedDepth16Id, output(DXGI_FORMAT_R16_UNORM));
	next->mask = declare(kMaskId, output(DXGI_FORMAT_R32_FLOAT));
	next->program = RenderGraph::Programs::Queue("TerrainBlending",
		ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<DepthBlendBlock>() });

	// Both are registered whatever Enabled is, so a switch of it never leaves a frame without them.
	const auto client = [weak = std::weak_ptr(next)](const char* a_id, void (*a_make)(const std::shared_ptr<Impl>&, FrameAnchors::ClientDesc&)) {
		return DeclareClient(a_id, [weak, a_make](FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			if (state)
				a_make(state, a_client);
			return state != nullptr;
		});
	};
	next->clearClient = client(kClearClientId, &MakeClearClient);
	next->client = client(kClientId, &MakeBlendClient);
	impl = std::move(next);
	logger::info("[ORG] Terrain Blending: the terrain depth ({}x{}) and the depth blend run on the render graph and follow the world's size", impl->terrainDepth->Desc().Width,
		impl->terrainDepth->Desc().Height);
}

bool TerrainBlendingPasses::BlendsDepthIn(const RenderGraph::Frame::Inputs& a_in)
{
	const auto& terrainBlending = globals::features::terrainBlending;
	return terrainBlending.loaded && a_in.Get(terrainBlending.settings.Enabled) && !globals::features::extendedMaterials.TerrainVTActiveIn(a_in);
}

void TerrainBlendingPasses::Blend()
{
	if (!Holds())
		return;
	ZoneScopedN("Terrain Blending - Blend Prepass Depths");
	const auto place = FrameAnchors::Place(kClientId, FrameAnchors::Anchor::DepthDone);
	if (!place.draws) {
		// The client is registered from setup's build, so only a stage that runs an older schedule lags. One that never will is fatal.
		if (!place.MayLag())
			Fatal(fmt::format("the depth stage will never hold the blend ({})", FrameAnchors::ReasonName(place.reason)));
		impl->lagReasons.Report(fmt::format("this frame blends nothing, and the blended depth keeps the last frame's ({})", FrameAnchors::ReasonName(place.reason)));
	}
	const auto ran = FrameAnchors::Run(FrameAnchors::Anchor::DepthDone);
	// A schedule that lags leaves the run idle. A failed run is fatal.
	if (ran.status == FrameAnchors::RunStatus::Failed || ran.status == FrameAnchors::RunStatus::Refused)
		Fatal(fmt::format("the DepthDone anchor did not run (status {})", static_cast<int>(ran.status)));
}
