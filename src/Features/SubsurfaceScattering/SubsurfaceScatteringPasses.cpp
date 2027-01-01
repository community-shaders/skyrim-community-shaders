#include "SubsurfaceScatteringPasses.h"

#include "Deferred.h"
#include "RenderGraph/Fatal.h"

#include "Features/SubsurfaceScattering.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <Render/LatchBlock.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/VersionedTexture.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.subsurface";
	constexpr const char* kExtractionShader = "SubsurfaceScattering/DiffuseExtractionCS.hlsl";
	constexpr const char* kBlurShader = "SubsurfaceScattering/SeparableSSSCS.hlsl";

	using ShaderBindings::Handle;

	// In DIFFUSE_EXTRACTION_RESOURCES order.
	struct ExtractionBlock
	{
		SharedConstants::Handles shared;
		Handle output, color, mask, albedo;
		Handle perFrame;
		std::uint32_t skinRect;
	};
	static_assert(sizeof(ExtractionBlock) == 36, "matches the shader's push block (validate-shaders.py reports 36 bytes)");

	// In SEPARABLE_SSS_RESOURCES order.
	struct BlurBlock
	{
		SharedConstants::Handles shared;
		Handle output, color, depth, mask, albedo, normal, pointSampler;
		Handle perFrame;
		std::uint32_t skinRect;
	};
	static_assert(sizeof(BlurBlock) == 48, "matches the shader's push block (validate-shaders.py reports 48 bytes)");

	// Each skin rect's group counts are in a gate entry of its own, open only while the frame has that many.
	using LatchData = SubsurfaceScattering::BlurCB;
	static_assert(sizeof(LatchData) % 16 == 0);
	constexpr std::uint32_t kGateEntry = 0;  // the first rect's, open in every frame with skin in view
	constexpr std::uint32_t kSkinRects = static_cast<std::uint32_t>(SubsurfaceScattering::SkinRects::kMax);

	enum Mode : int
	{
		kSeparable = 0,
		kBurley = 1,
	};

	int ModeOf(int a_ssMode) { return a_ssMode == kBurley ? kBurley : kSeparable; }

	const char* ModeName(int a_mode) { return a_mode == kBurley ? "Burley" : "separable"; }

	using Program = RenderGraph::Programs::Fixed<ComputeProgram>;

	/** @brief One mode's programs. Burley has no second blur. */
	struct ModePrograms
	{
		Program extraction, blur, secondBlur;
	};

	template <class Block>
	Program QueueProgram(const char* a_source, const wchar_t* a_define = nullptr)
	{
		ComputeProgram::Desc desc{ .source = a_source, .constantWords = ShaderBindings::Words<Block>() };
		if (a_define)
			desc.defines.push_back({ a_define, L"" });
		return RenderGraph::Programs::Queue(SubsurfaceScatteringPasses::kName, std::move(desc));
	}

	/** @brief The engine targets as slots, stable for the session. */
	struct Targets
	{
		FrameAnchors::Texture main, mask, albedo, normal, depth;

		explicit operator bool() const { return main && mask && albedo && normal && depth; }
	};

	Targets ImportTargets()
	{
		using namespace FrameAnchors;
		return { EngineTexture(Colour(RE::RENDER_TARGETS::kMAIN)), EngineTexture(Colour(MASKS)), EngineTexture(Colour(ALBEDO)),
			EngineTexture(Colour(NORMALROUGHNESS)), EngineTexture(Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY)) };
	}

	/** @brief Made at setup and kept. */
	struct Fixed
	{
		RenderGraph::Frame::DeclaredTexture2D diffuseNoAlbedo, blurTemp;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		org::OwnedDescriptorBinding pointSampler;
		Targets targets;
		std::array<ModePrograms, 2> programs;  // by Mode
	};

	void MakeClient(const std::shared_ptr<const Fixed>& a_fixed, int a_mode, FrameAnchors::ClientDesc& a_client)
	{
		a_client.id = kClientId;
		a_client.sharedConstants = true;
		const auto& programs = a_fixed->programs[a_mode];
		// The passes write only the frame's skin rects, which hold every pixel a later pass reads (SubsurfaceScattering::FrameSkinRects).
		// The rects do not overlap and a blur reads only inside its own, so each pass runs them side by side.
		const auto diffuse = RenderGraph::AnchorPasses::TextureOf(*a_fixed->diffuseNoAlbedo);
		const auto temp = RenderGraph::AnchorPasses::TextureOf(*a_fixed->blurTemp);
		// After SSGI's passes, which are below 200, and before the composite. Every pass has a gate, so the anchor can run in a frame
		// phase.
		using namespace RenderGraph::AnchorPasses;
		const auto& targets = a_fixed->targets;
		Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, a_mode == kBurley ? 199 : 200, a_fixed->latch, a_fixed->gate);
		if (a_mode == kBurley) {
			// Burley's extraction writes only masked pixels. The others would show what the aliased memory held.
			builder.Add(ClearOf("clear", *a_fixed->diffuseNoAlbedo, {}, kGateEntry));
		}
		builder.Add(Dispatch{ .name = "extract",
			.program = programs.extraction.Get(),
			.bindings = { Bind::Shared(), Bind::Uav(diffuse), Bind::Srv(targets.main), Bind::Srv(targets.mask), Bind::Srv(targets.albedo), Bind::Constants(0), Bind::Step() },
			.gate = kGateEntry,
			.steps = kSkinRects });
		const auto blur = [&](const char* a_name, const Program& a_program, const FrameAnchors::Texture& a_color, const FrameAnchors::Texture& a_output) {
			builder.Add(Dispatch{ .name = a_name,
				.program = a_program.Get(),
				.bindings = { Bind::Shared(), Bind::Uav(a_output), Bind::Srv(a_color), Bind::Srv(targets.depth), Bind::Srv(targets.mask), Bind::Srv(targets.albedo),
					Bind::Srv(targets.normal), Bind::Handle(a_fixed->pointSampler.Index()), Bind::Constants(0), Bind::Step() },
				.gate = kGateEntry,
				.steps = kSkinRects });
		};
		if (a_mode == kBurley) {
			blur("burley", programs.blur, diffuse, targets.main);
		} else {
			blur("horizontal", programs.blur, diffuse, temp);
			blur("vertical", programs.secondBlur, temp, targets.main);
		}
		a_client.passes = builder.TakeOrFatal(SubsurfaceScatteringPasses::kName);
		a_client.registerResources = [a_fixed](org::RenderGraph& a_graph) {
			a_fixed->diffuseNoAlbedo->Register(a_graph);
			a_fixed->blurTemp->Register(a_graph);
		};
		a_client.commit = [a_fixed, a_mode](const FrameAnchors::Point&) {
			auto& feature = globals::features::subsurfaceScattering;
			const auto skin = feature.FrameSkinRects(a_mode);
			auto constants = feature.BuildBlurConstants(a_mode);
			for (std::uint32_t i = 0; i < skin.count; ++i) {
				const auto& rect = skin.rects[i];
				std::ranges::copy(std::array{ rect.left, rect.top, rect.right, rect.bottom }, constants.SkinRects[i]);
				a_fixed->gate->OpenDispatch(kGateEntry + i, (rect.Width() + 7) / 8, (rect.Height() + 7) / 8, 1);
			}
			a_fixed->latch->WriteValue(RenderGraph::RunGate::Current(), 0, constants);
		};
		logger::info("[ORG] Subsurface Scattering: a client for the next revision ({} blur{})", ModeName(a_mode),
			a_fixed->diffuseNoAlbedo->FramePlaceable() ? "" : ", working textures kept apart");
	}
}

struct SubsurfaceScatteringPasses::Impl
{
	RenderGraph::Frame::DeclaredClient client;
};

SubsurfaceScatteringPasses::SubsurfaceScatteringPasses() = default;
SubsurfaceScatteringPasses::~SubsurfaceScatteringPasses() = default;

void SubsurfaceScatteringPasses::Setup(const D3D11_TEXTURE2D_DESC& a_desc)
{
	if (!BeginSetup())
		return;
	try {
		using namespace RenderGraph::Frame;
		const auto& ssMode = globals::features::subsurfaceScattering.settings.SSMode;
		const auto modeIn = [&ssMode](const Inputs& a_in) { return ModeOf(a_in.Get(ssMode)); };
		auto fixed = std::make_shared<Fixed>();
		fixed->pointSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::PointClamp);
		// Both hold what the world drew, and the shaders read them by pixel or at UVs over the render size. Both are Transient, so they
		// may share memory with others.
		const GraphResources::Options transient{ .lifetime = GraphResources::Lifetime::Transient };
		fixed->diffuseNoAlbedo = DeclareTexture2D("SSS::DiffuseNoAlbedo", RenderSized(a_desc), transient);
		fixed->blurTemp = DeclareTexture2D("SSS::BlurHorizontalTemp", RenderSized(a_desc), transient,
			ExistsWhen(DependsOn(ssMode), [modeIn](const Inputs& a_in) { return modeIn(a_in) != kBurley; }));
		fixed->latch = RenderGraph::MakeLatch("cs.subsurface.latch", static_cast<std::uint32_t>(sizeof(LatchData)));
		fixed->gate = RenderGraph::RunGate::Create("cs.subsurface.dispatch", kSkinRects);
		// The engine's targets are declared before any feature's setup, so a missing slot is an error.
		const auto targets = ImportTargets();
		if (!targets)
			Fatal(fmt::format("an engine target has no slot (main {}, masks {}, albedo {}, normals {}, depth {})", static_cast<bool>(targets.main),
				static_cast<bool>(targets.mask), static_cast<bool>(targets.albedo), static_cast<bool>(targets.normal), static_cast<bool>(targets.depth)));
		fixed->targets = targets;
		fixed->programs[kSeparable] = { QueueProgram<ExtractionBlock>(kExtractionShader), QueueProgram<BlurBlock>(kBlurShader, L"HORIZONTAL"), QueueProgram<BlurBlock>(kBlurShader) };
		fixed->programs[kBurley] = { QueueProgram<ExtractionBlock>(kExtractionShader, L"BURLEY"), QueueProgram<BlurBlock>(kBlurShader, L"BURLEY"), {} };
		impl = std::make_unique<Impl>();
		// Registered at setup's build, so the first frame has it.
		impl->client = DeclareClient<int>(
			kClientId, DependsOn(ssMode), [modeIn](const Inputs& a_in) -> std::optional<int> { return modeIn(a_in); },
			[fixed](const int& a_mode, FrameAnchors::ClientDesc& a_client) {
				MakeClient(fixed, a_mode, a_client);
				return true;
			});
		logger::info("[ORG] Subsurface Scattering runs on the render graph ({}x{}, {} blur); its client and working textures follow the frame revisions",
			a_desc.Width, a_desc.Height, ModeName(ModeOf(Inputs(nullptr).Get(ssMode))));
	} catch (const std::exception& e) {
		Fatal(fmt::format("setup threw: {}", e.what()));
	}
}
