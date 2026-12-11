// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGVolumetricShadows.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/Switches.h"
#include "State.h"

#include <OpenRenderGraph/GraphHost.h>
#include <Render/OwnedDescriptorBinding.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/GloballyIndexedResource.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace
{
	constexpr const char* kClientId = "cs.volumetric-shadows";
	constexpr const char* kDownsampleShader = "VolumetricShadows/DownsampleShadowCS.hlsl";
	constexpr const char* kBlurShader = "VolumetricShadows/BlurShadowCS.hlsl";
	constexpr std::int32_t kOrder = 100;

	// 512x512 with two mips, mip 0 for cascade 1 and mip 1 for cascade 0, as the D3D11 path makes it.
	constexpr UINT kCopySize = 512;
	constexpr UINT kMips = 2;
	// BlurShadowCS's GROUP_SIZE.
	constexpr UINT kBlurGroup = 128;

	// Per mip: downsample, horizontal blur, vertical blur. The commit opens them all.
	constexpr std::uint32_t DownsampleEntry(std::uint32_t a_mip) { return a_mip * 3; }
	constexpr std::uint32_t BlurEntry(std::uint32_t a_mip, bool a_horizontal) { return a_mip * 3 + (a_horizontal ? 1 : 2); }
	constexpr std::uint32_t kGateEntries = kMips * 3;

	/** @brief A group spans 16 source texels. A 32x reduction gathers twice per thread. */
	std::uint32_t DownsampleGroups(UINT a_sourceWidth, std::uint32_t a_mip)
	{
		const UINT outputSize = kCopySize >> a_mip;
		return a_sourceWidth / 16 / (std::max)(a_sourceWidth / outputSize / 16, 1u);
	}

	/** @brief A line of kBlurGroup texels per group along the blur. */
	std::pair<std::uint32_t, std::uint32_t> BlurGroups(std::uint32_t a_mip, bool a_horizontal)
	{
		const std::uint32_t size = kCopySize >> a_mip;
		const std::uint32_t lines = Util::DivideRoundUp(size, kBlurGroup);
		return { a_horizontal ? lines : size, a_horizontal ? size : lines };
	}

	constexpr auto kCascades = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM);
	constexpr auto kVolumetric = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM);

	// In DOWNSAMPLE_SHADOW_RESOURCES and BLUR_SHADOW_RESOURCES order.
	struct DownsampleBlock
	{
		ShaderBindings::Handle inputTexture, esramShadow, outputTexture, linearSampler;
	};
	struct BlurBlock
	{
		ShaderBindings::Handle inputTexture, outputTexture;
	};

	/**
	* @brief What the client's passes read: the engine's cascades, its volumetric copy and the cascades' width. The engine makes
	* them once a session and raises ShadowCascades then, so the key imports them when a revision carries that change.
	*/
	struct CascadeInputs
	{
		FrameAnchors::Texture cascades;
		FrameAnchors::Texture volumetric;  // null means the cascades are read twice
		UINT sourceWidth = 0;

		bool Complete() const { return cascades && sourceWidth; }
		bool operator==(const CascadeInputs&) const = default;
	};

	/** @brief Made at setup and kept. */
	struct Resources
	{
		std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kMips> downsample;  // by mip
		RenderGraph::Programs::Fixed<ComputeProgram> blurHorizontal;
		RenderGraph::Programs::Fixed<ComputeProgram> blurVertical;
		org::OwnedDescriptorBinding sampler;
		std::unique_ptr<GraphResources::Texture2D> shadowCopy;  // exported, engine draws and DCLF read it at t18
		std::unique_ptr<GraphResources::Texture2D> blurTemp;    // transient
		std::shared_ptr<RenderGraph::RunGate> gate;               // opened by the commit
	};

	D3D11_TEXTURE2D_DESC CopyDesc()
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kCopySize;
		desc.Height = kCopySize;
		desc.MipLevels = kMips;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R16G16_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return desc;
	}

	/** @brief Null unless it exists with a depth SRV. */
	FrameAnchors::Texture ImportShadowMap(std::uint32_t a_depthStencil)
	{
		if (!CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[a_depthStencil].depthSRV)
			return nullptr;
		return FrameAnchors::EngineTexture(FrameAnchors::Depth(a_depthStencil));
	}

	/**
	* @brief The key at a revision's values: the cascades and the volumetric copy, imported now, and the width ShadowCascades
	* carries. Empty inputs (no passes) before the engine made its shadow maps. Fatal when the engine has them and they cannot
	* be imported, since no later event would register the client.
	*/
	CascadeInputs CascadesAt(const RenderGraph::Frame::Inputs& a_values)
	{
		const auto shape = a_values.Get(RenderGraph::Frame::Vars::ShadowCascades());
		CascadeInputs inputs;
		if (!shape.size.width)
			return inputs;
		inputs.cascades = ImportShadowMap(kCascades);
		if (!inputs.cascades)
			RenderGraph::Fatal(ORGVolumetricShadows::kName, "the engine made its cascade shadow map, but it could not be imported");
		inputs.volumetric = ImportShadowMap(kVolumetric);
		inputs.sourceWidth = shape.size.width;
		return inputs;
	}

	/**
	* @brief The registration for a_inputs, when a revision starts. Without the cascades it has no passes, so an epoch never
	* reads a missing map. The group counts come from the width the registration is made for, so the commit and the passes agree.
	*/
	bool MakeClient(const std::shared_ptr<Resources>& a_resources, const CascadeInputs& a_inputs, FrameAnchors::ClientDesc& a_client)
	{
		auto& client = a_client;
		client.id = kClientId;
		const bool complete = a_inputs.Complete();
		using namespace RenderGraph::AnchorPasses;
		Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClientId, kOrder, {}, a_resources->gate);
		if (complete) {
			auto& copy = *a_resources->shadowCopy;
			auto& temp = *a_resources->blurTemp;
			for (std::uint32_t mip = 0; mip < kMips; ++mip) {
				// One cascade into its mip, with the volumetric copy's depth folded in. Both read as the D3D11 path's Texture2DArray view.
				builder.Add(Dispatch{ .name = fmt::format("downsample-mip{}", mip),
					.program = a_resources->downsample[mip].Get(),
					.bindings = { Bind::SrvArray(a_inputs.cascades), Bind::SrvArray(a_inputs.volumetric ? a_inputs.volumetric : a_inputs.cascades),
						Bind::Uav(copy, mip), Bind::Handle(a_resources->sampler.Index()) },
					.gate = DownsampleEntry(mip) });
				// The 11x11 blur on the mip, through the temporary.
				builder.Add(Dispatch{ .name = fmt::format("blur-h-mip{}", mip),
					.program = a_resources->blurHorizontal.Get(),
					.bindings = { Bind::Srv(copy, mip), Bind::Uav(temp, mip) },
					.gate = BlurEntry(mip, true) });
				builder.Add(Dispatch{ .name = fmt::format("blur-v-mip{}", mip),
					.program = a_resources->blurVertical.Get(),
					.bindings = { Bind::Srv(temp, mip), Bind::Uav(copy, mip) },
					.gate = BlurEntry(mip, false) });
			}
		}
		client.passes = builder.TakeOrFatal(ORGVolumetricShadows::kName);
		client.registerResources = [a_resources](org::RenderGraph& a_graph) {
			a_resources->shadowCopy->Register(a_graph);
			a_resources->blurTemp->Register(a_graph);
		};
		// Only with directional shadows, as the D3D11 path.
		client.active = [complete] { return complete && globals::state->HasDirectionalShadows(); };
		// Directional shadows follow the cell and are read at frame start. The cascades need no bit of their own, since builds only make passes with them.
		client.declared = [] { return globals::state->HasDirectionalShadows(); };
		client.gates = { a_resources->gate };
		const UINT sourceWidth = a_inputs.sourceWidth;
		client.commit = [a_resources, sourceWidth](const FrameAnchors::Point&) {
			const auto& gate = *a_resources->gate;
			for (std::uint32_t mip = 0; mip < kMips; ++mip) {
				const std::uint32_t groups = DownsampleGroups(sourceWidth, mip);
				gate.OpenDispatch(DownsampleEntry(mip), groups, groups, 1);
				for (const bool horizontal : { true, false }) {
					const auto [x, y] = BlurGroups(mip, horizontal);
					gate.OpenDispatch(BlurEntry(mip, horizontal), x, y, 1);
				}
			}
		};
		logger::info("[ORG] Volumetric Shadows: a client for the next revision (cascades {} ({} wide), volumetric copy {})",
			a_inputs.cascades ? "imported" : "missing", a_inputs.sourceWidth,
			a_inputs.volumetric ? "imported" : "missing (the cascades are read twice)");
		return true;
	}
}

struct ORGVolumetricShadows::Impl
{
	std::shared_ptr<Resources> resources;
	// Whether the key last evaluated imported the cascades.
	std::shared_ptr<bool> imported = std::make_shared<bool>(false);
	// Declared at Setup and kept. New inputs are a new registration, switched in by a frame revision.
	RenderGraph::Frame::DeclaredClient client;
	bool inputChecked = false;
};

ORGVolumetricShadows::ORGVolumetricShadows() = default;
ORGVolumetricShadows::~ORGVolumetricShadows() = default;

void ORGVolumetricShadows::Setup()
{
	impl.reset();
	if (!On())
		return;
	SetupHost();
	auto resources = std::make_shared<Resources>();
	for (std::uint32_t mip = 0; mip < kMips; ++mip)
		resources->downsample[mip] = RenderGraph::Programs::Queue("VolumetricShadows",
			ComputeProgram::Desc{ .source = kDownsampleShader,
				.constantWords = ShaderBindings::Words<DownsampleBlock>(),
				.defines = { { mip ? L"DOWNSAMPLE_SHADOW_MIP1" : L"DOWNSAMPLE_SHADOW_MIP0", L"1" } } });
	resources->blurHorizontal = RenderGraph::Programs::Queue("VolumetricShadows",
		ComputeProgram::Desc{ .source = kBlurShader, .constantWords = ShaderBindings::Words<BlurBlock>(), .defines = { { L"BLUR_HORIZONTAL", L"1" } } });
	resources->blurVertical = RenderGraph::Programs::Queue("VolumetricShadows",
		ComputeProgram::Desc{ .source = kBlurShader, .constantWords = ShaderBindings::Words<BlurBlock>(), .defines = { { L"BLUR_VERTICAL", L"1" } } });
	resources->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	// Read in later frames too, since reflections draw before this frame's copy. Exported, so never aliased.
	resources->shadowCopy = std::make_unique<GraphResources::Texture2D>(CopyDesc(), std::string(kShadowCopyId),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = GraphResources::Export::SRV });
	resources->blurTemp = std::make_unique<GraphResources::Texture2D>(CopyDesc(), "VolumetricShadows::ShadowBlurTemp", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	resources->gate = RenderGraph::RunGate::Create(kClientId, kGateEntries);
	if (!resources->sampler || !resources->shadowCopy->SRV())
		Fatal("its sampler or the shadow copy's view could not be created");
	auto state = std::make_unique<Impl>();
	state->resources = resources;
	// The client follows the engine's cascades (one event a session, when the engine's targets are made). Its first evaluation is
	// at the next revision.
	auto imported = state->imported;
	state->client = RenderGraph::Frame::DeclareClient<CascadeInputs>(
		kClientId, RenderGraph::Frame::DependsOn(RenderGraph::Frame::Vars::ShadowCascades()),
		[imported](const RenderGraph::Frame::Inputs& a_values) -> std::optional<CascadeInputs> {
			auto inputs = CascadesAt(a_values);
			*imported = static_cast<bool>(inputs.cascades);
			return inputs;
		},
		[resources](const CascadeInputs& a_inputs, FrameAnchors::ClientDesc& a_client) { return MakeClient(resources, a_inputs, a_client); });
	// DCLF's colour passes read it by name, ordered after the blurs. Published once, for the session.
	PublishedResources::Publish(*resources->shadowCopy);
	impl = std::move(state);
	logger::info("[ORG] Volumetric Shadows runs on the render graph at EarlyPrepass (shared map aliasable {}, temporary aliasable {}); its client "
				 "follows the frame revisions",
		resources->shadowCopy->Aliasable(), resources->blurTemp->Aliasable());
}

void ORGVolumetricShadows::UpdateImports()
{
	if (!IsActive() || !*impl->imported)
		return;
	// The engine makes its shadow maps once a session, so a lost map is an error, not a change to follow.
	if (!CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[kCascades].depthSRV)
		Fatal("the engine's cascade shadow map could no longer be imported");
}

void ORGVolumetricShadows::CheckShadowMaskInput(ID3D11ShaderResourceView* a_shadowMap)
{
	if (!IsActive() || impl->inputChecked || !a_shadowMap)
		return;
	impl->inputChecked = true;
	// The field may be a tripwire handle while a_shadowMap is DXVK's, so compare what they wrap.
	using RenderGraph::Engine::Tripwire::Unwrap;
	auto* expected = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[kCascades].depthSRV;
	if (Unwrap(a_shadowMap) == Unwrap(expected)) {
		logger::info("[ORG] Volumetric Shadows: the shadow mask's t4 is the engine's cascade map, as the passes read it");
		return;
	}
	// Going back to D3D11 here would withdraw the published map outside a revision, from graphs built on it.
	Fatal("the shadow mask's t4 is not the cascade map the passes read");
}

ID3D11ShaderResourceView* ORGVolumetricShadows::SharedShadowMapSRV() const
{
	return IsActive() ? impl->resources->shadowCopy->SRV() : nullptr;
}

ID3D11Texture2D* ORGVolumetricShadows::SharedShadowMapTexture() const
{
	return IsActive() ? impl->resources->shadowCopy->D3D11() : nullptr;
}

