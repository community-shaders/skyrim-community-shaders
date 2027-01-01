
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "RenderGraph/Fatal.h"

#include "Buffer.h"
#include "Deferred.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/DynamicCubemaps.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmosphereReflection.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/KeyedBake.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"
#include "Utils/Game.h"

#include <Resources/GloballyIndexedResource.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>

namespace
{
	namespace AnchorPasses = RenderGraph::AnchorPasses;

	constexpr const char* kLutsClientId = "cs.physical-sky.luts";
	constexpr const char* kPrepassClientId = "cs.physical-sky";
	constexpr const char* kCompositeClientId = "cs.physical-sky.composite";
	constexpr const char* kDeferredClientId = "cs.deferred";
	constexpr const char* kLutShader = "PhysicalSky/LutGen.cs.hlsl";
	constexpr const char* kDiskPhaseShader = "PhysicalSky/DiskPhaseLut.cs.hlsl";
	constexpr const char* kShadowAccumShader = "PhysicalSky/ShadowAccum.cs.hlsl";
	constexpr const char* kApplyApShader = "PhysicalSky/ApplyAerialPerspectiveCS.hlsl";

	// The push blocks' words. ShadowAccum: the shared handles, depth, shadow map, light latch (two), heights, cloud shadow, shadow
	// volume, output and sampler.
	constexpr std::uint32_t kShadowAccumWords = SharedConstants::kWords + 1 + 1 + 2 + 1 + 1 + 1 + 1 + 1;
	// LutGen's SKY_TAIL: LutGen's, then the cloud shadow volume, its mean and the cloud diffuse transport.
	constexpr std::uint32_t kSkyTailWords = SharedConstants::kWords + 3 + 1 + 3 + 3;
	// ApplyAerialPerspectiveCS's: the shared handles, kMAIN, depth, five Physical Sky textures and SampSv.
	constexpr std::uint32_t kApplyApWords = SharedConstants::kWords + 1 + 1 + 5 + 1;
	// The fog reads none of it, so only the order key decides.
	constexpr std::int32_t kPrepassOrder = 200;
	// After cs.deferred's composite (order 0).
	constexpr std::int32_t kCompositeOrder = 10;

	/** @brief The Prepass client's key. */
	struct PrepassKey
	{
		bool cascades = false;   // the engine made its cascade shadow map
		bool transport = false;  // the reflection medium's cloud diffuse transport

		bool operator==(const PrepassKey&) const = default;
	};

	using Lut = PhysicalSkyPasses::Lut;
	constexpr auto kLutCount = static_cast<std::size_t>(Lut::Count);
	// LutGen's dispatches, in LUTGEN and Lut order.
	constexpr std::uint32_t kLutGens = 4;
	// The shared handles, three SRVs, the output and three samplers. The sky view adds the sun's transmittance.
	constexpr std::uint32_t kLutGenWords = SharedConstants::kWords + 3 + 1 + 3;
	constexpr std::uint32_t kDiskPhaseWords = 1 + 2;

	constexpr std::array<std::string_view, kLutCount> kLutIds{ PhysicalSkyPasses::kTransmittanceLutId, PhysicalSkyPasses::kMultiscatterLutId, PhysicalSkyPasses::kSkyViewLutId,
		PhysicalSkyPasses::kApLutId, PhysicalSkyPasses::kDiskPhaseLutId, PhysicalSkyPasses::kDirLightTransmittanceId };

	/** @brief Only the AP shadow follows the render size. */
	struct SkyTwins
	{
		std::array<RenderGraph::Frame::DeclaredTexture2D, kLutCount> luts;  // by Lut, empty for the 3D AP LUT
		RenderGraph::Frame::DeclaredTexture3D ap;
		RenderGraph::Frame::DeclaredTexture2D apShadow, skyTail;
	};

	SkyTwins& SkyTextures()
	{
		static SkyTwins s_textures;
		return s_textures;
	}

	const GraphResources::Resource* TwinOf(Lut a_lut)
	{
		if (a_lut == Lut::AerialPerspective)
			return SkyTextures().ap.Get();
		return SkyTextures().luts[static_cast<std::size_t>(a_lut)].Get();
	}

	// The next frame's reflection faces read them, before that frame writes them.
	GraphResources::Options LutOptions(Lut a_lut)
	{
		GraphResources::Options options{ .lifetime = a_lut == Lut::DiskPhase ? GraphResources::Lifetime::Persistent : GraphResources::Lifetime::History,
			.birth = RenderGraph::Frame::Birth::Zero() };
		// Lighting multiplies the sun by it, so it lets all light through before the first write.
		if (a_lut == Lut::DirLightTransmittance)
			options.birth = RenderGraph::Frame::Birth::Value({ 1.0f, 1.0f, 1.0f, 1.0f });
		return options;
	}

	AnchorPasses::Groups LutGroups(Lut a_lut)
	{
		switch (a_lut) {
		case Lut::Transmittance:
			return { (PhysicalSky::kTrLutW + 7u) >> 3, (PhysicalSky::kTrLutH + 7u) >> 3 };
		case Lut::Multiscatter:
			// Each group integrates sixteen directions for four LUT texels.
			return { (PhysicalSky::kMsLutW + 1u) >> 1, (PhysicalSky::kMsLutH + 1u) >> 1 };
		case Lut::SkyView:
			return { (PhysicalSky::kSvLutW + 7u) >> 3, (PhysicalSky::kSvLutH + 7u) >> 3, 1 };
		case Lut::AerialPerspective:
			// Two rays per group; all depth intervals are evaluated in parallel.
			return { (PhysicalSky::kApLutW + 1u) >> 1, PhysicalSky::kApLutH };
		default:
			return { 1 };
		}
	}
}

struct PhysicalSkyPasses::Impl
{
	using Bind = AnchorPasses::Bind;

	std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kLutGens> lutPrograms;
	RenderGraph::Programs::Fixed<ComputeProgram> diskPhaseProgram;
	// By Sampler.
	std::array<org::OwnedDescriptorBinding, 3> samplers;

	// Set at the feature's EarlyPrepass, taken by the next commit.
	bool luts = false;
	RenderGraph::Frame::OneShot atmosphereShot{ "the sky's transmittance and multiscatter" };
	RenderGraph::Frame::KeyedBake<PhysicalSky::DiskPhaseConstants> diskPhase{ "the sun disk's phase" };

	RenderGraph::Programs::Fixed<ComputeProgram> shadowFull, shadowHalf, applyAp, skyTail;

	RenderGraph::Frame::DeclaredClient lutClient;
	RenderGraph::Frame::DeclaredClient prepassClient, compositeClient;

	struct ShadowRun
	{
		ShadowLatch constants;
		bool half = false;
		AnchorPasses::Groups groups;
	};
	// Set at the feature's Prepass, taken by the next commit.
	std::optional<ShadowRun> shadow;
	bool tail = false;
	std::uint64_t compositeFrame = UINT64_MAX;  // by FrameClock

	/** @brief The slot that the clouds wrote, only when the graph composites this frame. */
	std::optional<std::uint32_t> CompositeSlot() const
	{
		if (compositeFrame != RenderGraph::FrameClock::BeginFrame())
			return std::nullopt;
		// The sky may be forced on in interiors, which get no aerial perspective.
		if (Util::IsInterior())
			return std::nullopt;
		// Not in the composite's schedule yet.
		if (!FrameAnchors::Place(kDeferredClientId, FrameAnchors::Anchor::DeferredComposite).draws)
			return std::nullopt;
		return VolumetricCloudsPasses::WrittenSlot();
	}

	bool MakeLutClient(FrameAnchors::ClientDesc& a_client, const std::shared_ptr<Impl>& a_self)
	{
		const auto& tr = *TwinOf(Lut::Transmittance);
		const auto& ms = *TwinOf(Lut::Multiscatter);
		const auto& diskPhaseLut = *TwinOf(Lut::DiskPhase);
		const std::array samplerBinds{ Bind::Handle(samplers[0].Index()), Bind::Handle(samplers[1].Index()), Bind::Handle(samplers[2].Index()) };
		AnchorPasses::Builder builder(FrameAnchors::Anchor::EarlyPrepass, kLutsClientId, -20);
		// Whether this run makes the transmittance and the multiscatter too.
		const auto atmosphere = builder.EachRun([state = a_self]() -> std::optional<bool> {
			if (!std::exchange(state->luts, false))
				return std::nullopt;
			const bool due = state->atmosphereShot.Due();
			if (due)
				state->atmosphereShot.Take();
			return due;
		});
		builder.Add(AnchorPasses::Dispatch{ .name = "disk-phase",
			.program = diskPhaseProgram.Get(),
			.bindings = { Bind::Uav(diskPhaseLut), Bind::Latch<PhysicalSky::DiskPhaseConstants>() },
			.prepare = [state = a_self](AnchorPasses::Run<PhysicalSky::DiskPhaseConstants>& a_run) {
				const auto parameters = globals::features::physicalSky.DiskPhaseParameters();
				if (!state->diskPhase.Due(parameters))
					return;
				a_run.Dispatch(parameters, { (PhysicalSky::kDiskPhaseLutSize + 63u) / 64u, 3 });
				state->diskPhase.Take();
			} });
		constexpr std::array<const char*, kLutGens> names{ "transmittance", "multiscatter", "sky-view", "aerial-perspective" };
		for (std::uint32_t i = 0; i < kLutGens; ++i) {
			const auto lut = static_cast<Lut>(i);
			const bool readsTr = lut != Lut::Transmittance;
			const bool readsMs = lut == Lut::SkyView || lut == Lut::AerialPerspective;
			std::vector<Bind> bindings{ Bind::Shared(), readsTr ? Bind::Srv(tr) : Bind::Unused(), readsMs ? Bind::Srv(ms) : Bind::Unused(),
				readsMs ? Bind::Srv(diskPhaseLut) : Bind::Unused(), Bind::Uav(*TwinOf(lut)) };
			bindings.insert(bindings.end(), samplerBinds.begin(), samplerBinds.end());
			if (lut == Lut::SkyView)
				bindings.push_back(Bind::Uav(*TwinOf(Lut::DirLightTransmittance)));
			builder.Add(AnchorPasses::Dispatch{ .name = names[i], .program = lutPrograms[i].Get(), .bindings = std::move(bindings), .prepare = [atmosphere, lut](AnchorPasses::Run<>& a_run) {
												   if (*atmosphere || lut == Lut::SkyView || lut == Lut::AerialPerspective)
													   a_run.Dispatch(LutGroups(lut));
											   } });
		}
		a_client.active = [state = a_self] { return state->luts; };
		builder.Finish(a_client);
		logger::info("[ORG] Physical Sky: the LUTs run on the render graph at the EarlyPrepass anchor ({})", kLutsClientId);
		return true;
	}

	bool MakePrepass(const PrepassKey& a_key, FrameAnchors::ClientDesc& a_client, const std::shared_ptr<Impl>& a_self)
	{
		const auto depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		const auto shadowMap = a_key.cascades ? FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM)) : FrameAnchors::Texture{};
		if (!depth || (a_key.cascades && !shadowMap)) {
			logger::error("[ORG] Physical Sky: the depth copy or the cascade shadow map cannot be imported for the AP shadow");
			return false;
		}
		const auto& output = *SkyTextures().apShadow;
		using Null = org::runtime::NullViewKind;
		const auto null = [](Null a_kind) { return Bind::Handle(DCLF::GpuTextures::Get().NullIndex(a_kind)); };
		// ShadowAccum's resource list order. The latch and the shared constants say which inputs hold this frame's shadows.
		const std::vector<Bind> bindings{ Bind::Shared(), Bind::Srv(depth), shadowMap ? Bind::SrvArray(shadowMap) : null(Null::Texture2DArray), Bind::Latch<ShadowLatch>(),
			globals::features::terrainShadows.loaded ? Bind::Published(TerrainShadowsPasses::kShadowHeightId) : null(Null::Texture2D),
			globals::features::cloudShadows.loaded ? Bind::Published(CloudShadowsPasses::kTotalId, static_cast<std::uint32_t>(org::SRVViewType::TextureCube)) : null(Null::TextureCube),
			Bind::Published(VolumetricCloudsPasses::kShadowVolumeId), Bind::Uav(output), Bind::Handle(samplers[0].Index()) };
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kPrepassClientId, kPrepassOrder);
		struct PrepassRun
		{
			std::optional<ShadowRun> shadow;
			bool tail;
		};
		const auto run = builder.EachRun([state = a_self] { return PrepassRun{ std::exchange(state->shadow, std::nullopt), std::exchange(state->tail, false) }; });
		const auto accumulates = [run](bool a_half) {
			return [run, a_half](AnchorPasses::Run<ShadowLatch>& a_run) {
				if (run->shadow && run->shadow->half == a_half)
					a_run.Dispatch(run->shadow->constants, run->shadow->groups);
			};
		};
		// Every version is born zero, which is no shadow.
		builder.Add(AnchorPasses::Dispatch{ .name = "ap-shadow", .program = shadowFull.Get(), .bindings = bindings, .prepare = accumulates(false) });
		builder.Add(AnchorPasses::Dispatch{ .name = "ap-shadow.half", .program = shadowHalf.Get(), .bindings = bindings, .prepare = accumulates(true) });
		// LutGen's list order. The cloud diffuse transport is the second row of ViewAtmosphere's reflection sky SH. It is cleared when
		// the reflection medium stops, and zero reads as no transport.
		const auto& tailOutput = *SkyTextures().skyTail;
		builder.Add(AnchorPasses::Dispatch{ .name = "sky-tail",
			.program = skyTail.Get(),
			.bindings = { Bind::Shared(), Bind::Published(PhysicalSkyPasses::kTransmittanceLutId), Bind::Published(PhysicalSkyPasses::kMultiscatterLutId),
				Bind::Published(PhysicalSkyPasses::kDiskPhaseLutId), Bind::Uav(tailOutput), Bind::Handle(samplers[0].Index()), Bind::Handle(samplers[1].Index()),
				Bind::Handle(samplers[2].Index()), Bind::Published(VolumetricCloudsPasses::kShadowVolumeId),
				Bind::Published(VolumetricCloudsPasses::kCloudShadowMeanId),
				a_key.transport ? Bind::Published(ViewAtmosphereReflection::kSkySHId) : null(Null::Texture2D) },
			.prepare = [run](AnchorPasses::Run<>& a_run) {
				if (run->tail)
					a_run.Dispatch(LutGroups(Lut::SkyView));
			} });
		a_client.active = [state = a_self] { return state->shadow.has_value() || state->tail; };
		builder.Finish(a_client);
		logger::info("[ORG] Physical Sky: an AP shadow for the next revision ({}; shadow map {}, cloud transport {})", kPrepassClientId, a_key.cascades, a_key.transport);
		return true;
	}

	bool MakeComposite(FrameAnchors::ClientDesc& a_client, const std::shared_ptr<Impl>& a_self)
	{
		const auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
		const bool readsDepth = globals::features::dynamicCubemaps.loaded;
		const auto depth = readsDepth ? FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY)) : FrameAnchors::Texture{};
		if (!main || (readsDepth && !depth)) {
			logger::error("[ORG] Physical Sky: kMAIN or the depth copy cannot be imported for the aerial perspective");
			return false;
		}
		// ApplyAerialPerspectiveCS's resource list order. A null depth reads zero.
		const auto bindings = [&](std::string_view a_tr, std::string_view a_lum) {
			return std::vector<Bind>{ Bind::Shared(), Bind::Uav(main), depth ? Bind::Srv(depth) : Bind::Handle(DCLF::GpuTextures::Get().NullIndex()), Bind::Published(PhysicalSkyPasses::kApLutId),
				Bind::Published(PhysicalSkyPasses::kApShadowId), Bind::Published(a_tr), Bind::Published(a_lum),
				Bind::Published(VolumetricCloudsPasses::kLightningChannelsId), Bind::Handle(samplers[1].Index()) };
		};
		AnchorPasses::Builder builder(FrameAnchors::Anchor::DeferredComposite, kCompositeClientId, kCompositeOrder);
		const auto written = builder.EachRun([state = a_self] { return state->CompositeSlot(); });
		const auto applies = [written](std::uint32_t a_slot) {
			return [written, a_slot](AnchorPasses::Run<>& a_run) {
				if (*written == a_slot)
					a_run.Dispatch(Util::RenderDispatchCount());
			};
		};
		builder.Add(AnchorPasses::Dispatch{ .name = "apply", .program = applyAp.Get(), .bindings = bindings(VolumetricCloudsPasses::kVolTrCurrentId, VolumetricCloudsPasses::kVolLumCurrentId), .prepare = applies(0) });
		// The clouds write two sets of targets in turn.
		builder.Add(AnchorPasses::Dispatch{ .name = "apply.1", .program = applyAp.Get(), .bindings = bindings(VolumetricCloudsPasses::kVolTrCurrent1Id, VolumetricCloudsPasses::kVolLumCurrent1Id), .prepare = applies(1) });
		a_client.active = [state = a_self] { return state->compositeFrame == RenderGraph::FrameClock::BeginFrame(); };
		builder.Finish(a_client);
		logger::info("[ORG] Physical Sky: an aerial perspective after the graph composite for the next revision ({}; depth {})", kCompositeClientId,
			readsDepth ? "the depth copy" : "none (no Dynamic Cubemaps)");
		return true;
	}

	void DeclareClients(const std::shared_ptr<Impl>& a_self)
	{
		using namespace RenderGraph::Frame;
		const std::weak_ptr<Impl> weak = a_self;
		const auto& settings = globals::features::physicalSky.settings;
		lutClient = DeclareClient<bool>(
			kLutsClientId, Dependencies{}, [](const Inputs&) -> std::optional<bool> { return true; },
			[weak](const bool&, FrameAnchors::ClientDesc& a_client) {
				const auto state = weak.lock();
				return state && state->MakeLutClient(a_client, state);
			},
			// A new registration has not written the cached LUTs yet.
			[](const bool&) { globals::features::physicalSky.atmosphereLutCache.Invalidate(); });
		prepassClient = DeclareClient<PrepassKey>(
			kPrepassClientId, DependsOn(settings.enabled, settings.enableVolumetricClouds, globals::features::viewAtmosphere.settings.enabled, Vars::ShadowCascades()),
			[](const Inputs& a_in) -> std::optional<PrepassKey> {
				const auto& sky = globals::features::physicalSky.settings;
				if (!a_in.Get(sky.enabled))
					return std::nullopt;
				// The medium clears its transport only at a reflection face, which can be long after it is switched off.
				const auto& atmosphere = globals::features::viewAtmosphere;
				return PrepassKey{ .cascades = a_in.Get(Vars::ShadowCascades()).size.width != 0,
					.transport = a_in.Get(sky.enableVolumetricClouds) && atmosphere.loaded && a_in.Get(atmosphere.settings.enabled) };
			},
			[weak](const PrepassKey& a_key, FrameAnchors::ClientDesc& a_client) {
				const auto state = weak.lock();
				return state && state->MakePrepass(a_key, a_client, state);
			});
		compositeClient = DeclareClient<bool>(
			kCompositeClientId, DependsOn(settings.enabled),
			[](const Inputs& a_in) -> std::optional<bool> {
				return a_in.Get(globals::features::physicalSky.settings.enabled) ? std::optional(true) : std::nullopt;
			},
			[weak](const bool&, FrameAnchors::ClientDesc& a_client) {
				const auto state = weak.lock();
				return state && state->MakeComposite(a_client, state);
			});
	}
};

PhysicalSkyPasses::PhysicalSkyPasses() = default;
PhysicalSkyPasses::~PhysicalSkyPasses() = default;

void PhysicalSkyPasses::MakeTextures(const D3D11_TEXTURE2D_DESC& a_main)
{
	// The textures are published, so they are never torn down.
	if (SkyTextures().apShadow)
		return;
	using namespace RenderGraph::Frame;
	// Without dependencies each has one version for the session.
	const auto fixed2D = [](std::string_view a_id, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, const GraphResources::Options& a_options) {
		const D3D11_TEXTURE2D_DESC desc{ .Width = a_width, .Height = a_height, .MipLevels = 1, .ArraySize = 1, .Format = a_format, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		auto declared = DeclareTexture2D(std::string(a_id), Dependencies{}, [desc](const Inputs&) { return desc; }, a_options);
		PublishedResources::Publish(a_id, *declared);
		return declared;
	};
	const auto lut2D = [&](Lut a_lut, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format = DXGI_FORMAT_R16G16B16A16_FLOAT) {
		SkyTextures().luts[static_cast<std::size_t>(a_lut)] = fixed2D(kLutIds[static_cast<std::size_t>(a_lut)], a_width, a_height, a_format, LutOptions(a_lut));
	};
	lut2D(Lut::Transmittance, PhysicalSky::kTrLutW, PhysicalSky::kTrLutH);
	lut2D(Lut::DirLightTransmittance, 1, 1);
	lut2D(Lut::Multiscatter, PhysicalSky::kMsLutW, PhysicalSky::kMsLutH);
	lut2D(Lut::SkyView, PhysicalSky::kSvLutW, PhysicalSky::kSvLutH);
	lut2D(Lut::DiskPhase, PhysicalSky::kDiskPhaseLutSize, 3, DXGI_FORMAT_R32G32B32A32_FLOAT);
	const D3D11_TEXTURE3D_DESC apDesc{ .Width = PhysicalSky::kApLutW, .Height = PhysicalSky::kApLutH, .Depth = PhysicalSky::kApLutD, .MipLevels = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	SkyTextures().ap = DeclareTexture3D(std::string(kApLutId), Dependencies{}, [apDesc](const Inputs&) { return apDesc; }, LutOptions(Lut::AerialPerspective));
	PublishedResources::Publish(kApLutId, *SkyTextures().ap);

	// The next frame's reflection faces read them too.
	const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History, .birth = Birth::Zero() };
	SkyTextures().skyTail = fixed2D(kSkyTailId, PhysicalSky::kSvLutW, PhysicalSky::kSvLutH, DXGI_FORMAT_R16G16B16A16_FLOAT, history);
	// Every version is born zero, which is no shadow.
	auto shadowDesc = a_main;
	shadowDesc.Format = DXGI_FORMAT_R8_UNORM;
	shadowDesc.MipLevels = 1;
	shadowDesc.Usage = D3D11_USAGE_DEFAULT;
	shadowDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	shadowDesc.CPUAccessFlags = shadowDesc.MiscFlags = 0;
	SkyTextures().apShadow = DeclareTexture2D(std::string(kApShadowId), RenderSized(shadowDesc), history);
	PublishedResources::Publish(kApShadowId, *SkyTextures().apShadow);
}

void PhysicalSkyPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	for (std::uint32_t i = 0; i < kLutGens; ++i) {
		const auto value = std::to_wstring(i);
		next->lutPrograms[i] = RenderGraph::Programs::Queue("PhysicalSky", ComputeProgram::Desc{ .source = kLutShader, .constantWords = kLutGenWords + (static_cast<Lut>(i) == Lut::SkyView ? 1u : 0u), .defines = { { L"LUTGEN", value } } });
	}
	next->diskPhaseProgram = RenderGraph::Programs::Queue("PhysicalSky", ComputeProgram::Desc{ .source = kDiskPhaseShader, .constantWords = kDiskPhaseWords });
	// The sky view repeats around the horizon.
	auto skyView = ShaderBindings::SamplerDescOf(ShaderBindings::SamplerPreset::LinearClamp);
	skyView.addressU = rhi::AddressMode::Wrap;
	next->samplers = { ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp), ShaderBindings::CreateSampler(skyView),
		ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap) };
	if (!std::ranges::all_of(next->samplers, [](const auto& a_sampler) { return static_cast<bool>(a_sampler); }))
		Fatal("the LUT samplers could not be made");

	next->shadowFull = RenderGraph::Programs::Queue("PhysicalSky", ComputeProgram::Desc{ .source = kShadowAccumShader, .constantWords = kShadowAccumWords });
	next->shadowHalf = RenderGraph::Programs::Queue("PhysicalSky",
		ComputeProgram::Desc{ .source = kShadowAccumShader, .constantWords = kShadowAccumWords, .defines = { { L"HALF_RES", L"" } } });
	next->applyAp = RenderGraph::Programs::Queue("PhysicalSky", ComputeProgram::Desc{ .source = kApplyApShader, .constantWords = kApplyApWords });
	next->skyTail = RenderGraph::Programs::Queue("PhysicalSky",
		ComputeProgram::Desc{ .source = kLutShader, .constantWords = kSkyTailWords, .defines = { { L"LUTGEN", L"2" }, { L"SKY_TAIL", L"" } } });
	impl = next;
	next->DeclareClients(next);
}

const org::OwnedDescriptorBinding& PhysicalSkyPasses::SamplerOf(Sampler a_sampler) const
{
	return impl->samplers[static_cast<std::size_t>(a_sampler)];
}

void PhysicalSkyPasses::GenerateLuts(PhysicalSky& a_feature)
{
	// Until the first revision holds the client the LUTs are not written, which is before the world.
	if (!IsActive())
		return;
	impl->luts = true;
	if (a_feature.atmosphereLutCache.Update(PhysicalSkyLut::MakeAtmosphereLutKey(a_feature.cbData)))
		impl->atmosphereShot.Request();
}

void PhysicalSkyPasses::AccumShadow(const PhysicalSky& a_feature)
{
	if (!IsActive())
		return;
	auto& state = *impl;
	state.shadow.reset();
	ShadowLatch latch{};
	if (!globals::state->isMapMenuOpen) {
		const auto& shadow = Deferred::Sun();
		latch.light = shadow.light;
		// No light without a map, so the shader does not read another frame's.
		latch.lightCount = shadow.map ? 1u : 0u;
	} else {
		// The map menu has no shadows.
		latch.clear = 1;
	}

	const bool half = a_feature.settings.halfResApShadow && !latch.clear;
	// The render size, which a texture of an older revision can be smaller than.
	const auto extent = RenderGraph::Frame::Revision::Adopted().Extent(SkyTextures().apShadow);
	std::uint32_t width = (std::min)(static_cast<std::uint32_t>(a_feature.cbData.frameDim.x), extent[0]);
	std::uint32_t height = (std::min)(static_cast<std::uint32_t>(a_feature.cbData.frameDim.y), extent[1]);
	if (half) {
		width = (width + 1u) / 2u;
		height = (height + 1u) / 2u;
	}
	state.shadow = Impl::ShadowRun{ latch, half, { (width + 7u) >> 3, (height + 7u) >> 3 } };
}

void PhysicalSkyPasses::GenerateSkyTail()
{
	if (IsActive())
		impl->tail = true;
}

void PhysicalSkyPasses::StageComposite()
{
	// ViewAtmosphere's medium replaces the aerial perspective, and this pass has no medium.
	if (IsActive() && !globals::features::viewAtmosphere.IsPrepared())
		impl->compositeFrame = RenderGraph::FrameClock::BeginFrame();
}
