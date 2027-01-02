#include "ViewAtmosphereReflection.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/IBL/IBLPasses.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace
{
	using Anchor = FrameAnchors::Anchor;
	using Bind = RenderGraph::AnchorPasses::Bind;

	constexpr const char* kClientId = "cs.view-atmosphere.reflection";
	constexpr const char* kShader = "ViewAtmosphere/Reflection.cs.hlsl";
	// After Cloud Shadows' clients, whose last layer it reads.
	constexpr std::int32_t kOrder = 100;

	// The gate's entries: the clear is for when the medium stops, and the history is its copies.
	constexpr std::uint32_t kSkyEntry = 0;
	constexpr std::uint32_t kMediumEntry = 1;
	constexpr std::uint32_t kClearEntry = 2;
	constexpr std::uint32_t kHistoryEntry = 3;
	constexpr std::uint32_t kEntries = 4;

	// Reflection.cs.hlsl: the shared handles, the sampler, the multiscatter LUT, the headers' 18 EXTERN entries, then the outputs.
	constexpr std::uint32_t kCommonWords = SharedConstants::kWords + 1 + 1 + 18;
	constexpr std::uint32_t kSkyWords = kCommonWords + 1;
	constexpr std::uint32_t kMediumWords = kCommonWords + 2;

	// Two angular rays a group.
	constexpr UINT kMediumSize = 32;
	constexpr std::array<std::uint32_t, 3> kMediumGroups{ kMediumSize / 2, kMediumSize, 1 };

	using Parameters = std::array<std::uint32_t, 64>;
	constexpr std::uint32_t kParametersBytes = sizeof(Parameters);
	// After three 12-word grids and the atlas.
	constexpr std::size_t kFlagsWord = 3 * 12 + 4;
	constexpr std::size_t kHistoryWord = kFlagsWord + 4;
}

struct ViewAtmosphereReflection::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> skyProgram, mediumProgram;
	// Linear, wrapping in azimuth.
	org::OwnedDescriptorBinding sampler;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::shared_ptr<org::LatchBlock> latch;

	RenderGraph::Frame::DeclaredTexture3D luminance, transmittance;
	// The medium's last output, which the next run blends with. A copy, not a swapped pair, so the published textures keep one id.
	RenderGraph::Frame::DeclaredTexture3D luminanceHistory, transmittanceHistory;
	RenderGraph::Frame::DeclaredTexture2D skySH;
	std::unique_ptr<GraphResources::StructuredBuffer> parameters;

	RenderGraph::Frame::DeclaredClient client;

	bool transportWritten = false;  // the sky SH holds a run's output
	RenderGraph::Frame::OneShot transportClear{ "the reflection sky SH's clear" };
	std::uint64_t ranFrame = UINT64_MAX;  // whose first cubemap render ran the client
	// The medium runs once a game update. Its flags are the key.
	RenderGraph::Frame::TemporalHistory mediumHistory{ RenderGraph::Frame::HistoryClock::GameUpdate };

	void MakeOutputs()
	{
		using namespace RenderGraph::Frame;
		// Born as "no medium".
		const auto options = [](Birth a_birth) {
			return GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = std::move(a_birth) };
		};
		const auto volume = [&](std::string_view a_name, Birth a_birth) {
			const auto desc = [](const Inputs&) {
				return CD3D11_TEXTURE3D_DESC(DXGI_FORMAT_R16G16B16A16_FLOAT, kMediumSize, kMediumSize, kMediumSize, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			};
			return DeclareTexture3D(std::string(a_name), Dependencies{}, desc, options(std::move(a_birth)));
		};
		const auto zero = Birth::Zero(), one = Birth::Value({ 1.0f, 1.0f, 1.0f, 1.0f });
		luminance = volume(kLuminanceId, zero);
		transmittance = volume(kTransmittanceId, one);
		luminanceHistory = volume("ViewAtmosphere::ReflectionLuminanceHistory", zero);
		transmittanceHistory = volume("ViewAtmosphere::ReflectionTransmittanceHistory", one);
		// The sky SH, then the cloud/clear-sky diffuse transport.
		skySH = DeclareTexture2D(
			std::string(kSkySHId), Dependencies{},
			[](const Inputs&) { return CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R32G32B32A32_FLOAT, 3, 2, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS); }, options(zero));
		CD3D11_BUFFER_DESC bufferDesc(kParametersBytes, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, kParametersBytes);
		parameters = std::make_unique<GraphResources::StructuredBuffer>(bufferDesc, 1, std::string(kParametersId),
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		if (!*parameters)
			Fatal("the reflection medium's parameters could not be made");
		PublishedResources::Publish(*luminance);
		PublishedResources::Publish(*transmittance);
		PublishedResources::Publish(*parameters);
		PublishedResources::Publish(*skySH);
	}

	/** @brief The shared volume is on only with its setting, Physical Sky and the composite. */
	static bool RunsNow()
	{
		return ViewAtmospherePasses::Get().SharedVolumeActive() && globals::features::physicalSky.cbData.enabled && !globals::state->isMapMenuOpen;
	}

	void Commit()
	{
		ranFrame = RenderGraph::FrameClock::BeginFrame();
		Parameters words{};
		if (RunsNow()) {
			const bool fog = globals::features::exponentialHeightFog.IsActive();
			using Fog = ExponentialHeightFog;
			words = ViewAtmosphere::ReflectionParameters(fog, (Fog::ReadLightInputs(false).flags & (Fog::kFogIBL | Fog::kFogSkylighting)) |
																  (globals::features::terrainShadows.IsShadowMapReady() ? ViewAtmosphere::kTerrainShadows : 0u));
			RenderGraph::Frame::TemporalHistory::Key flags{};
			std::copy_n(words.begin() + kFlagsWord, flags.size(), flags.begin());
			const float historyWeight = mediumHistory.Valid(flags) ? std::clamp(globals::features::viewAtmosphere.settings.historyWeight, 0.0f, 0.99f) : 0.0f;
			words[kHistoryWord] = std::bit_cast<std::uint32_t>(historyWeight);
			FrameAnchors::AfterSubmit([this, flags] { mediumHistory.Written(flags); });
			gate->OpenDispatch(kSkyEntry, 1, 1, 1);
			gate->OpenDispatch(kMediumEntry, kMediumGroups[0], kMediumGroups[1], kMediumGroups[2]);
			gate->OpenDispatch(kHistoryEntry, 1, 1, 1);
			transportWritten = true;
		} else {
			mediumHistory.Clear();
			// Zero reads as no cloud diffuse transport.
			if (std::exchange(transportWritten, false))
				transportClear.Request();
			if (transportClear.Due()) {
				gate->OpenDispatch(kClearEntry, 1, 1, 1);
				transportClear.Take();
			}
		}
		// On every run, so the faces read no medium on runs without one.
		latch->WriteValue(RenderGraph::RunGate::Current(), 0, words);
	}

	void Make(FrameAnchors::ClientDesc& a_client, const std::shared_ptr<Impl>& a_self)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		using Null = org::runtime::NullViewKind;
		const auto null = [](Null a_kind) { return Bind::Handle(DCLF::GpuTextures::Get().NullIndex(a_kind)); };
		// In Reflection.cs.hlsl's list order. The transport (t70), the environment SH (t76) and the sky SH (t77) follow, then the tail.
		const auto common = [&](Bind a_luminanceHistory, Bind a_transmittanceHistory) {
			return std::vector<Bind>{ Bind::Shared(), Bind::Handle(sampler.Index()), Bind::Published(PhysicalSkyPasses::kMultiscatterLutId), Bind::Published(kParametersId),
				std::move(a_luminanceHistory), std::move(a_transmittanceHistory), Bind::Published(PhysicalSkyPasses::kTransmittanceLutId),
				Bind::Published(PhysicalSkyPasses::kSkyViewLutId), Bind::Published(PhysicalSkyPasses::kApLutId), Bind::Published(PhysicalSkyPasses::kDiskPhaseLutId),
				// The shaders read the clouds only once a cloud run wrote them.
				Bind::Published(VolumetricCloudsPasses::kShadowVolumeId), Bind::Published(VolumetricCloudsPasses::kCloudShadowMeanId), Bind::Published(VolumetricCloudsPasses::kVolCubeTrId),
				Bind::Published(VolumetricCloudsPasses::kVolCubeLumId), Bind::Published(VolumetricCloudsPasses::kVolCubeDepthId) };
		};
		const auto environment = globals::features::ibl.loaded ? Bind::Published(IBLPasses::kEnvId) : null(Null::Texture2D);
		const std::vector<Bind> tail{ globals::features::skylighting.loaded ? Bind::Published(SkylightingPasses::kProbeArrayId) : null(Null::Texture3D),
			globals::features::terrainShadows.loaded ? Bind::Published(TerrainShadowsPasses::kShadowHeightId) : null(Null::Texture2D),
			globals::features::cloudShadows.loaded ? Bind::Published(CloudShadowsPasses::kTotalId, static_cast<std::uint32_t>(org::SRVViewType::TextureCube)) :
													 null(Null::TextureCube) };
		auto skyBindings = common(null(Null::Texture3D), null(Null::Texture3D));
		skyBindings.insert(skyBindings.end(), { null(Null::Texture2D), environment, null(Null::Texture2D) });
		skyBindings.insert(skyBindings.end(), tail.begin(), tail.end());
		skyBindings.push_back(Bind::Uav(*skySH));
		// The sky SH's second row is the cloud diffuse transport.
		auto mediumBindings = common(Bind::Srv(*luminanceHistory), Bind::Srv(*transmittanceHistory));
		mediumBindings.insert(mediumBindings.end(), { Bind::Srv(*skySH), environment, Bind::Srv(*skySH) });
		mediumBindings.insert(mediumBindings.end(), tail.begin(), tail.end());
		mediumBindings.push_back(Bind::Uav(*luminance));
		mediumBindings.push_back(Bind::Uav(*transmittance));

		AnchorPasses::Builder builder(Anchor::ReflectionsPrepass, kClientId, kOrder, {}, gate);
		builder.Add("parameters", FrameAnchors::PassKind::Copy, [buffer = parameters->Graph(), latch = std::shared_ptr<const org::LatchBlock>(latch)] {
			return AnchorPasses::MakeLatchCopy({ { buffer, 0, kParametersBytes } }, latch);
		});
		builder.Add(AnchorPasses::ClearOf("sky-sh.clear", *skySH, {}, kClearEntry));
		builder.Add(AnchorPasses::Dispatch{ .name = "sky-sh", .program = skyProgram.Get(), .bindings = std::move(skyBindings), .gate = kSkyEntry });
		builder.Add(AnchorPasses::Dispatch{ .name = "medium", .program = mediumProgram.Get(), .bindings = std::move(mediumBindings), .gate = kMediumEntry });
		const auto keep = [&](std::string a_name, const GraphResources::Texture3D& a_from, const GraphResources::Texture3D& a_to) {
			builder.Add(AnchorPasses::Copy{ .name = std::move(a_name),
				.source = AnchorPasses::TextureOf(a_from),
				.target = AnchorPasses::TextureOf(a_to),
				.width = kMediumSize,
				.height = kMediumSize,
				.gate = kHistoryEntry,
				.depth = kMediumSize });
		};
		keep("luminance-history", *luminance, *luminanceHistory);
		keep("transmittance-history", *transmittance, *transmittanceHistory);
		a_client.id = kClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal("Atmosphere and Fog");
		a_client.registerResources = [state = a_self](org::RenderGraph& a_graph) {
			state->luminance->Register(a_graph);
			state->transmittance->Register(a_graph);
			state->luminanceHistory->Register(a_graph);
			state->transmittanceHistory->Register(a_graph);
			state->skySH->Register(a_graph);
			state->parameters->Register(a_graph);
		};
		// The anchor runs at every cubemap render, and the inputs do not change within a frame.
		a_client.active = [state = a_self] { return state->ranFrame != RenderGraph::FrameClock::BeginFrame(); };
		a_client.commit = [state = a_self](const FrameAnchors::Point&) { state->Commit(); };
	}

	/** @brief Registered even with the features off, since the parameters are born undefined and the faces read them from the first render on. */
	void DeclareReflectionClient(const std::shared_ptr<Impl>& a_self)
	{
		using namespace RenderGraph::Frame;
		const std::weak_ptr<Impl> weak = a_self;
		client = DeclareClient<std::monostate>(
			kClientId, DependsOn(), [](const Inputs&) { return std::optional(std::monostate{}); },
			[weak](const std::monostate&, FrameAnchors::ClientDesc& a_client) {
				const auto state = weak.lock();
				if (!state)
					return false;
				state->Make(a_client, state);
				return true;
			});
	}
};

ViewAtmosphereReflection::ViewAtmosphereReflection() = default;
ViewAtmosphereReflection::~ViewAtmosphereReflection() = default;

void ViewAtmosphereReflection::Setup()
{
	// It needs Physical Sky's LUTs.
	if (!globals::features::physicalSky.loaded || !BeginSetup())
		return;
	auto state = std::make_shared<Impl>();
	std::vector<std::pair<std::wstring, std::wstring>> defines{ { L"PHYSICAL_SKY", L"" } };
	if (globals::features::exponentialHeightFog.loaded)
		defines.emplace_back(L"EXP_HEIGHT_FOG", L"");
	if (globals::features::terrainShadows.loaded)
		defines.emplace_back(L"TERRAIN_SHADOWS", L"");
	if (globals::features::cloudShadows.loaded)
		defines.emplace_back(L"CLOUD_SHADOWS", L"");
	state->mediumProgram = RenderGraph::Programs::Queue("ViewAtmosphere", ComputeProgram::Desc{ .source = kShader, .constantWords = kMediumWords, .defines = defines });
	defines.emplace_back(L"REFLECTION_SKY_SH", L"");
	state->skyProgram = RenderGraph::Programs::Queue("ViewAtmosphere", ComputeProgram::Desc{ .source = kShader, .constantWords = kSkyWords, .defines = defines });

	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	state->sampler = ShaderBindings::CreateSamplerFromD3D11(sampler);
	if (!state->sampler)
		Fatal("the reflection sampler could not be made");
	state->gate = RenderGraph::RunGate::Create("cs.view-atmosphere.reflection.gate", kEntries);
	state->latch = RenderGraph::MakeLatch("cs.view-atmosphere.reflection.latch", kParametersBytes);
	// DCLF's faces read the ids from their first frame on.
	state->MakeOutputs();
	impl = state;
	state->DeclareReflectionClient(state);
	logger::info("[ORG] Atmosphere and Fog: the reflection medium is on the render graph ({} at the ReflectionsPrepass anchor)", kClientId);
}
