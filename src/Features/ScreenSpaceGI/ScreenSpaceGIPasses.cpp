
#include "ScreenSpaceGIPasses.h"

#include "Deferred.h"
#include "Features/ScreenSpaceGI.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FileTexture.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"
#include "Utils/Game.h"

#include <Render/OwnedDescriptorBinding.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	namespace AnchorPasses = RenderGraph::AnchorPasses;
	namespace Frame = RenderGraph::Frame;
	namespace Vars = RenderGraph::Frame::Vars;
	using AnchorPasses::Bind;

	constexpr const char* kClientId = "cs.ssgi";
	constexpr std::string_view kNoiseId = "SSGI::Noise";
	constexpr std::uint32_t kMips = 5;
	// Below Subsurface Scattering's keys (199-202): SSGI runs first.
	constexpr std::int32_t kOrderFirst = 100;

	/** @brief In the order they run. */
	enum Step : std::uint32_t
	{
		kPrefilterDepths,
		kRadianceDisocc,
		kPrefilterRadiance,
		kPrefilterNormal,
		kGi,
		kBlur,
		kUpsample,
		kSteps
	};

	struct StepInfo
	{
		const char* name;
		const char* source;
		std::uint32_t views;  // SRV and UAV entries after the SHARED, constants and sampler entries
		bool internal;        // covers InternalSize, else the render size
		std::uint32_t tile;   // the texels of a group, along each axis
	};

	constexpr std::array<StepInfo, kSteps> kStepInfo{ {
		{ "prefilter-depths", "ScreenSpaceGI/prefilterDepths.cs.hlsl", 1 + kMips, false, 16 },
		{ "radiance-disocc", "ScreenSpaceGI/radianceDisocc.cs.hlsl", 11 + 6, true, 8 },
		{ "prefilter-radiance", "ScreenSpaceGI/prefilterRadiance.cs.hlsl", 1 + kMips, true, 16 },
		{ "prefilter-normal", "ScreenSpaceGI/prefilterNormal.cs.hlsl", 1 + kMips, true, 16 },
		{ "gi", "ScreenSpaceGI/gi.cs.hlsl", 10 + 6, true, 8 },
		{ "blur", "ScreenSpaceGI/blur.cs.hlsl", 5 + 3, true, 8 },
		{ "upsample", "ScreenSpaceGI/upsample.cs.hlsl", 5 + 4, false, 8 },
	} };

	// The shared handles, the constants' handle, point and linear samplers, then the views.
	constexpr std::uint32_t kFixedWords = SharedConstants::kWords + 1 + 2;

	/** @brief One revision's shape settings. */
	struct Config
	{
		int resolutionMode = 0;
		bool enabled = false;
		bool gi = false;
		bool specular = false;
		bool temporal = false;
		bool blur = false;

		bool operator==(const Config&) const = default;

		bool FullRes() const { return resolutionMode == 0; }
		static Config For(const Frame::Inputs& a_in)
		{
			const auto& settings = globals::features::screenSpaceGI.settings;
			return { std::clamp(a_in.Get(settings.ResolutionMode), 0, 2), a_in.Get(settings.Enabled), a_in.Get(settings.EnableGI),
				a_in.Get(settings.EnableExperimentalSpecularGI), a_in.Get(settings.EnableTemporalDenoiser), a_in.Get(settings.EnableBlur) };
		}
	};

	/** @brief What the programs' defines come from. Enabled and blur add none. */
	struct ProgramConfig
	{
		int resolutionMode = 0;
		bool temporal = false;
		bool gi = false;
		bool specular = false;

		bool operator==(const ProgramConfig&) const = default;

		static ProgramConfig Of(const Config& a_config) { return { a_config.resolutionMode, a_config.temporal, a_config.gi, a_config.specular }; }
	};

	std::vector<std::pair<std::string, std::string>> StepDefines(Step a_step, const ProgramConfig& a_config)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		if (a_step == kPrefilterDepths)
			defines.emplace_back("LINEAR_FILTER", "");
		if (a_config.resolutionMode == 1)
			defines.emplace_back("HALF_RES", "");
		if (a_config.resolutionMode == 2)
			defines.emplace_back("QUARTER_RES", "");
		if (a_config.temporal)
			defines.emplace_back("TEMPORAL_DENOISER", "");
		if (a_config.gi)
			defines.emplace_back("GI", "");
		if (a_config.specular)
			defines.emplace_back("GI_SPECULAR", "");
		return defines;
	}

	/** @brief The upsample only below full resolution. The blur is built always, since blur adds no define. */
	bool BuildsStep(const ProgramConfig& a_config, std::uint32_t a_step)
	{
		return !(a_step == kUpsample && a_config.resolutionMode == 0);
	}

	/** @brief Only gi.cs's GI path reads the prefiltered radiance. */
	bool UsesStep(const Config& a_config, std::uint32_t a_step)
	{
		return !(a_step == kBlur && !a_config.blur) && !(a_step == kUpsample && a_config.FullRes()) && !(a_step == kPrefilterRadiance && !a_config.gi);
	}

	/** @brief The chain's programs for one define set. Null where a step is not built. */
	struct ChainPrograms
	{
		std::array<std::shared_ptr<const ComputeProgram>, kSteps> steps;
	};

	/** @brief On the programs lane. Null, logged, on failure. */
	std::shared_ptr<const ChainPrograms> LoadPrograms(const ProgramConfig& a_config)
	{
		auto programs = std::make_shared<ChainPrograms>();
		for (std::uint32_t step = 0; step < kSteps; ++step) {
			if (!BuildsStep(a_config, step))
				continue;
			programs->steps[step] = RenderGraph::Programs::Load(ComputeProgram::Desc{ .source = kStepInfo[step].source,
				.constantWords = kFixedWords + kStepInfo[step].views,
				.defines = AnchorPasses::Defines(StepDefines(static_cast<Step>(step), a_config)) });
			if (!programs->steps[step]) {
				logger::error("[ORG] Screen Space GI: {} could not be built", kStepInfo[step].source);
				return nullptr;
			}
		}
		return programs;
	}

	/** @brief What the chain reads. */
	struct EngineInputs
	{
		FrameAnchors::Texture depth, main, normalRoughness, motionVectors, noise;

		bool operator==(const EngineInputs&) const = default;
		explicit operator bool() const { return depth && main && normalRoughness && motionVectors && noise; }
	};

	EngineInputs InputsWith(const FrameAnchors::Texture& a_noise)
	{
		EngineInputs inputs;
		// The final opaque depth, which DeferredPasses copies before its anchor.
		inputs.depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		inputs.main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kMAIN));
		inputs.normalRoughness = FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS));
		inputs.motionVectors = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kMOTION_VECTOR));
		inputs.noise = a_noise;
		return inputs;
	}

	/** @brief The render size, which is the world's engine targets' size too. */
	Vars::Extent2D RenderSizeFor(const Frame::Inputs& a_in)
	{
		const auto size = a_in.Get(Vars::RenderSize());
		return { (std::max)(size.width, 1u), (std::max)(size.height, 1u) };
	}

	/** @brief The render size shifted down by the resolution mode, as INTERNAL_TEX_DIM in common.hlsli. */
	Vars::Extent2D InternalSize(const Vars::Extent2D& a_render, int a_resolutionMode)
	{
		const auto shift = static_cast<std::uint32_t>(a_resolutionMode);
		return { (std::max)(a_render.width >> shift, 1u), (std::max)(a_render.height >> shift, 1u) };
	}

	/** @brief The size of a texture with kMips mips, as in common.hlsli: whole groups of the prefilters, so every mip is half the one before it. */
	Vars::Extent2D ChainSize(const Vars::Extent2D& a_size)
	{
		return { (a_size.width + 15) & ~15u, (a_size.height + 15) & ~15u };
	}

	/** @brief The composite's inputs, and the order of their published ids. */
	enum Output : std::uint32_t
	{
		kAo,
		kY,
		kCoCg,
		kSpecular,
		kOutputs
	};

	struct OutputInfo
	{
		const char* name;         // the published texture
		const char* partnerName;  // its partner: the history below full resolution, and AO's history at it too
		const char* scratchName;  // the scratch at full resolution, a declared transient
		DXGI_FORMAT format;
		std::string_view id;
	};

	constexpr std::array<OutputInfo, kOutputs> kOutputInfo{ {
		// 8-bit history stalls the temporal AO blend.
		{ "SSGI::AO", "SSGI::AOPartner", "SSGI::AOScratch", DXGI_FORMAT_R16_UNORM, ScreenSpaceGIPasses::kAoId },
		{ "SSGI::IlY", "SSGI::IlYPartner", "SSGI::IlYScratch", DXGI_FORMAT_R16G16B16A16_FLOAT, ScreenSpaceGIPasses::kYId },
		{ "SSGI::IlCoCg", "SSGI::IlCoCgPartner", "SSGI::IlCoCgScratch", DXGI_FORMAT_R16G16_FLOAT, ScreenSpaceGIPasses::kCoCgId },
		{ "SSGI::GiSpecular", "SSGI::GiSpecularPartner", "SSGI::GiSpecularScratch", DXGI_FORMAT_R16G16B16A16_FLOAT, ScreenSpaceGIPasses::kSpecularId },
	} };

	/**
	* @brief Declared at setup and kept. A texture whose settings are off is one texel.
	*
	* At full resolution each published output is also the history, and the chain reprojects into a scratch, which the disocclusion pass
	* writes and GI reads. Below it the partner is the history and the upsample writes the output. AO's history is linear and its output is
	* resolved, so its partner is the history at every resolution, and GI writes the resolved output. The accumulation, the previous
	* geometry and the partners are InternalSize, the outputs and the scratch render size.
	* The prefilters write the working depth (render size), the normal and the radiance (InternalSize) as whole mip chains (ChainSize).
	* No texture is made per registration: it would get new descriptor slots with each size, which NVIDIA's D3D12 driver does not follow
	* (OpenRenderGraph/DriverWorkarounds.h).
	*/
	struct Fixed
	{
		Frame::DeclaredTexture2D accum, prevGeo;
		std::array<Frame::DeclaredTexture2D, kOutputs> outputs, partners, scratch;
		Frame::DeclaredTexture2D workingDepth, normal, radiance;
		Frame::DeclaredTexture2D radianceTemp, accumScratch, yBlurInput, coCgBlurInput;
		org::OwnedDescriptorBinding pointSampler, linearSampler;
	};

	/** @brief What the client is made for. There is none while SSGI is off or before its inputs are found. */
	struct Shape
	{
		Config config;
		std::shared_ptr<const ChainPrograms> programs;
		EngineInputs inputs;

		bool operator==(const Shape&) const = default;
	};

	/** @brief In the shader's list order after the fixed entries. A texture the permutation does not touch is handle 0. */
	std::vector<Bind> StepBinds(const Fixed& a_fixed, const Shape& a_shape, Step a_step)
	{
		const auto& f = a_fixed;
		const auto& in = a_shape.inputs;
		const auto& config = a_shape.config;
		// The history, which the next frame's disocclusion pass reads. AO has its own at every resolution.
		const auto& history = config.FullRes() ? f.outputs : f.partners;
		const auto& ao = f.partners[kAo];
		// Written by the disocclusion pass and, below full resolution, by the upsample.
		const auto& scratch = config.FullRes() ? f.scratch : f.outputs;
		const auto srv = [](const Frame::DeclaredTexture2D& a_texture, bool a_used = true) { return a_used ? Bind::Srv(*a_texture) : Bind::Unused(); };
		const auto uav = [](const Frame::DeclaredTexture2D& a_texture, bool a_used = true) { return a_used ? Bind::Uav(*a_texture) : Bind::Unused(); };
		const auto prefilter = [](Bind a_input, const Frame::DeclaredTexture2D& a_chain) {
			std::vector<Bind> binds{ std::move(a_input) };
			for (std::uint32_t mip = 0; mip < kMips; ++mip)
				binds.push_back(Bind::Uav(*a_chain, mip));
			return binds;
		};
		switch (a_step) {
		case kPrefilterDepths:
			return prefilter(Bind::Srv(in.depth), f.workingDepth);
		case kRadianceDisocc:
			// The scene depth masks the sky out of the radiance.
			return { Bind::Srv(in.main), srv(f.workingDepth), Bind::Srv(in.normalRoughness), srv(f.prevGeo), Bind::Srv(in.motionVectors),
				srv(f.accum), srv(ao), srv(history[kY]), srv(history[kCoCg]), srv(history[kSpecular], config.specular), Bind::Srv(in.depth),
				uav(f.radianceTemp), uav(f.accumScratch), uav(scratch[kAo]), uav(scratch[kY]),
				uav(scratch[kCoCg]), uav(scratch[kSpecular], config.specular) };
		case kPrefilterRadiance:
			return prefilter(srv(f.radianceTemp), f.radiance);
		case kPrefilterNormal:
			return prefilter(Bind::Srv(in.normalRoughness), f.normal);
		case kGi:
			// With the blur, GI writes the blur's inputs, and the blur writes the history. At full resolution GI also writes the resolved AO,
			// which the upsample does below it.
			return { srv(f.workingDepth), Bind::Srv(in.normalRoughness), srv(f.radiance, config.gi), Bind::Srv(in.noise), srv(f.accumScratch),
				srv(scratch[kY]), srv(scratch[kCoCg]), srv(scratch[kSpecular], config.specular), srv(f.normal), srv(scratch[kAo]),
				uav(ao), uav(config.blur ? f.yBlurInput : history[kY]), uav(config.blur ? f.coCgBlurInput : history[kCoCg]), uav(history[kSpecular], config.specular),
				uav(f.prevGeo), uav(f.outputs[kAo], config.FullRes()) };
		case kBlur:
			return { srv(f.workingDepth), Bind::Srv(in.normalRoughness), srv(f.accumScratch), srv(f.yBlurInput),
				srv(f.coCgBlurInput), uav(f.accum), uav(history[kY]), uav(history[kCoCg]) };
		case kUpsample:
			return { srv(f.workingDepth), srv(ao), srv(history[kY]), srv(history[kCoCg]), srv(history[kSpecular], config.specular),
				uav(scratch[kAo]), uav(scratch[kY]), uav(scratch[kCoCg]), uav(scratch[kSpecular], config.specular) };
		default:
			return {};
		}
	}
}

struct ScreenSpaceGIPasses::Impl
{
	std::shared_ptr<const Fixed> fixed;
	Frame::DeclaredProgram<ChainPrograms> programs;
	Frame::DeclaredClient client;
	std::unique_ptr<GraphResources::Texture2D> noiseTexture;
	FrameAnchors::Texture noise;
	// The snapshot's map menu is open over a flat world map. SSGI is off while it is.
	Frame::Observed<bool> flatWorldMap{ "ScreenSpaceGI.FlatWorldMap" };
	Frame::TemporalHistory history;

	/** @brief The settings' configuration, off while a flat world map is open. */
	Config ConfigFor(const Frame::Inputs& a_in) const
	{
		auto config = Config::For(a_in);
		const auto* flatMap = flatWorldMap.Get(a_in);
		config.enabled = config.enabled && !(flatMap && *flatMap);
		return config;
	}

	std::optional<Shape> KeyFor(const Frame::Inputs& a_in) const
	{
		Shape shape;
		const auto config = ConfigFor(a_in);
		// Off: no client (the anchors take none without passes), and the outputs are one texel, born zero.
		if (!config.enabled)
			return std::nullopt;
		auto inputs = InputsWith(noise);
		if (!inputs)
			Fatal("an input has no slot or could not be imported");
		shape.config = config;
		shape.programs = programs.For(a_in);
		shape.inputs = std::move(inputs);
		return shape;
	}

	bool MakeClient(const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		const auto& config = a_shape.config;
		AnchorPasses::Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, kOrderFirst);
		const auto run = builder.EachRun([this, config] { return RunValues(config); });
		for (std::uint32_t step = 0; step < kSteps; ++step) {
			if (!UsesStep(config, step))
				continue;
			std::vector<Bind> binds{ Bind::Shared(), Bind::Constants<ScreenSpaceGI::SSGICB>(), Bind::Handle(fixed->pointSampler.Index()), Bind::Handle(fixed->linearSampler.Index()) };
			for (auto& bind : StepBinds(*fixed, a_shape, static_cast<Step>(step)))
				binds.push_back(std::move(bind));
			const auto& info = kStepInfo[step];
			builder.Add(AnchorPasses::Dispatch{ .name = info.name, .program = a_shape.programs->steps[step], .bindings = std::move(binds), .prepare = [run, &info](AnchorPasses::Run<ScreenSpaceGI::SSGICB>& a_run) {
												   const auto& size = info.internal ? run->internal : run->render;
												   a_run.Dispatch(run->constants, { Util::DivideRoundUp(size.width, info.tile), Util::DivideRoundUp(size.height, info.tile) });
											   } });
		}
		// Without the blur, the next frame reads counts the disocclusion pass cannot write in place.
		if (!config.blur)
			builder.Add(AnchorPasses::CopyOf("keep-accumulation", *fixed->accumScratch, *fixed->accum, 0, 0));
		builder.Finish(a_client);
		logger::info("[ORG] Screen Space GI: a client for the next revision (resolution mode {}, GI {}, specular {}, temporal {}, blur {})",
			config.resolutionMode, config.gi, config.specular, config.temporal, config.blur);
		return true;
	}

	struct Run
	{
		ScreenSpaceGI::SSGICB constants;
		Vars::Extent2D render, internal;
	};

	/** @brief Once a run. One whose history does not fit accumulates nothing. */
	Run RunValues(const Config& a_config)
	{
		const auto extent = Frame::Revision::Adopted().Extent(fixed->outputs[kY]);
		const Vars::Extent2D render{ extent[0], extent[1] };
		// Another configuration keeps the history in other textures.
		std::uint32_t configKey = static_cast<std::uint32_t>(a_config.resolutionMode);
		for (const bool on : { a_config.gi, a_config.specular, a_config.temporal, a_config.blur })
			configKey = configKey * 2u + on;
		const Frame::TemporalHistory::Key historyKey{ render.width, render.height, configKey };
		FrameAnchors::AfterSubmit([this, historyKey] { history.Written(historyKey); });
		return { globals::features::screenSpaceGI.BuildConstants(float2{ static_cast<float>(render.width), static_cast<float>(render.height) }, history.Valid(historyKey)),
			render, InternalSize(render, a_config.resolutionMode) };
	}
};

ScreenSpaceGIPasses::ScreenSpaceGIPasses() = default;
ScreenSpaceGIPasses::~ScreenSpaceGIPasses() = default;

void ScreenSpaceGIPasses::Setup()
try {
	if (!BeginSetup())
		return;
	using Frame::DependsOn;
	const auto& s = globals::features::screenSpaceGI.settings;
	auto fixed = std::make_shared<Fixed>();
	fixed->pointSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::PointClamp);
	fixed->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);

	auto next = std::make_unique<Impl>();
	auto* self = next.get();
	// What Config::For reads. ConfigFor also reads the map's state, and the textures the render size.
	const auto configInputs = DependsOn(s.Enabled, s.EnableGI, s.EnableExperimentalSpecularGI, s.ResolutionMode, s.EnableTemporalDenoiser, s.EnableBlur);

	auto shapeInputs = configInputs;
	shapeInputs.push_back(Frame::DependencyOf(next->flatWorldMap.Var()));
	auto textureInputs = shapeInputs;
	textureInputs.push_back(Frame::DependencyOf(Vars::RenderSize()));

	struct Size
	{
		bool internal;       // InternalSize, else the render size
		bool chain = false;  // a mip chain (ChainSize)
	};
	constexpr Size kRender{ false }, kInternal{ true }, kRenderChain{ false, true }, kInternalChain{ true, true };
	// a_used: whether the configuration writes the texture. One that is not used is as small as its mips allow.
	const auto declare = [&](const char* a_name, DXGI_FORMAT a_format, GraphResources::Lifetime a_lifetime, Size a_size, bool (*a_used)(const Config&)) {
		return Frame::DeclareTexture2D(
			a_name, textureInputs,
			[=](const Frame::Inputs& a_in) -> D3D11_TEXTURE2D_DESC {
				const auto config = self->ConfigFor(a_in);
				Vars::Extent2D size{ 1, 1 };
				if (config.enabled && a_used(config)) {
					size = RenderSizeFor(a_in);
					if (a_size.internal)
						size = InternalSize(size, config.resolutionMode);
				}
				if (a_size.chain)
					size = ChainSize(size);
				return CD3D11_TEXTURE2D_DESC(a_format, size.width, size.height, 1, a_size.chain ? kMips : 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			},
			GraphResources::Options{ .lifetime = a_lifetime });
	};
	constexpr auto kHistory = GraphResources::Lifetime::History;
	constexpr auto kTransient = GraphResources::Lifetime::Transient;
	const auto always = [](const Config&) { return true; };
	const auto withGi = [](const Config& a_config) { return a_config.gi; };
	const auto withBlur = [](const Config& a_config) { return a_config.blur; };
	fixed->workingDepth = declare("SSGI::WorkingDepth", DXGI_FORMAT_R16_FLOAT, kTransient, kRenderChain, always);
	fixed->normal = declare("SSGI::Normal", DXGI_FORMAT_R8G8_UNORM, kTransient, kInternalChain, always);
	fixed->radiance = declare("SSGI::Radiance", DXGI_FORMAT_R11G11B10_FLOAT, kTransient, kInternalChain, withGi);
	fixed->radianceTemp = declare("SSGI::RadianceTemp", DXGI_FORMAT_R11G11B10_FLOAT, kTransient, kInternal, always);
	fixed->accumScratch = declare("SSGI::AccumFramesScratch", DXGI_FORMAT_R8_UNORM, kTransient, kInternal, always);
	fixed->yBlurInput = declare("SSGI::IlYBlurInput", DXGI_FORMAT_R16G16B16A16_FLOAT, kTransient, kInternal, withBlur);
	fixed->coCgBlurInput = declare("SSGI::IlCoCgBlurInput", DXGI_FORMAT_R16G16_FLOAT, kTransient, kInternal, withBlur);
	fixed->accum = declare("SSGI::AccumFrames", DXGI_FORMAT_R8_UNORM, kHistory, kInternal, always);
	fixed->prevGeo = declare("SSGI::PrevGeo", DXGI_FORMAT_R11G11B10_FLOAT, kHistory, kInternal, always);
	for (std::uint32_t i = 0; i < kOutputs; ++i) {
		const auto& info = kOutputInfo[i];
		// A partner is the history below full resolution, and AO's at every one. The scratch serves full resolution alone.
		bool (*output)(const Config&) = always;
		bool (*partner)(const Config&) = [](const Config& a_config) { return !a_config.FullRes(); };
		bool (*scratch)(const Config&) = [](const Config& a_config) { return a_config.FullRes(); };
		if (i == kAo)
			partner = always;
		if (i == kSpecular) {
			output = [](const Config& a_config) { return a_config.specular; };
			partner = [](const Config& a_config) { return a_config.specular && !a_config.FullRes(); };
			scratch = [](const Config& a_config) { return a_config.specular && a_config.FullRes(); };
		}
		fixed->outputs[i] = declare(info.name, info.format, kHistory, kRender, output);
		fixed->partners[i] = declare(info.partnerName, info.format, kHistory, kInternal, partner);
		fixed->scratch[i] = declare(info.scratchName, info.format, kTransient, kRender, scratch);
	}

	next->fixed = fixed;
	next->noiseTexture = RenderGraph::PublishFileTexture("Data\\Shaders\\ScreenSpaceGI\\fast_2uges.dds", kNoiseId);
	next->noise = AnchorPasses::TextureOf(*next->noiseTexture);
	next->programs = Frame::DeclareProgram(
		"ScreenSpaceGI::Chain", configInputs,
		[](const Frame::Inputs& a_in) { return ProgramConfig::Of(Config::For(a_in)); }, LoadPrograms);
	next->client = Frame::DeclareClient<Shape>(
		kClientId, std::move(shapeInputs), [self](const Frame::Inputs& a_in) { return self->KeyFor(a_in); },
		[self](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) { return self->MakeClient(a_shape, a_client); });
	for (std::uint32_t i = 0; i < kOutputs; ++i)
		PublishedResources::Publish(kOutputInfo[i].id, *fixed->outputs[i]);
	impl = std::move(next);
	const auto config = Config::For(Frame::Inputs(nullptr));
	const auto render = RenderSizeFor(Frame::Inputs(nullptr));
	logger::info(
		"[ORG] Screen Space GI runs on the render graph ({}x{}, {}, resolution mode {}, blur {}); its textures, programs and client "
		"follow the frame revisions",
		render.width, render.height, config.enabled ? "on" : "off", config.resolutionMode, config.blur);
} catch (const std::exception& e) {
	Fatal(fmt::format("setup threw: {}", e.what()));
}

void ScreenSpaceGIPasses::Prepass()
{
	if (!IsActive())
		return;
	const auto& snapshot = Snapshot::Current();
	impl->flatWorldMap.Observe(snapshot && snapshot->menus.map && globals::state->flatWorldMapLoaded);
}
