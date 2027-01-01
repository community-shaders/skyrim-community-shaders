#include "SkylightingPasses.h"

#include "RenderGraph/Fatal.h"

#include "Deferred.h"
#include "Features/Skylighting.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"

#include <OpenRenderGraph/Host/HostOptions.h>

#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>
#include <utility>

namespace
{
	constexpr const char* kClientId = "cs.skylighting";
	constexpr const char* kShader = "Skylighting/UpdateProbesCS.hlsl";
	constexpr std::size_t kVolumes = 5;

	/** @brief The probe update's imports: the client's key. */
	struct Imports
	{
		FrameAnchors::Texture occlusion, shadowCascades, esramShadows;

		explicit operator bool() const { return occlusion && shadowCascades && esramShadows; }
		bool operator==(const Imports&) const = default;
	};

	/** @brief What one run does. */
	struct ProbeRun
	{
		bool zenith = false;                                          // the frame's map is the zenith capture, which is copied before the update
		std::optional<Deferred::DirectionalShadowLightData> shadows;  // on a frame that updates the probes
	};

	// In list order.
	struct UpdateProbesBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle occlusion, shadowCascades, esramShadows, zenith;
		ShaderBindings::Handle volumes[kVolumes];
		ShaderBindings::Handle comparisonSampler;
		ShaderBindings::Handle shadows;
	};
}

struct SkylightingPasses::Impl
{
	RenderGraph::AnchorPasses::Groups groups{ 1 };
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	org::OwnedDescriptorBinding sampler;
	std::array<RenderGraph::Frame::DeclaredTexture3D, kVolumes> volumes;
	// The sky occlusion map, and the zenith capture copied from it on zenith frames.
	std::unique_ptr<GraphResources::Texture2D> occlusion, zenith;
	RenderGraph::Frame::DeclaredClient client;

	std::optional<ProbeRun> pending;  // the next run's

	/** @brief Fields are empty until the engine made its shadow maps. */
	Imports ImportsNow() const
	{
		return Imports{ RenderGraph::AnchorPasses::TextureOf(*occlusion),
			FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM)),
			FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM)) };
	}

	bool MakeClient(const Imports& a_imports, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		// The zenith copy, then the update at -1, before IBL.
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kClientId, -2);
		const auto run = builder.EachRun([this] { return std::exchange(pending, std::nullopt); });
		auto zenithCopy = AnchorPasses::CopyOf("copy-zenith", *occlusion, *zenith, occlusion->Desc().Width, occlusion->Desc().Height);
		zenithCopy.prepare = [run](AnchorPasses::CopyRun& a_run) {
			if (!run->zenith)
				return;
			a_run.Copy();
			a_run.AfterSubmit([] { globals::features::skylighting.NoteZenithCopied(); });
		};
		builder.Add(std::move(zenithCopy));
		// The shader reads the cascades as one Texture2DArray, so they take the whole-array view.
		using AnchorPasses::Bind;
		std::vector<Bind> probeBindings{ Bind::Shared(), Bind::Srv(a_imports.occlusion), Bind::SrvArray(a_imports.shadowCascades),
			Bind::SrvArray(a_imports.esramShadows), Bind::Srv(*zenith) };
		for (const auto& volume : volumes)
			probeBindings.push_back(Bind::Uav(*volume));
		probeBindings.push_back(Bind::Handle(sampler.Index()));
		probeBindings.push_back(Bind::Constants<Deferred::DirectionalShadowLightData>());
		builder.Add(AnchorPasses::Dispatch{ .name = "update-probes", .program = program.Get(), .bindings = std::move(probeBindings), .prepare = [run, groups = groups](AnchorPasses::Run<Deferred::DirectionalShadowLightData>& a_run) {
											   if (!run->shadows)
												   return;
											   a_run.Dispatch(*run->shadows, groups);
											   a_run.AfterSubmit([] { globals::features::skylighting.NoteProbesUpdated(); });
										   } });
		a_client.active = [this] { return pending.has_value(); };
		builder.Finish(a_client);
		logger::info("[ORG] Skylighting: a client for the next revision (occlusion {}, shadow cascades {}, ESRAM shadows {})", a_imports.occlusion.Id(),
			a_imports.shadowCascades.Id(), a_imports.esramShadows.Id());
		return true;
	}
};

SkylightingPasses::SkylightingPasses() = default;
SkylightingPasses::~SkylightingPasses() = default;

void SkylightingPasses::Setup(const Skylighting& a_feature, const D3D11_TEXTURE2D_DESC& a_map, DXGI_FORMAT a_dsvFormat)
{
	if (!BeginSetup())
		return;

	const auto& dims = a_feature.probeArrayDims;
	auto next = std::make_unique<Impl>();
	next->groups = { Util::DivideRoundUp(dims[0], 8u), Util::DivideRoundUp(dims[1], 8u), dims[2] };
	next->program = RenderGraph::Programs::Queue("Skylighting", ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<UpdateProbesBlock>() });
	next->sampler = ShaderBindings::CreateSampler({ .compareEnable = true, .compareOp = rhi::CompareOp::LessEqual, .reduction = rhi::ReductionMode::Comparison });
	// Cleared and drawn by DCLF's shadow epoch, which names its targets by their D3D11 texture and depth view.
	D3D11_TEXTURE2D_DESC mapDesc = a_map;
	mapDesc.MipLevels = 1;
	mapDesc.ArraySize = 1;
	mapDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
	mapDesc.MiscFlags = 0;
	next->occlusion = std::make_unique<GraphResources::Texture2D>(mapDesc, std::string(kOcclusionId),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::DSV });
	// Holds the last zenith capture. Nothing reads it before the first copy (Skylighting::zenith).
	next->zenith = std::make_unique<GraphResources::Texture2D>(mapDesc, std::string(kZenithId),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	// The shadow pipelines are built for the format of the engine's precipitation mask.
	D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	next->occlusion->DSV()->GetDesc(&dsvDesc);
	if (dsvDesc.Format != a_dsvFormat)
		Fatal(fmt::format("the sky occlusion map's depth view is in format {}, the target's is {}", static_cast<int>(dsvDesc.Format), static_cast<int>(a_dsvFormat)));
	// What readers see is born as the update resets a probe: unit SH (fully unoccluded), full visibility, unknown coverage. The other two
	// are read only for a probe with history.
	namespace RF = RenderGraph::Frame;
	const float unitSH = std::sqrt(4.0f * std::numbers::pi_v<float>);
	struct VolumeInfo
	{
		std::string_view id;
		DXGI_FORMAT format;
		RF::Birth birth;
		bool published;
	};
	// In UpdateProbesCS's UAV order.
	const std::array<VolumeInfo, kVolumes> volumes{ {
		{ kProbeArrayId, DXGI_FORMAT_R16G16B16A16_FLOAT, RF::Birth::Value({ unitSH, 0.0f, 0.0f, 0.0f }), true },
		{ "Skylighting::AccumFramesArray", DXGI_FORMAT_R8_UINT, RF::Birth::Zero(), false },
		{ "Skylighting::ShadowBitmask", DXGI_FORMAT_R32_UINT, RF::Birth::Zero(), false },
		{ kShadowVisibilityId, DXGI_FORMAT_R8_UNORM, RF::Birth::Value({ 1.0f, 1.0f, 1.0f, 1.0f }), true },
		{ kCoverageId, DXGI_FORMAT_R8_UINT, RF::Birth::Value({ static_cast<float>(Skylighting::COVERAGE_UNKNOWN), 0.0f, 0.0f, 0.0f }), true },
	} };
	// No shader reads or writes them in an interior cell, so there each is one texel.
	const std::array<std::uint32_t, 3> extent{ dims[0], dims[1], dims[2] };
	for (std::size_t i = 0; i < kVolumes; ++i) {
		next->volumes[i] = RF::DeclareTexture3D(
			std::string(volumes[i].id), RF::DependsOn(RF::Vars::Interior()),
			[extent, format = volumes[i].format](const RF::Inputs& a_in) {
				const auto size = a_in.Get(RF::Vars::Interior()) ? std::array<std::uint32_t, 3>{ 1, 1, 1 } : extent;
				return CD3D11_TEXTURE3D_DESC(format, size[0], size[1], size[2], 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .birth = volumes[i].birth });
		if (volumes[i].published)
			PublishedResources::Publish(*next->volumes[i]);
	}

	PublishedResources::Publish(*next->zenith);
	// The engine makes its shadow maps once a session and raises ShadowCascades then.
	auto* made = next.get();
	next->client = RF::DeclareClient<Imports>(
		kClientId, RF::DependsOn(RF::Vars::ShadowCascades()),
		[made](const RF::Inputs& a_in) -> std::optional<Imports> {
			if (!a_in.Get(RF::Vars::ShadowCascades()).size.width)
				return std::nullopt;
			auto imports = made->ImportsNow();
			if (!imports)
				RenderGraph::Fatal(SkylightingPasses::kName, "the engine made its shadow maps, but they could not be imported");
			return imports;
		},
		[made](const Imports& a_imports, FrameAnchors::ClientDesc& a_client) { return made->MakeClient(a_imports, a_client); });
	impl = std::move(next);
	logger::info("[ORG] Skylighting: the probe update runs on the render graph at the Prepass anchor ({}x{}x{}); its client and volumes follow the frame revisions",
		dims[0], dims[1], dims[2]);
}

bool SkylightingPasses::VolumesExist() const
{
	return IsActive() && !RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::Interior());
}

bool SkylightingPasses::HasClient() const
{
	// The client's key.
	return IsActive() && RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::ShadowCascades()).size.width != 0;
}

const GraphResources::Texture2D* SkylightingPasses::OcclusionMap() const
{
	return impl ? impl->occlusion.get() : nullptr;
}

void SkylightingPasses::Update(const Skylighting& a_feature)
{
	if (!IsActive())
		return;
	ProbeRun run{ .zenith = a_feature.zenithFrame };
	if (a_feature.UpdatesProbes())
		// Without shadow maps the cascades end at 0, which is fully lit.
		run.shadows = a_feature.sunMaskDrawn && Deferred::Sun().lit ? Deferred::Sun().light : Deferred::DirectionalShadowLightData{};
	impl->pending.reset();
	if (run.zenith || run.shadows)
		impl->pending = run;
}
