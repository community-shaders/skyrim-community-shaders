#include "RealRainPasses.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExponentialHeightFog/ExponentialHeightFogPasses.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/RealRain.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Logging.h"

#include "../../../features/Real Rain/Shaders/RealRain/SkyTableList.hlsli"

#include <Render/LatchBlock.h>

#include <initializer_list>
#include <optional>
#include <vector>

namespace
{
	using Anchor = FrameAnchors::Anchor;
	using Bind = RenderGraph::AnchorPasses::Bind;
	namespace Frame = RenderGraph::Frame;
	namespace Targets = RenderGraph::Engine::Targets;

	constexpr const char* kClientId = "cs.real-rain";
	constexpr const char* kSkyTableShader = "RealRain/DropSkyLight.hlsl";
	constexpr const char* kLayersShader = "RealRain/Layers.hlsl";
	constexpr const char* kCurtainsShader = "RealRain/Curtains.hlsl";

	// Mirrors RainLayers::FieldScale in Layers.hlsl and RainCurtains::Scale in Curtains.hlsl
	constexpr std::uint32_t kQuarter = 4;
	constexpr std::uint32_t kFieldSlices = 4;      // Mirrors TexShellFields in Layers.hlsl
	constexpr std::uint32_t kSkyTableWidth = 64;   // Mirrors Raindrop::SkyTableSize in DropLight.hlsli
	constexpr std::uint32_t kSkyTableHeight = 32;  //
	constexpr std::uint32_t kShellSegments = 64;
	constexpr std::uint32_t kShellVertices = kShellSegments * 6;
	constexpr std::uint32_t kGroup = 8;
	constexpr float kHistoryWeight = 0.9f;  // Share of the history kept at kHistoryRate
	constexpr float kHistoryRate = 60.0f;   // Frames per second that share was set for

	// The push blocks of the shaders' resource lists: the shared constants, the sampler, two latches, then one handle an entry
	constexpr std::uint32_t kCommonWords = SharedConstants::kWords + 1 + 2 + 2;
	constexpr std::uint32_t kSkyTableWords = kCommonWords + 1;
	constexpr std::uint32_t kFieldsWords = kCommonWords + 2;
	constexpr std::uint32_t kShellsWords = kCommonWords + 6;
	constexpr std::uint32_t kTraceWords = kCommonWords + 3;
	constexpr std::uint32_t kCompositeWords = kCommonWords + 4;

	/** @brief Mirrors RainPassValues in RainOrg.hlsli. */
	struct PassValues
	{
		std::array<float, 16> occlusion{};
		float cubeSize = 0.0f;
		float occlusionSize = 0.0f;
		float historyWeight = 0.0f;
		float padding = 0.0f;
	};
	static_assert(sizeof(PassValues) == 80);  // RAIN_DRIFT_TABLE_OFFSET in RainOrg.hlsli

	enum GateEntry : std::uint32_t
	{
		kSkyTableEntry,
		kTraceEntry,
		kCompositeEntry,
		kHistoryEntry,
		kFieldsEntry,
		kShellsEntry,
		kGateEntries
	};

	struct Wanted
	{
		bool shells = false;
		bool curtains = false;

		bool operator==(const Wanted&) const = default;
	};

	/** @brief A change starts a new revision. */
	struct Seen
	{
		Wanted wanted;
		bool raining = false;
		bool storm = false;  ///< The curtains have rain to show: gusts and thunder

		bool operator==(const Seen&) const = default;
	};

	/** @brief Null for the parts not wanted. */
	struct Programs
	{
		std::shared_ptr<const ComputeProgram> skyTable, trace, fields;
		std::shared_ptr<const RasterProgram> composite, shells;
	};

	struct ProgramsKey
	{
		Wanted wanted;
		std::array<DXGI_FORMAT, 2> formats{};

		bool operator==(const ProgramsKey&) const = default;
	};

	/**
	 * @brief Leaves out the weather: rain that starts or stops only resizes the textures and moves the gates, so no graph is
	 * built for it.
	 */
	struct ClientKey
	{
		std::shared_ptr<const Programs> programs;
		Wanted wanted;

		bool operator==(const ClientKey&) const = default;
	};

	struct PendingRun
	{
		PassValues values;
		Wanted drawn;
		std::span<const DirectX::XMFLOAT4> drift;  ///< The shells' drift table, for a run that draws them
	};

	std::vector<std::pair<std::wstring, std::wstring>> ProgramDefines(std::initializer_list<const char*> a_own)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		if (globals::features::physicalSky.loaded)
			defines.emplace_back("PHYSICAL_SKY", "");
		if (globals::features::exponentialHeightFog.loaded)
			defines.emplace_back("EXP_HEIGHT_FOG", "");
		for (const char* define : a_own)
			defines.emplace_back(define, "");
		return RenderGraph::AnchorPasses::Defines(defines);
	}

	ComputeProgram::Desc ComputeDesc(const char* a_source, std::uint32_t a_words, std::initializer_list<const char*> a_defines)
	{
		return { .source = a_source, .constantWords = a_words, .defines = ProgramDefines(a_defines) };
	}

	RasterProgram::Desc RasterDesc(const char* a_source, std::uint32_t a_words, std::initializer_list<const char*> a_defines, const std::array<DXGI_FORMAT, 2>& a_formats)
	{
		// The refractive drops' blending, over kMAIN and the TAA mask
		const rhi::BlendAttachment blend{ .enable = true,
			.srcColor = rhi::BlendFactor::SrcAlpha,
			.dstColor = rhi::BlendFactor::InvSrcAlpha,
			.srcAlpha = rhi::BlendFactor::One,
			.dstAlpha = rhi::BlendFactor::InvSrcAlpha };
		return { .pixelSource = a_source,
			.languageVersion = L"2018",
			.constantWords = a_words,
			.defines = ProgramDefines(a_defines),
			.targets = { { .format = rhi::helpers::ToRHI(a_formats[0]), .blend = blend }, { .format = rhi::helpers::ToRHI(a_formats[1]), .blend = blend } } };
	}

	std::array<std::uint32_t, 2> QuarterOf(const Frame::Vars::Extent2D& a_render)
	{
		return { std::max((a_render.width + kQuarter - 1) / kQuarter, 1u), std::max((a_render.height + kQuarter - 1) / kQuarter, 1u) };
	}

	D3D11_TEXTURE2D_DESC TextureDesc(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_slices = 1)
	{
		return { .Width = a_width,
			.Height = a_height,
			.MipLevels = 1,
			.ArraySize = a_slices,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	}

	constexpr std::uint32_t Groups(std::uint32_t a_size) { return (a_size + kGroup - 1) / kGroup; }
}

struct RealRainPasses::Impl
{
	org::OwnedDescriptorBinding sampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;

	Frame::Observed<Seen> seen{ "RealRain.Seen" };
	Frame::DeclaredProgram<Programs> programs;

	Frame::DeclaredTexture2D skyTable, curtains, curtainHistory, shellFields;
	Frame::DeclaredClientOf<const ClientKey> client;

	std::optional<PendingRun> pending;
	// A gap leaves a trace made with an older camera than the one the shaders reproject from.
	Frame::TemporalHistory traceHistory;

	static Wanted Drawn(const Seen* a_seen)
	{
		if (!a_seen || !a_seen->raining)
			return {};
		return { .shells = a_seen->wanted.shells, .curtains = a_seen->wanted.curtains && a_seen->storm };
	}

	Frame::Existence ExistsFor(bool Wanted::* a_part) const
	{
		return Frame::ExistsWhen(Frame::DependsOn(seen.Var()), [this, a_part](const Frame::Inputs& a_in) {
			const Wanted drawn = Drawn(seen.Get(a_in));
			return a_part ? drawn.*a_part : drawn.shells || drawn.curtains;
		});
	}

	ProgramsKey ProgramsKeyAt(const Frame::Inputs& a_in) const
	{
		ProgramsKey key;
		const auto* now = seen.Get(a_in);
		key.wanted = now ? now->wanted : Wanted{};
		key.formats = { Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMAIN, Targets::View::Rtv)),
			Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK, Targets::View::Rtv)) };
		return key;
	}

	/** @brief Any thread. Null when one failed, which is fatal. */
	static std::shared_ptr<const Programs> Build(const ProgramsKey& a_key)
	{
		auto built = std::make_shared<Programs>();
		bool ok = true;
		const auto load = [&](auto& a_out, const auto& a_desc) {
			a_out = RenderGraph::Programs::Load(a_desc);
			ok = ok && a_out;
		};
		if (a_key.wanted.shells || a_key.wanted.curtains)
			load(built->skyTable, ComputeDesc(kSkyTableShader, kSkyTableWords, { "CSHADER" }));
		if (a_key.wanted.shells) {
			load(built->fields, ComputeDesc(kLayersShader, kFieldsWords, { "CSHADER", "SHELL_FIELDS" }));
			auto shells = RasterDesc(kLayersShader, kShellsWords, {}, a_key.formats);
			shells.vertexSource = kLayersShader;
			load(built->shells, shells);
		}
		if (a_key.wanted.curtains) {
			load(built->trace, ComputeDesc(kCurtainsShader, kTraceWords, { "CSHADER", "CURTAINS_TRACE" }));
			load(built->composite, RasterDesc(kCurtainsShader, kCompositeWords, { "CURTAINS_COMPOSITE" }, a_key.formats));
		}
		return ok ? built : nullptr;
	}

	/** @brief The handle table every pass reads the sky, the clouds and the fog through: null views for what is not loaded. */
	static std::vector<Bind> SkyTable()
	{
		using Null = org::runtime::NullViewKind;
		const auto when = [](bool a_loaded, std::string_view a_id, Null a_null = Null::Texture2D) {
			return a_loaded ? Bind::Published(a_id) : Bind::Handle(DCLF::GpuTextures::Get().NullIndex(a_null));
		};
		const bool sky = globals::features::physicalSky.loaded;
		const bool medium = globals::features::viewAtmosphere.loaded;
		const bool fog = globals::features::exponentialHeightFog.loaded;
		// By the shader's names. The clouds' textures hold no clouds until a cloud run writes them.
		const auto TexTrLut = when(sky, PhysicalSkyPasses::kTransmittanceLutId);
		const auto TexSvLut = when(sky, PhysicalSkyPasses::kSkyViewLutId);
		const auto TexSkyTail = when(sky, PhysicalSkyPasses::kSkyTailId);
		const auto TexVolTr = when(sky, VolumetricCloudsPasses::kVolTrId);
		const auto TexVolLum = when(sky, VolumetricCloudsPasses::kVolLumId);
		const auto TexMediumCloudDepth = when(sky, VolumetricCloudsPasses::kVolAuxId);
		const auto TexVolCubeTr = when(sky, VolumetricCloudsPasses::kVolCubeTrId, Null::TextureCube);
		const auto TexVolCubeLum = when(sky, VolumetricCloudsPasses::kVolCubeLumId, Null::TextureCube);
		const auto TexVolCubeDepth = when(sky, VolumetricCloudsPasses::kVolCubeDepthId, Null::TextureCube);
		const auto ViewAtmosphereLuminance = when(medium, ViewAtmospherePasses::kLuminanceId, Null::Texture3D);
		const auto ViewAtmosphereTransmittance = when(medium, ViewAtmospherePasses::kTransmittanceId, Null::Texture3D);
		const auto ViewAtmosphereData = when(medium, ViewAtmospherePasses::kParametersId, Null::StructuredBuffer);
		const auto ExponentialHeightFogIntegratedLightScattering = when(fog, ExponentialHeightFogPasses::kNearIntegratedId, Null::Texture3D);
		const auto ExponentialHeightFogIntegratedLightScatteringFar = when(fog, ExponentialHeightFogPasses::kFarIntegratedId, Null::Texture3D);
#define RAIN_SKY_TABLE_BIND(N) N,
		return { RAIN_SKY_TABLE(RAIN_SKY_TABLE_BIND) };
#undef RAIN_SKY_TABLE_BIND
	}

	void MakeClient(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		const auto engine = [](Targets::TargetRef a_target) {
			auto texture = FrameAnchors::EngineTexture(a_target);
			if (!texture)
				Fatal("an engine target could not be imported");
			return texture;
		};
		const auto main = engine(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
		const auto taaMask = engine(FrameAnchors::Colour(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK));
		const auto underwater = engine(FrameAnchors::Colour(RE::RENDER_TARGETS::kUNDERWATER_MASK));
		// The main depth holds the water: a copy from before it would count drops down to the lake bed
		const auto depth = engine(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
		const auto occlusion = engine(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP));

		RenderGraph::AnchorPasses::Builder builder(Anchor::EngineDraws, kClientId, 0, latch, gate);
		const auto bindings = [&](std::initializer_list<Bind> a_own) {
			std::vector<Bind> all{ Bind::Shared(), Bind::Handle(sampler.Index()), Bind::Table(), Bind::Latch(0) };
			all.insert(all.end(), a_own);
			return all;
		};
		const auto dispatch = [&](std::string a_name, const std::shared_ptr<const ComputeProgram>& a_program, std::initializer_list<Bind> a_own, GateEntry a_entry) {
			builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = std::move(a_name), .program = a_program, .bindings = bindings(a_own), .gate = a_entry, .table = SkyTable() });
		};
		const auto draw = [&](std::string a_name, const std::shared_ptr<const RasterProgram>& a_program, std::initializer_list<Bind> a_own, GateEntry a_entry) {
			builder.Add(RenderGraph::AnchorPasses::Draw{ .name = std::move(a_name), .program = a_program, .bindings = bindings(a_own), .target = main, .extraTargets = { taaMask }, .gate = a_entry, .table = SkyTable() });
		};
		const auto& built = *a_key.programs;
		dispatch("sky-table", built.skyTable, { Bind::Uav(*skyTable) }, kSkyTableEntry);
		// The curtains first: they are behind the shells
		if (a_key.wanted.curtains) {
			dispatch("curtains.trace", built.trace, { Bind::Srv(depth), Bind::Srv(*curtainHistory), Bind::Uav(*curtains) }, kTraceEntry);
			draw("curtains.composite", built.composite, { Bind::Srv(depth), Bind::Srv(*curtains), Bind::Srv(underwater), Bind::Srv(*skyTable) }, kCompositeEntry);
			builder.Add(RenderGraph::AnchorPasses::Copy{ .name = "curtains.history",
				.source = RenderGraph::AnchorPasses::TextureOf(*curtains),
				.target = RenderGraph::AnchorPasses::TextureOf(*curtainHistory),
				.gate = kHistoryEntry });
		}
		if (a_key.wanted.shells) {
			dispatch("shells.fields", built.fields, { Bind::Srv(depth), Bind::UavArray(RenderGraph::AnchorPasses::TextureOf(*shellFields)) }, kFieldsEntry);
			draw("shells", built.shells,
				{ Bind::Srv(depth), Bind::Srv(occlusion), Bind::Srv(underwater), Bind::SrvArray(RenderGraph::AnchorPasses::TextureOf(*shellFields)), Bind::Srv(*skyTable),
					globals::features::skylighting.loaded ? Bind::Published(SkylightingPasses::kZenithId) : Bind::Handle(DCLF::GpuTextures::Get().NullIndex()) },
				kShellsEntry);
		}
		a_client.id = kClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(kName);
		a_client.registerResources = [this](org::RenderGraph& a_graph) {
			skyTable->Register(a_graph);
			curtains->Register(a_graph);
			curtainHistory->Register(a_graph);
			shellFields->Register(a_graph);
		};
		a_client.commit = [this](const FrameAnchors::Point&) { Commit(); };
		logger::info("[ORG] Real Rain: shells {}, curtains {} for the next revision", a_key.wanted.shells, a_key.wanted.curtains);
	}

	void Commit()
	{
		if (!pending || !client.Held(Anchor::EngineDraws))
			return;
		const auto run = RenderGraph::RunGate::Current();
		const auto quarter = QuarterOf(Frame::Revision::Adopted().Get(Frame::Vars::RenderSize()));
		latch->WriteValue(run, 0, pending->values);
		gate->OpenDispatch(kSkyTableEntry, Groups(kSkyTableWidth), Groups(kSkyTableHeight));
		if (pending->drawn.curtains) {
			gate->OpenDispatch(kTraceEntry, Groups(quarter[0]), Groups(quarter[1]));
			gate->OpenDraw(kCompositeEntry);
			gate->OpenDispatch(kHistoryEntry, 1);
			FrameAnchors::AfterSubmit([this, version = Frame::Revision::Adopted().Version(curtainHistory)] {
				Frame::NoteWritten(curtainHistory, version);
				traceHistory.Written();
			});
		}
		if (pending->drawn.shells) {
			latch->Write(run, sizeof(PassValues), std::as_bytes(pending->drift));
			gate->OpenDispatch(kFieldsEntry, Groups(quarter[0]), Groups(quarter[1]));
			gate->OpenDraw(kShellsEntry, kShellVertices);
		}
	}

	void Declare()
	{
		using namespace Frame;
		const auto quarterSized = [](std::uint32_t a_slices) {
			return [a_slices](const Inputs& a_in) {
				const auto size = QuarterOf(a_in.Get(Vars::RenderSize()));
				return TextureDesc(size[0], size[1], a_slices);
			};
		};
		const auto options = [](GraphResources::Lifetime a_lifetime) { return GraphResources::Options{ .lifetime = a_lifetime, .versioned = true, .birth = Birth::Zero() }; };
		using enum GraphResources::Lifetime;
		skyTable = DeclareTexture2D("RealRain::DropSkyTable", Dependencies{}, [](const Inputs&) { return TextureDesc(kSkyTableWidth, kSkyTableHeight); }, options(Persistent), ExistsFor(nullptr));
		curtains = DeclareTexture2D("RealRain::Curtains", DependsOn(Vars::RenderSize()), quarterSized(1), options(Persistent), ExistsFor(&Wanted::curtains));
		curtainHistory = DeclareTexture2D("RealRain::CurtainHistory", DependsOn(Vars::RenderSize()), quarterSized(1), options(History), ExistsFor(&Wanted::curtains));
		shellFields = DeclareTexture2D("RealRain::ShellFields", DependsOn(Vars::RenderSize()), quarterSized(kFieldSlices), options(Persistent), ExistsFor(&Wanted::shells));
		programs = DeclareProgram(
			"RealRain::Layers", DependsOn(seen.Var()), [this](const Inputs& a_in) { return ProgramsKeyAt(a_in); }, Build);
		client = DeclareClient<ClientKey, const ClientKey>(
			kClientId, DependsOn(seen.Var()),
			[this](const Inputs& a_in) -> std::optional<ClientKey> {
				const auto* now = seen.Get(a_in);
				if (!now || (!now->wanted.shells && !now->wanted.curtains))
					return std::nullopt;
				return ClientKey{ programs.For(a_in), now->wanted };
			},
			[this](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<const ClientKey> {
				MakeClient(a_key, a_client);
				return std::make_shared<const ClientKey>(a_key);
			});
	}
};

RealRainPasses::RealRainPasses() = default;
RealRainPasses::~RealRainPasses() = default;

void RealRainPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	state->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	state->latch = RenderGraph::MakeLatch("cs.real-rain.latch", static_cast<std::uint32_t>(sizeof(PassValues) + RainModel::MotionHistory::kTableSize * sizeof(float4)));
	state->gate = RenderGraph::RunGate::Create("cs.real-rain.gate", kGateEntries);
	state->Declare();
	impl = std::move(state);
}

void RealRainPasses::Prepass()
{
	if (!impl)
		return;
	const auto& rain = globals::features::realRain;
	const auto& frame = rain.GetFrame();
	const auto* block = Snapshot::CurrentBlock<RealRain::Block>();
	Seen seen;
	seen.wanted = { .shells = frame.Enable && rain.settings.Layers, .curtains = frame.Enable && rain.settings.Curtains && rain.settings.Gusts };
	seen.raining = block && block->raining;
	seen.storm = (seen.wanted.shells || seen.wanted.curtains) && seen.raining && frame.Gust.w > 0.0f && frame.CurtainStrength > 0.0f;
	impl->seen.Observe(seen);
}

void RealRainPasses::Draw(const Rain& a_rain)
{
	if (!impl)
		return;
	const Wanted drawn = Impl::Drawn(impl->seen.Adopted());
	if (!impl->client.Adopted() || (!drawn.shells && !drawn.curtains))
		return;
	auto& rain = globals::features::realRain;
	PendingRun run{ .drawn = drawn };
	run.values.occlusion = a_rain.occlusion;
	run.values.occlusionSize = a_rain.occlusionSize;
	run.values.cubeSize = a_rain.cubeSize;
	if (drawn.curtains && impl->traceHistory.Valid() && Frame::Revision::Adopted().Written(impl->curtainHistory)) {
		// The same trail in time at any frame rate
		const float seconds = rain.GetFrameSeconds();
		run.values.historyWeight = seconds > 0.0f ? std::pow(kHistoryWeight, std::min(seconds * kHistoryRate, 60.0f)) : kHistoryWeight;
	}
	if (drawn.shells)
		run.drift = rain.BuildDriftTable();
	impl->pending = run;
	const auto result = FrameAnchors::Tap(kClientId);
	impl->pending.reset();
	if (!result) {
		static Util::ReasonLog s_missed("[ORG] Real Rain: the shells and curtains did not run this frame");
		s_missed.Report(result.status == FrameAnchors::RunStatus::Idle    ? "idle (the schedule does not hold them)" :
						result.status == FrameAnchors::RunStatus::Refused ? "refused" :
																			"their epoch failed");
	}
}
