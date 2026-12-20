// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGScreenSpaceGI.h"

#include "Deferred.h"
#include "Features/ScreenSpaceGI.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#	include "RenderGraph/ProgramBuild.h"
#endif

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/OwnedDescriptorBinding.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <array>
#include <format>
#include <functional>
#include <map>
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
	constexpr const char* kNoiseName = "ssgi.noise";
	constexpr std::uint32_t kMips = 5;
	// Below Subsurface Scattering's keys (199-202), since the D3D11 frame runs SSGI first.
	constexpr std::int32_t kOrderFirst = 100;

	/** @brief In D3D11 order. Also each step's run gate entry. */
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
		std::uint32_t views;  // SRV and UAV entries after the SHARED, latch and sampler entries
	};

	constexpr std::array<StepInfo, kSteps> kStepInfo{ {
		{ "prefilter-depths", "ScreenSpaceGI/prefilterDepths.cs.hlsl", 1 + kMips },
		{ "radiance-disocc", "ScreenSpaceGI/radianceDisocc.cs.hlsl", 11 + 6 },
		{ "prefilter-radiance", "ScreenSpaceGI/prefilterRadiance.cs.hlsl", 1 + kMips },
		{ "prefilter-normal", "ScreenSpaceGI/prefilterNormal.cs.hlsl", 1 + kMips },
		{ "gi", "ScreenSpaceGI/gi.cs.hlsl", 10 + 6 },
		{ "blur", "ScreenSpaceGI/blur.cs.hlsl", 5 + 3 },
		{ "upsample", "ScreenSpaceGI/upsample.cs.hlsl", 5 + 4 },
	} };

	// Four shared constant handles, the latch handle and offset, point and linear samplers, then the views.
	constexpr std::uint32_t kFixedWords = 4 + 2 + 2;

	static_assert(sizeof(ScreenSpaceGI::SSGICB) % 16 == 0);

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
		/** @brief From a revision's values (or the newest written ones, with Inputs(nullptr)). */
		static Config For(const Frame::Inputs& a_in)
		{
			const auto& settings = globals::features::screenSpaceGI.settings;
			Config config{ std::clamp(a_in.Get(settings.ResolutionMode), 0, 2), a_in.Get(settings.Enabled), a_in.Get(settings.EnableGI),
				a_in.Get(settings.EnableExperimentalSpecularGI), a_in.Get(settings.EnableTemporalDenoiser), a_in.Get(settings.EnableBlur) };
			return config;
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

	/**
	* @brief As CompileComputeShaders gives them, with SSGI_INTERNAL_SIZE: the internal-size content is in textures of
	* InternalSize. The common defines are added at setup (ResolveDefines).
	*/
	std::vector<std::pair<std::string, std::string>> StepDefines(Step a_step, const ProgramConfig& a_config)
	{
		std::vector<std::pair<std::string, std::string>> defines{ { "SSGI_INTERNAL_SIZE", "" } };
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

	std::uint32_t ProgramKey(const ProgramConfig& a_config, std::uint32_t a_step)
	{
		return a_step | (static_cast<std::uint32_t>(a_config.resolutionMode) << 4) | (static_cast<std::uint32_t>(a_config.temporal) << 6) |
		       (static_cast<std::uint32_t>(a_config.gi) << 7) | (static_cast<std::uint32_t>(a_config.specular) << 8);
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

	using Defines = std::vector<std::pair<std::wstring, std::wstring>>;
	using DefineTable = std::map<std::uint32_t, Defines>;

	/**
	* @brief Render thread, at setup. Every step's defines for every resolution mode and define option, with the common
	* defines. Those read State, so they are resolved here and not on the programs lane.
	*/
	std::shared_ptr<const DefineTable> ResolveDefines()
	{
		auto table = std::make_shared<DefineTable>();
		for (int mode = 0; mode <= 2; ++mode) {
			for (std::uint32_t bits = 0; bits < 8; ++bits) {
				const ProgramConfig config{ mode, (bits & 4) != 0, (bits & 1) != 0, (bits & 2) != 0 };
				for (std::uint32_t step = 0; step < kSteps; ++step) {
					auto own = AnchorPasses::Defines(StepDefines(static_cast<Step>(step), config));
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
					(*table)[ProgramKey(config, step)] = RenderGraph::ProgramBuild::WithCommonDefines(own, L"cs_6_6");
#else
					(*table)[ProgramKey(config, step)] = std::move(own);
#endif
				}
			}
		}
		return table;
	}

	/** @brief The chain's programs for one define set. Null where a step is not built. */
	struct ChainPrograms
	{
		ProgramConfig config;
		std::array<std::shared_ptr<const ComputeProgram>, kSteps> steps;
	};

	/** @brief The programs lane. Null, logged, on failure. */
	std::shared_ptr<const ChainPrograms> LoadPrograms(rhi::Device a_device, const DefineTable& a_defines, const ProgramConfig& a_config)
	{
		auto programs = std::make_shared<ChainPrograms>();
		programs->config = a_config;
		for (std::uint32_t step = 0; step < kSteps; ++step) {
			if (!BuildsStep(a_config, step))
				continue;
			const auto found = a_defines.find(ProgramKey(a_config, step));
			if (found == a_defines.end()) {
				logger::error("[ORG] Screen Space GI: no defines for {} (resolution mode {})", kStepInfo[step].source, a_config.resolutionMode);
				return nullptr;
			}
			const ComputeProgram::Desc desc{ .source = kStepInfo[step].source,
				.constantWords = kFixedWords + kStepInfo[step].views,
				.defines = found->second,
				.commonDefines = false };
			programs->steps[step] = ComputeProgram::Load(a_device, desc);
			if (!programs->steps[step]) {
				logger::error("[ORG] Screen Space GI: {} could not be built", kStepInfo[step].source);
				return nullptr;
			}
		}
		return programs;
	}

	/** @brief What the chain reads: the engine's slots, stable for the session, and the noise texture. */
	struct EngineInputs
	{
		FrameAnchors::Texture depth, main, normalRoughness, motionVectors, noise;

		bool operator==(const EngineInputs&) const = default;
		explicit operator bool() const { return depth && main && normalRoughness && motionVectors && noise; }
	};

	/** @brief The noise texture's import, empty before the feature loads it. SetupResources loads it before Setup, once. */
	FrameAnchors::Texture NoiseInput()
	{
		auto& feature = globals::features::screenSpaceGI;
		if (!feature.texNoise)
			return {};
		return FrameAnchors::ImportTexture(fmt::format("cs.d3d11.{}", kNoiseName), { .texture = feature.texNoise->resource.get(), .srv = feature.texNoise->srv.get(), .immutable = true });
	}

	/** @brief The engine's slots with a_noise, and Deferred's forward colour target a_main. */
	EngineInputs InputsWith(const FrameAnchors::Texture& a_noise, std::uint32_t a_main)
	{
		EngineInputs inputs;
		// At DeferredPasses the D3D11 path's scene depth is already the final depth copy.
		inputs.depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		inputs.main = FrameAnchors::EngineTexture(FrameAnchors::Colour(a_main));
		inputs.normalRoughness = FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS));
		inputs.motionVectors = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kMOTION_VECTOR));
		inputs.noise = a_noise;
		return inputs;
	}

	/** @brief The display size: the engine targets' size. The engine target set writes it before the first declaration. */
	Vars::Extent2D SizeFor(const Frame::Inputs& a_in)
	{
		return a_in.Get(Vars::DisplaySize());
	}

	/** @brief The render size: everything the chain makes except the working depth holds content of it or of a fraction of it. */
	Vars::Extent2D RenderSizeFor(const Frame::Inputs& a_in)
	{
		const auto size = a_in.Get(Vars::RenderSize());
		return { (std::max)(size.width, 1u), (std::max)(size.height, 1u) };
	}

	/**
	* @brief The size of the textures that hold the chain's internal-size content: the render size shifted down by the
	* resolution mode, as INTERNAL_TEX_DIM in common.hlsli. At full resolution it is the render size, which the outputs
	* and the full-resolution scratch have too.
	*/
	Vars::Extent2D InternalSize(const Vars::Extent2D& a_render, int a_resolutionMode)
	{
		const auto shift = static_cast<std::uint32_t>(a_resolutionMode);
		return { (std::max)(a_render.width >> shift, 1u), (std::max)(a_render.height >> shift, 1u) };
	}

	D3D11_TEXTURE2D_DESC TextureDesc(DXGI_FORMAT a_format, UINT a_mips, const Vars::Extent2D& a_size)
	{
		return { .Width = a_size.width,
			.Height = a_size.height,
			.MipLevels = a_mips,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0 };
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
		const char* name;         // the published, exported texture
		const char* partnerName;  // its partner, not exported: the history below full resolution, and AO's history at it too
		const char* scratchName;  // the scratch at full resolution, a declared transient
		DXGI_FORMAT format;
		std::string_view id;
	};

	constexpr std::array<OutputInfo, kOutputs> kOutputInfo{ {
		// 8-bit history stalls the temporal AO blend.
		{ "SSGI::AO", "SSGI::AOPartner", "SSGI::AOScratch", DXGI_FORMAT_R16_UNORM, ORGScreenSpaceGI::kAoId },
		{ "SSGI::IlY", "SSGI::IlYPartner", "SSGI::IlYScratch", DXGI_FORMAT_R16G16B16A16_FLOAT, ORGScreenSpaceGI::kYId },
		{ "SSGI::IlCoCg", "SSGI::IlCoCgPartner", "SSGI::IlCoCgScratch", DXGI_FORMAT_R16G16_FLOAT, ORGScreenSpaceGI::kCoCgId },
		{ "SSGI::GiSpecular", "SSGI::GiSpecularPartner", "SSGI::GiSpecularScratch", DXGI_FORMAT_R16G16B16A16_FLOAT, ORGScreenSpaceGI::kSpecularId },
	} };

	/**
	* @brief Declared at setup and kept. The textures the next frame reads are declared on the display size and the settings
	* that make them exist; each is one texel while that is off (the existence rule), so no slot ever goes away.
	* Each composite input has one published slot. At full resolution it is also the history, except AO: its history is linear
	* and its output is resolved, so the AO partner is the history at every resolution and GI writes the resolved output. The
	* chain reprojects into a scratch at full resolution, which the disocclusion pass writes and GI reads in the same run, so it
	* is a declared transient: the frame placement may share its bytes. Below full resolution the partner is the history and the
	* upsample writes the output. The other partners exist only below full resolution and each scratch only at it, so a mode
	* change is a new version of each. The history (the accumulation, the previous geometry and the partners) holds the chain's
	* internal-size content, so it is InternalSize; the outputs and the scratch are render size. The composite reads the
	* outputs by pixel, so their size needs nothing from it.
	*/
	struct Fixed
	{
		Frame::DeclaredTexture2D accum, prevGeo;
		std::array<Frame::DeclaredTexture2D, kOutputs> outputs, partners, scratch;
		std::shared_ptr<org::LatchBlock> latch;  // SSGICB, written by the commit each run
		std::shared_ptr<RenderGraph::RunGate> gate;  // one entry per step, then the history clears
		org::OwnedDescriptorBinding pointSampler, linearSampler;

		std::vector<const Frame::DeclaredTexture2D*> All() const
		{
			std::vector<const Frame::DeclaredTexture2D*> all{ &accum, &prevGeo };
			for (std::uint32_t i = 0; i < kOutputs; ++i) {
				all.push_back(&outputs[i]);
				all.push_back(&partners[i]);
				all.push_back(&scratch[i]);
			}
			return all;
		}
	};

	/** @brief What the client is made for. While SSGI is off (or before its inputs are found) only the history clears. */
	struct Shape
	{
		Config config;  // default (off) while off
		Vars::Extent2D size{};    // the display size: the working depth's
		Vars::Extent2D render{};  // the render size: the rest of the chain's
		std::shared_ptr<const ChainPrograms> programs;  // null while off
		EngineInputs inputs;

		bool operator==(const Shape&) const = default;
	};

	using Texture = std::shared_ptr<GraphResources::Texture2D>;

	/** @brief One registration's textures: transients made at its size, and the roles of the declared ones. Null where its permutation has none. */
	struct GiState
	{
		Shape shape;
		std::shared_ptr<const Fixed> fixed;

		// Aliasable, made for this registration.
		Texture workingDepth, normal, radiance, radianceTemp, accumScratch, yBlurInput, coCgBlurInput;
		// The mips the working depth (display size) and the normal and radiance chains (internal size) hold, and one-texel
		// targets for the prefilter writes past them, made only when that is under kMips.
		std::uint32_t depthMips = kMips, internalMips = kMips;
		Texture workingDepthPad, normalPad, radiancePad;
		// Read by the next frame's disocclusion pass.
		const GraphResources::Texture2D *accum = nullptr, *prevGeo = nullptr, *ao = nullptr, *y = nullptr, *coCg = nullptr, *spec = nullptr;
		// Written by the disocclusion pass and, below full resolution, by the upsample.
		const GraphResources::Texture2D *aoScratch = nullptr, *yScratch = nullptr, *coCgScratch = nullptr, *specScratch = nullptr;
		// The resolved AO GI writes at full resolution. Below it the upsample resolves AO into its output.
		const GraphResources::Texture2D* aoResolved = nullptr;

		std::vector<const Texture*> Transients() const
		{
			return { &workingDepth, &normal, &radiance, &radianceTemp, &accumScratch, &yBlurInput, &coCgBlurInput, &workingDepthPad, &normalPad, &radiancePad };
		}
	};

	/** @brief Handle 0 for an input the permutation does not touch. */
	Bind Srv(const FrameAnchors::Texture& a_texture) { return a_texture ? Bind::Srv(a_texture) : Bind::Unused(); }

	/** @brief Uses the slot when versioned, so a new size is a new version. Handle 0 for a texture the permutation lacks. */
	Bind Srv(const GraphResources::Texture2D* a_texture) { return a_texture ? Bind::Srv(*a_texture) : Bind::Unused(); }
	Bind Uav(const GraphResources::Texture2D* a_texture) { return a_texture ? Bind::Uav(*a_texture) : Bind::Unused(); }

	/** @brief The kMips prefilter outputs. Mips past a_mips write a_pad, whose writes are discarded out of bounds. */
	std::vector<Bind> UavMips(const GraphResources::Texture2D* a_texture, const GraphResources::Texture2D* a_pad, std::uint32_t a_mips)
	{
		std::vector<Bind> mips;
		for (std::uint32_t mip = 0; mip < kMips; ++mip) {
			if (!a_texture)
				mips.push_back(Bind::Unused());
			else
				mips.push_back(mip < a_mips ? Bind::Uav(*a_texture, mip) : Bind::Uav(*a_pad));
		}
		return mips;
	}

	/** @brief In the shader's list order after the fixed entries. */
	std::vector<Bind> StepBinds(const GiState& a_state, Step a_step)
	{
		const auto& s = a_state;
		const auto& in = s.shape.inputs;
		// With the blur, GI writes scratch that the blur reads, and the blur writes the history.
		const bool blur = s.shape.config.blur;
		const auto* yBlurInput = s.yBlurInput.get();
		const auto* coCgBlurInput = s.coCgBlurInput.get();
		std::vector<Bind> binds;
		const auto add = [&](std::vector<Bind> a_more) { binds.insert(binds.end(), a_more.begin(), a_more.end()); };
		switch (a_step) {
		case kPrefilterDepths:
			add({ Srv(in.depth) });
			add(UavMips(s.workingDepth.get(), s.workingDepthPad.get(), s.depthMips));
			break;
		case kRadianceDisocc:
			// The scene depth masks the sky out of the radiance.
			add({ Srv(in.main), Srv(s.workingDepth.get()), Srv(in.normalRoughness), Srv(s.prevGeo), Srv(in.motionVectors),
				Srv(s.accum), Srv(s.ao), Srv(s.y), Srv(s.coCg), Srv(s.spec), Srv(in.depth),
				Uav(s.radianceTemp.get()), Uav(s.accumScratch.get()), Uav(s.aoScratch), Uav(s.yScratch),
				Uav(s.coCgScratch), Uav(s.specScratch) });
			break;
		case kPrefilterRadiance:
			add({ Srv(s.radianceTemp.get()) });
			add(UavMips(s.radiance.get(), s.radiancePad.get(), s.internalMips));
			break;
		case kPrefilterNormal:
			add({ Srv(in.normalRoughness) });
			add(UavMips(s.normal.get(), s.normalPad.get(), s.internalMips));
			break;
		case kGi:
			add({ Srv(s.workingDepth.get()), Srv(in.normalRoughness), Srv(s.radiance.get()), Srv(in.noise), Srv(s.accumScratch.get()),
				Srv(s.yScratch), Srv(s.coCgScratch), Srv(s.specScratch), Srv(s.normal.get()), Srv(s.aoScratch),
				Uav(s.ao), Uav(blur ? yBlurInput : s.y), Uav(blur ? coCgBlurInput : s.coCg), Uav(s.spec),
				Uav(s.prevGeo), Uav(s.aoResolved) });
			break;
		case kBlur:
			add({ Srv(s.workingDepth.get()), Srv(in.normalRoughness), Srv(s.accumScratch.get()), Srv(yBlurInput),
				Srv(coCgBlurInput), Uav(s.accum), Uav(s.y), Uav(s.coCg) });
			break;
		case kUpsample:
			add({ Srv(s.workingDepth.get()), Srv(s.ao), Srv(s.y), Srv(s.coCg), Srv(s.spec),
				Uav(s.aoScratch), Uav(s.yScratch), Uav(s.coCgScratch), Uav(s.specScratch) });
			break;
		default:
			break;
		}
		return binds;
	}

	/** @brief An aliasable transient of a_size. Made at each registration. */
	Texture MakeTransient(DXGI_FORMAT a_format, UINT a_mips, const char* a_name, const Vars::Extent2D& a_size)
	{
		return std::make_shared<GraphResources::Texture2D>(TextureDesc(a_format, a_mips, a_size), a_name, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	}

	/** @brief Registered with each build of the anchor's graph: the declared textures, then this registration's transients. */
	std::function<void(org::RenderGraph&)> Registrar(std::shared_ptr<const GiState> a_state)
	{
		return [a_state](org::RenderGraph& a_graph) {
			for (const auto* texture : a_state->fixed->All())
				(*texture)->Register(a_graph);
			for (const auto* texture : a_state->Transients())
				if (*texture)
					(*texture)->Register(a_graph);
		};
	}

}

struct ORGScreenSpaceGI::Impl
{
	std::shared_ptr<const Fixed> fixed;
	// Declared at setup and kept. New define settings are programs built off the render thread, a new shape a new client.
	Frame::DeclaredProgram<ChainPrograms> programs;
	Frame::DeclaredClient client;
	// The noise texture, imported at setup. SetupResources loads it once, before Setup.
	FrameAnchors::Texture noise;
	// Deferred's forward colour target, once a world frame's StartDeferred captured it. The key reads it.
	Frame::Observed<std::uint32_t> forwardMain{ "ScreenSpaceGI.ForwardMain" };
	// The snapshot's map menu is open over a flat world map. SSGI is off while it is.
	Frame::Observed<bool> flatWorldMap{ "ScreenSpaceGI.FlatWorldMap" };
	// Set by the first Prepass.
	bool frameReady = false;

	/** @brief The client's key for a revision's values. */
	std::optional<Shape> KeyFor(const Frame::Inputs& a_in) const
	{
		Shape shape;
		const auto config = Config::For(a_in);
		// Off, or no inputs yet: no client (the anchors take none without passes), and the outputs read their zero birth.
		const auto* seenMain = forwardMain.Get(a_in);
		const auto* flatMap = flatWorldMap.Get(a_in);
		if (!config.enabled || !seenMain || (flatMap && *flatMap))
			return std::nullopt;
		auto inputs = InputsWith(noise, *seenMain);
		if (!inputs)
			return std::nullopt;
		shape.config = config;
		shape.size = SizeFor(a_in);
		shape.render = RenderSizeFor(a_in);
		shape.programs = programs.For(a_in);
		shape.inputs = std::move(inputs);
		return shape;
	}

	/** @brief The registration for a new shape, when a revision starts. */
	bool MakeClient(const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		auto state = std::make_shared<GiState>();
		state->shape = a_shape;
		state->fixed = fixed;
		const auto& config = a_shape.config;
		const bool on = config.enabled;

		if (on) {
			// At full resolution the published outputs are the history; below it the upsample writes them. AO's history is
			// always its partner, and at full resolution GI writes the resolved AO into the output.
			const auto& history = config.FullRes() ? fixed->outputs : fixed->partners;
			const auto& scratch = config.FullRes() ? fixed->scratch : fixed->outputs;
			state->accum = fixed->accum.Get();
			state->prevGeo = fixed->prevGeo.Get();
			state->ao = fixed->partners[kAo].Get();
			if (config.FullRes())
				state->aoResolved = fixed->outputs[kAo].Get();
			state->y = history[kY].Get();
			state->coCg = history[kCoCg].Get();
			state->aoScratch = scratch[kAo].Get();
			state->yScratch = scratch[kY].Get();
			state->coCgScratch = scratch[kCoCg].Get();
			if (config.specular) {
				state->spec = history[kSpecular].Get();
				state->specScratch = scratch[kSpecular].Get();
			}
			// The working depth's mip 0 is the full-resolution depth (the depth prefilter runs at full resolution). Everything
			// else the chain makes is internal size.
			const auto& size = a_shape.size;
			const auto internal = InternalSize(a_shape.render, config.resolutionMode);
			// A minimized window can shrink the display below kMips levels.
			state->depthMips = Util::MipChainLength(size.width, size.height, kMips);
			state->internalMips = Util::MipChainLength(internal.width, internal.height, kMips);
			state->workingDepth = MakeTransient(DXGI_FORMAT_R16_FLOAT, state->depthMips, "SSGI::WorkingDepth", size);
			state->normal = MakeTransient(DXGI_FORMAT_R8G8_UNORM, state->internalMips, "SSGI::Normal", internal);
			if (config.gi)
				state->radiance = MakeTransient(DXGI_FORMAT_R11G11B10_FLOAT, state->internalMips, "SSGI::Radiance", internal);
			const Vars::Extent2D texel{ 1, 1 };
			if (state->depthMips < kMips)
				state->workingDepthPad = MakeTransient(DXGI_FORMAT_R16_FLOAT, 1, "SSGI::WorkingDepthPad", texel);
			if (state->internalMips < kMips) {
				state->normalPad = MakeTransient(DXGI_FORMAT_R8G8_UNORM, 1, "SSGI::NormalPad", texel);
				if (config.gi)
					state->radiancePad = MakeTransient(DXGI_FORMAT_R11G11B10_FLOAT, 1, "SSGI::RadiancePad", texel);
			}
			state->radianceTemp = MakeTransient(DXGI_FORMAT_R11G11B10_FLOAT, 1, "SSGI::RadianceTemp", internal);
			state->accumScratch = MakeTransient(DXGI_FORMAT_R8_UNORM, 1, "SSGI::AccumFramesScratch", internal);
			if (config.blur) {
				state->yBlurInput = MakeTransient(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "SSGI::IlYBlurInput", internal);
				state->coCgBlurInput = MakeTransient(DXGI_FORMAT_R16G16_FLOAT, 1, "SSGI::IlCoCgBlurInput", internal);
			}
			for (const auto* texture : state->Transients()) {
				if (*texture && !**texture) {
					logger::error("[ORG] Screen Space GI: {} could not be made", (*texture)->Name());
					return false;
				}
			}
		}

		AnchorPasses::Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, kOrderFirst, fixed->latch, fixed->gate);
		if (on) {
			for (std::uint32_t step = 0; step < kSteps; ++step) {
				if (!UsesStep(config, step))
					continue;
				const auto& program = a_shape.programs ? a_shape.programs->steps[step] : nullptr;
				if (!program) {
					logger::error("[ORG] Screen Space GI: {} has no program for its revision", kStepInfo[step].source);
					return false;
				}
				std::vector<Bind> binds{ Bind::Shared(), Bind::Latch(0), Bind::Handle(fixed->pointSampler.Index()), Bind::Handle(fixed->linearSampler.Index()) };
				for (auto& bind : StepBinds(*state, static_cast<Step>(step)))
					binds.push_back(std::move(bind));
				builder.Add(AnchorPasses::Dispatch{ .name = kStepInfo[step].name, .program = program, .bindings = std::move(binds), .gate = step });
			}
			// Without the blur, the next frame reads counts the disocclusion pass cannot write in place. The size is the revision's.
			if (!config.blur) {
				const auto internal = InternalSize(a_shape.render, config.resolutionMode);
				builder.Add(AnchorPasses::CopyOf("keep-accumulation", *state->accumScratch, *state->accum, internal.width, internal.height));
			}
		}
		a_client.id = kClientId;
		a_client.passes = builder.TakeOrFatal("Screen Space GI");
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.gates = { fixed->gate };
		a_client.registerResources = Registrar(state);
		a_client.commit = [this, state](const FrameAnchors::Point&) { Commit(*state); };
		a_client.active = [this] { return frameReady; };
		if (on) {
			const auto internal = InternalSize(a_shape.render, config.resolutionMode);
			logger::info("[ORG] Screen Space GI: a client for the next revision (display {}x{}, render {}x{}, internal textures {}x{}, resolution mode {}, GI {}, specular {}, temporal {}, blur {})",
				a_shape.size.width, a_shape.size.height, a_shape.render.width, a_shape.render.height, internal.width, internal.height, config.resolutionMode, config.gi, config.specular, config.temporal, config.blur);
		} else {
			logger::info("[ORG] Screen Space GI: a client for the next revision (off{}, no passes; the outputs hold their zero birth)", a_shape.inputs ? "" : ", no inputs yet");
		}
		return true;
	}

	/**
	* @brief Each run: this frame's constants and group counts. A history reset is a new version of the textures, born zero: the
	* configuration and size are their dependencies, and a loading screen or shader reload raises historyResets (Prepass).
	*/
	void Commit(const GiState& a_state)
	{
		const auto& adopted = Frame::Revision::Adopted();
		auto& feature = globals::features::screenSpaceGI;
		if (!a_state.shape.config.enabled)
			return;

		// TexDim is the engine targets' size (the display size this registration was made for), which the inputs and the
		// working depth have. FrameDim is the render size, which the Y output has: the shaders size the internal textures
		// from it (INTERNAL_TEX_DIM), so it must be exactly the size they were made at.
		const auto& shape = a_state.shape;
		const float2 texDim{ static_cast<float>(shape.size.width), static_cast<float>(shape.size.height) };
		const auto extent = adopted.Extent(fixed->outputs[kY]);
		const std::array<uint, 2> full{ extent[0], extent[1] };
		const auto constants = feature.BuildConstants(texDim, float2{ static_cast<float>(full[0]), static_cast<float>(full[1]) });
		fixed->latch->WriteValue(RenderGraph::RunGate::Current(), 0, constants);
		// The registration's resolution mode, which its programs were made for.
		const auto shift = static_cast<uint>(a_state.shape.config.resolutionMode);
		const std::array<uint, 2> internal{ full[0] >> shift, full[1] >> shift };
		const auto open = [&](Step a_step, const std::array<uint, 2>& a_size, uint a_tile) {
			if (UsesStep(a_state.shape.config, a_step))
				fixed->gate->OpenDispatch(a_step, Util::DivideRoundUp(a_size[0], a_tile), Util::DivideRoundUp(a_size[1], a_tile));
		};
		open(kPrefilterDepths, full, 16);
		open(kRadianceDisocc, internal, 8);
		open(kPrefilterRadiance, internal, 16);
		open(kPrefilterNormal, internal, 16);
		open(kGi, internal, 8);
		open(kBlur, internal, 8);
		open(kUpsample, full, 8);
	}
};

ORGScreenSpaceGI::ORGScreenSpaceGI() = default;
ORGScreenSpaceGI::~ORGScreenSpaceGI() = default;

bool ORGScreenSpaceGI::Setup(const D3D11_TEXTURE2D_DESC& a_main)
{
	// Once a session. The composite's inputs are published, so they are never torn down.
	auto* host = BeginSetup();
	if (!host)
		return IsActive();
	try {
		using Frame::DependsOn;
		const auto& s = globals::features::screenSpaceGI.settings;
		auto fixed = std::make_shared<Fixed>();
		fixed->pointSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::PointClamp);
		fixed->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		fixed->latch = RenderGraph::MakeLatch("cs.ssgi.latch", static_cast<std::uint32_t>(sizeof(ScreenSpaceGI::SSGICB)));
		fixed->gate = RenderGraph::RunGate::Create("cs.ssgi.gate", kSteps);

		// History, declared on the render size, the resolution mode and the settings that make each exist (one texel while it
		// does not). Every version is born zero on the lane. A new configuration or a reset (historyResets) is a new version, so
		// the history never carries over a change, and no pass clears it.
		const auto& feature = globals::features::screenSpaceGI;
		// A partner exists only below full resolution, where it is the history. AO's partner always exists.
		// a_internal: the texture holds the chain's internal-size content (InternalSize). Otherwise it is render size.
		const auto declare = [&](const char* a_name, DXGI_FORMAT a_format, bool a_exported, bool a_specular, bool a_partner, bool a_internal) {
			auto dependencies = DependsOn(Vars::RenderSize(), s.Enabled, s.EnableGI, s.EnableExperimentalSpecularGI, s.ResolutionMode,
				s.EnableTemporalDenoiser, s.EnableBlur, feature.historyResets);
			GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History,
				.d3d11 = a_exported ? GraphResources::Export::SRV : GraphResources::Export::None };
			options.birth = Frame::Birth::Zero();
			return Frame::DeclareTexture2D(
				a_name, std::move(dependencies),
				[a_format, a_specular, a_partner, a_internal](const Frame::Inputs& a_in) {
					const auto config = Config::For(a_in);
					const bool exists = config.enabled && (!a_specular || config.specular) && (!a_partner || !config.FullRes());
					if (!exists)
						return TextureDesc(a_format, 1, Vars::Extent2D{ 1, 1 });
					return TextureDesc(a_format, 1, a_internal ? InternalSize(RenderSizeFor(a_in), config.resolutionMode) : RenderSizeFor(a_in));
				},
				options,
				// A new configuration or reset count renews the history at the same size.
				[&feature](const Frame::Inputs& a_in) -> std::uint64_t {
					const auto config = Config::For(a_in);
					std::uint64_t key = a_in.Get(feature.historyResets);
					key = key * 31u + static_cast<std::uint64_t>(config.resolutionMode);
					key = key * 2u + config.enabled;
					key = key * 2u + config.gi;
					key = key * 2u + config.specular;
					key = key * 2u + config.temporal;
					key = key * 2u + config.blur;
					return key;
				});
		};
		// The full-resolution scratch: graph-only and Transient, so each version is born undefined and only the frame placement
		// places it (ORG_FRAME_PLACEMENT). Otherwise each version has memory of its own. One texel below full resolution.
		const auto declareScratch = [&](const char* a_name, DXGI_FORMAT a_format, bool a_specular) {
			return Frame::DeclareTexture2D(
				a_name, DependsOn(Vars::RenderSize(), s.Enabled, s.EnableGI, s.EnableExperimentalSpecularGI, s.ResolutionMode, s.EnableTemporalDenoiser),
				[a_format, a_specular](const Frame::Inputs& a_in) {
					const auto config = Config::For(a_in);
					const bool exists = config.enabled && config.FullRes() && (!a_specular || config.specular);
					return TextureDesc(a_format, 1, exists ? RenderSizeFor(a_in) : Vars::Extent2D{ 1, 1 });
				},
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
		};
		fixed->accum = declare("SSGI::AccumFrames", DXGI_FORMAT_R8_UNORM, false, false, false, true);
		fixed->prevGeo = declare("SSGI::PrevGeo", DXGI_FORMAT_R11G11B10_FLOAT, false, false, false, true);
		for (std::uint32_t i = 0; i < kOutputs; ++i) {
			const auto& info = kOutputInfo[i];
			// The composite's inputs are exported to D3D11, so they are never aliased while D3D11 reads them.
			fixed->outputs[i] = declare(info.name, info.format, true, i == kSpecular, false, false);
			fixed->partners[i] = declare(info.partnerName, info.format, false, i == kSpecular, i != kAo, true);
			fixed->scratch[i] = declareScratch(info.scratchName, info.format, i == kSpecular);
		}
		bool made = fixed->pointSampler && fixed->linearSampler && fixed->latch && fixed->gate;
		for (const auto* texture : fixed->All())
			made = made && *texture && **texture && (*texture)->Versioned();
		for (const auto& output : fixed->outputs)
			made = made && output && output->SRV();
		if (!made)
			Fatal("its samplers, gate or textures could not be made");

		auto next = std::make_unique<Impl>();
		next->fixed = fixed;
		// The noise texture is loaded once, before Setup, so its import is fixed for the session.
		next->noise = NoiseInput();
		if (!next->noise)
			Fatal("the noise texture is not loaded or could not be imported");
		// The define settings choose the programs. The first is built here, the others on the programs lane, before the
		// revision that needs them starts.
		next->programs = Frame::DeclareProgram("ScreenSpaceGI::Chain", DependsOn(s.ResolutionMode, s.EnableTemporalDenoiser, s.EnableGI, s.EnableExperimentalSpecularGI), [](const Frame::Inputs& a_in) { return ProgramConfig::Of(Config::For(a_in)); }, [device = org::host::Device(*host), defines = ResolveDefines()](const ProgramConfig& a_config) { return LoadPrograms(device, *defines, a_config); });
		if (!next->programs)
			Fatal("its programs could not be built");
		auto* self = next.get();
		next->client = Frame::DeclareClient<Shape>(kClientId,
			DependsOn(Vars::DisplaySize(), Vars::RenderSize(), s.Enabled, s.EnableGI, s.EnableExperimentalSpecularGI, s.ResolutionMode, s.EnableTemporalDenoiser, s.EnableBlur,
				next->forwardMain.Var(), next->flatWorldMap.Var()),
			[self](const Frame::Inputs& a_in) { return self->KeyFor(a_in); },
			[self](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) { return self->MakeClient(a_shape, a_client); });
		// The composite reads them by id, ordered after the chain. Published once: readers follow their versions.
		for (std::uint32_t i = 0; i < kOutputs; ++i)
			PublishedResources::Publish(kOutputInfo[i].id, *fixed->outputs[i]);
		impl = std::move(next);
		const auto config = Config::For(Frame::Inputs(nullptr));
		logger::info("[ORG] Screen Space GI runs on the render graph ({}x{}, {}, resolution mode {}, blur {}); its textures, programs and client "
					 "follow the frame revisions",
			a_main.Width, a_main.Height, config.enabled ? "on" : "off", config.resolutionMode, config.blur);
		return true;
	} catch (const std::exception& e) {
		Fatal(fmt::format("setup threw: {}", e.what()));
	}
}

void ORGScreenSpaceGI::Prepass()
{
	if (!IsActive())
		return;
	// A loading screen or shader reload asked for a history reset: the next revision makes new versions of the history, born zero.
	auto& feature = globals::features::screenSpaceGI;
	// A camera cut or a load in the snapshots since the last render resets the history too (native).
	bool reset = feature.queuedResetHistory.exchange(false) || Snapshot::HistoryBreak();
	// Opening a flat world map turns SSGI off, and its reset makes the outputs zero, as the D3D11 path clears them.
	const auto& snapshot = Snapshot::Current();
	const bool flatMap = snapshot && snapshot->menus.map && globals::state->flatWorldMapLoaded;
	if (impl->flatWorldMap.Observe(flatMap) && flatMap)
		reset = true;
	if (reset)
		feature.historyResets = feature.historyResets.Get() + 1u;
	// The engine's slots and the noise texture are stable for the session.
	// Deferred names its forward target in StartDeferred; kFRAMEBUFFER (0) means no world frame captured one yet.
	const auto main = globals::deferred ? static_cast<std::uint32_t>(globals::deferred->forwardRenderTargets[0]) : 0u;
	if (!InputsWith(impl->noise, main ? main : static_cast<std::uint32_t>(RE::RENDER_TARGET::kMAIN)))
		Fatal("an input has no slot or could not be imported");
	if (main)
		impl->forwardMain.Observe(main);
	impl->frameReady = true;
}

ORGScreenSpaceGI::Outputs ORGScreenSpaceGI::GetOutputs() const
{
	if (!IsActive())
		return {};
	const auto& outputs = impl->fixed->outputs;
	return { outputs[kAo]->SRV(), outputs[kY]->SRV(), outputs[kCoCg]->SRV(), outputs[kSpecular]->SRV() };
}

