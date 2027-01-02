
#include "VolumetricShadowsPasses.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <Render/OwnedDescriptorBinding.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/GloballyIndexedResource.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>

namespace
{
	constexpr const char* kClientId = "cs.volumetric-shadows";
	constexpr const char* kDownsampleShader = "VolumetricShadows/DownsampleShadowCS.hlsl";
	constexpr const char* kBlurShader = "VolumetricShadows/BlurShadowCS.hlsl";
	constexpr std::int32_t kOrder = 100;

	// 512x512 with two mips, mip 0 for cascade 1 and mip 1 for cascade 0.
	constexpr UINT kCopySize = 512;
	constexpr UINT kMips = 2;
	// BlurShadowCS's GROUP_SIZE.
	constexpr UINT kBlurGroup = 128;

	/** @brief A group spans 16 source texels. A 32x reduction gathers twice per thread. */
	std::uint32_t DownsampleGroups(UINT a_sourceWidth, std::uint32_t a_mip)
	{
		const UINT outputSize = kCopySize >> a_mip;
		return a_sourceWidth / 16 / (std::max)(a_sourceWidth / outputSize / 16, 1u);
	}

	D3D11_TEXTURE2D_DESC CopyDesc()
	{
		return CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R16G16_UNORM, kCopySize, kCopySize, 1, kMips, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	}
}

struct VolumetricShadowsPasses::Impl
{
	std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kMips> downsample;  // by mip
	RenderGraph::Programs::Fixed<ComputeProgram> blurHorizontal, blurVertical;
	org::OwnedDescriptorBinding sampler;
	RenderGraph::Frame::DeclaredTexture2D shadowCopy;     // draws read it at t18
	std::unique_ptr<GraphResources::Texture2D> blurTemp;  // transient
	RenderGraph::Frame::DeclaredClient client;

	bool MakeClient(std::uint32_t a_sourceWidth, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		const auto cascades = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM));
		const auto volumetric = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM));
		if (!cascades || !volumetric)
			Fatal("the engine's shadow maps could not be imported");
		Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClientId, kOrder);
		for (std::uint32_t mip = 0; mip < kMips; ++mip) {
			const std::uint32_t groups = DownsampleGroups(a_sourceWidth, mip);
			// One cascade into its mip, with the volumetric copy's depth folded in. Both are read as arrays.
			builder.Add(Dispatch{ .name = fmt::format("downsample-mip{}", mip),
				.program = downsample[mip].Get(),
				.bindings = { Bind::SrvArray(cascades), Bind::SrvArray(volumetric), Bind::Uav(*shadowCopy, mip), Bind::Handle(sampler.Index()) },
				.groups = { groups, groups, 1 } });
			// The 11x11 blur on the mip, through the temporary. A group is a line of kBlurGroup texels along the blur.
			const std::uint32_t size = kCopySize >> mip, lines = Util::DivideRoundUp(size, kBlurGroup);
			builder.Add(Dispatch{ .name = fmt::format("blur-h-mip{}", mip),
				.program = blurHorizontal.Get(),
				.bindings = { Bind::Srv(*shadowCopy, mip), Bind::Uav(*blurTemp, mip) },
				.groups = { lines, size, 1 } });
			builder.Add(Dispatch{ .name = fmt::format("blur-v-mip{}", mip),
				.program = blurVertical.Get(),
				.bindings = { Bind::Srv(*blurTemp, mip), Bind::Uav(*shadowCopy, mip) },
				.groups = { size, lines, 1 } });
		}
		// Without this frame's cascades there is nothing to copy, and no draw reads the copy.
		a_client.active = [] { return Deferred::Sun().map; };
		// Read at frame start.
		a_client.declared = [] { return globals::state->HasDirectionalShadows(); };
		builder.Finish(a_client);
		logger::info("[ORG] Volumetric Shadows: a client for the next revision (cascades {} wide)", a_sourceWidth);
		return true;
	}
};

VolumetricShadowsPasses::VolumetricShadowsPasses() = default;
VolumetricShadowsPasses::~VolumetricShadowsPasses() = default;

void VolumetricShadowsPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	for (std::uint32_t mip = 0; mip < kMips; ++mip)
		state->downsample[mip] = RenderGraph::Programs::Queue("VolumetricShadows",
			ComputeProgram::Desc{ .source = kDownsampleShader,
				.constantWords = 4,
				.defines = { { mip ? L"DOWNSAMPLE_SHADOW_MIP1" : L"DOWNSAMPLE_SHADOW_MIP0", L"1" } } });
	state->blurHorizontal = RenderGraph::Programs::Queue("VolumetricShadows",
		ComputeProgram::Desc{ .source = kBlurShader, .constantWords = 2, .defines = { { L"BLUR_HORIZONTAL", L"1" } } });
	state->blurVertical = RenderGraph::Programs::Queue("VolumetricShadows",
		ComputeProgram::Desc{ .source = kBlurShader, .constantWords = 2, .defines = { { L"BLUR_VERTICAL", L"1" } } });
	state->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	// Read in later frames too, since reflections draw before this frame's copy.
	state->shadowCopy = RenderGraph::Frame::DeclareTexture2D(std::string(kShadowCopyId), RenderGraph::Frame::Dependencies{}, [](const RenderGraph::Frame::Inputs&) { return CopyDesc(); }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .birth = RenderGraph::Frame::Birth::Zero() });
	state->blurTemp = std::make_unique<GraphResources::Texture2D>(CopyDesc(), "VolumetricShadows::ShadowBlurTemp", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	// No client before the engine made its shadow maps.
	state->client = RenderGraph::Frame::DeclareClient<std::uint32_t>(
		kClientId, RenderGraph::Frame::DependsOn(RenderGraph::Frame::Vars::ShadowCascades()),
		[](const RenderGraph::Frame::Inputs& a_values) -> std::optional<std::uint32_t> {
			const auto width = a_values.Get(RenderGraph::Frame::Vars::ShadowCascades()).size.width;
			return width ? std::optional(width) : std::nullopt;
		},
		[impl = state.get()](const std::uint32_t& a_sourceWidth, FrameAnchors::ClientDesc& a_client) { return impl->MakeClient(a_sourceWidth, a_client); });
	PublishedResources::Publish(*state->shadowCopy);
	impl = std::move(state);
	logger::info(
		"[ORG] Volumetric Shadows runs on the render graph at EarlyPrepass (temporary aliasable {}); its client follows the "
		"frame revisions",
		impl->blurTemp->Aliasable());
}
