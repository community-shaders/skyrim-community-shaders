#include "SunRaysPasses.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Effects11.h"
#include "Features/Effects11/SettingManager.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "SceneDepth.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <rhi_helpers.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.e11-rays";
	constexpr const char* kShaderDir = "Effects11/";
	constexpr std::int32_t kOrder = 100;

	using RenderGraph::AnchorPasses::Bind;
	using ShaderBindings::Handle;
	namespace RF = RenderGraph::Frame;
	namespace AP = RenderGraph::AnchorPasses;

	// BlurVolumetricRaysCS's TG_DIM - WINDOW * 2.
	constexpr std::uint32_t kBlurGroupPixels = 256 - 12 * 2;

	struct RaymarchBlock
	{
		SharedConstants::Handles shared;
		Handle sampler, depth, shadowHeights, cloudShadows;
	};
	static_assert(sizeof(RaymarchBlock) == 28);

	struct BlurBlock
	{
		Handle input, linearDepth, output;
	};
	static_assert(sizeof(BlurBlock) == 12);

	struct ApplyBlock
	{
		SharedConstants::Handles shared;
		Handle scattering, raymarchDepth, depth;
	};
	static_assert(sizeof(ApplyBlock) == 24);

	struct SunRaysBlock
	{
		SharedConstants::Handles shared;
		Handle sampler, rays;
		ShaderBindings::Latch data;
		Handle depth, cloudShadows;
	};
	static_assert(sizeof(SunRaysBlock) == 36);

	/** @brief Made at setup and kept. */
	struct Fixed
	{
		RenderGraph::Programs::Fixed<RasterProgram> raymarch, apply, sunMask, sunBlur, sunComposite;
		RenderGraph::Programs::Fixed<ComputeProgram> blurH, blurV;
		FrameAnchors::Texture main;  // kMAIN's slot, stable for the session
		org::OwnedDescriptorBinding linearSampler;
		// Volumetric scattering, the blur's other half and the raymarch depth, then the sun rays' ping-pong pair.
		RF::DeclaredTexture2D vlScattering, vlBlur, vlDepth, sunA, sunB;
	};

	/** @brief What the client is made for: the effects whose passes it has, and the scene depth they read. */
	struct Shape
	{
		bool volumetric = false, sun = false;
		std::string_view depth;  // its published id

		bool operator==(const Shape&) const = default;
	};

	/** @brief Colour added, the target's alpha kept. */
	rhi::BlendAttachment AdditiveBlend()
	{
		rhi::BlendAttachment blend{};
		blend.enable = true;
		blend.srcColor = rhi::BlendFactor::One;
		blend.dstColor = rhi::BlendFactor::One;
		blend.colorOp = rhi::BlendOp::Add;
		blend.srcAlpha = rhi::BlendFactor::Zero;
		blend.dstAlpha = rhi::BlendFactor::One;
		blend.alphaOp = rhi::BlendOp::Add;
		blend.writeMask = static_cast<rhi::ColorWriteEnable>(rhi::ColorWriteEnable::R | rhi::ColorWriteEnable::G | rhi::ColorWriteEnable::B);
		return blend;
	}

	/** @brief kMAIN's RTV format, fixed for the session. */
	rhi::Format MainFormat()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto format = rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN), Targets::View::Rtv)));
		return format != rhi::Format::Unknown ? format : rhi::Format::R16G16B16A16_Float;
	}

	/** @brief A reload builds them again with CS's common defines of then. */
	void QueuePrograms(Fixed& a_fixed)
	{
		using Defines = std::vector<std::pair<std::wstring, std::wstring>>;
		const auto draw = [](const char* a_source, Defines a_defines, std::vector<RasterProgram::Target> a_targets, std::uint32_t a_words) {
			return RenderGraph::Programs::Queue("Effects11",
				RasterProgram::Desc{ .pixelSource = std::string(kShaderDir) + a_source, .constantWords = a_words, .defines = std::move(a_defines), .targets = std::move(a_targets) });
		};
		const auto blur = [](Defines a_defines) {
			return RenderGraph::Programs::Queue("Effects11",
				ComputeProgram::Desc{ .source = std::string(kShaderDir) + "BlurVolumetricRaysCS.hlsl", .constantWords = ShaderBindings::Words<BlurBlock>(), .defines = std::move(a_defines) });
		};
		Defines raymarch, mask{ { L"MASK", L"" } };
		if (globals::features::cloudShadows.loaded) {
			raymarch.emplace_back(L"CLOUD_SHADOWS", L"");
			mask.emplace_back(L"CLOUD_SHADOWS", L"");
		}
		if (globals::features::terrainShadows.loaded)
			raymarch.emplace_back(L"TERRAIN_SHADOWS", L"");
		const RasterProgram::Target half{ .format = rhi::Format::R16_Float }, halfDepth{ .format = rhi::Format::R32_Float };
		const RasterProgram::Target additive{ .format = MainFormat(), .blend = AdditiveBlend() };
		constexpr const char* kSunShader = "SunRaysPS.hlsl";
		constexpr auto kSunWords = ShaderBindings::Words<SunRaysBlock>();
		a_fixed.raymarch = draw("RaymarchVolumetricRaysPS.hlsl", std::move(raymarch), { half, halfDepth }, ShaderBindings::Words<RaymarchBlock>());
		a_fixed.blurH = blur({ { L"HORIZONTAL", L"" } });
		a_fixed.blurV = blur({});
		a_fixed.apply = draw("ApplyVolumetricRaysPS.hlsl", {}, { additive }, ShaderBindings::Words<ApplyBlock>());
		a_fixed.sunMask = draw(kSunShader, std::move(mask), { half }, kSunWords);
		a_fixed.sunBlur = draw(kSunShader, { { L"BLUR", L"" } }, { half }, kSunWords);
		a_fixed.sunComposite = draw(kSunShader, { { L"COMPOSITE", L"" } }, { additive }, kSunWords);
	}

	/** @brief A run's values. An effect that draws nothing this frame leaves its passes out. */
	struct Frame
	{
		bool volumetric = false;
		std::optional<Effects11::SunRaysConstants> sun;
		std::uint32_t halfWidth = 0, halfHeight = 0;
	};

	Frame FrameNow()
	{
		auto& effects11 = globals::features::effects11;
		const auto size = Util::RenderSize();
		return { effects11.DrawsVolumetricRays(), effects11.SunRays(), (static_cast<std::uint32_t>(size.x) + 1) / 2, (static_cast<std::uint32_t>(size.y) + 1) / 2 };
	}

	/** @brief The effects whose textures and passes exist. */
	struct Switches
	{
		bool volumetric = false, sun = false;

		bool operator==(const Switches&) const = default;
	};

	/** @brief Both off while Effects11 is off, since nothing draws them then. */
	Switches ReadSwitches()
	{
		auto& settings = SettingManager::GetSingleton();
		if (!settings.GetValue<bool>("UseEffect", "GLOBAL"))
			return {};
		return { .volumetric = settings.GetValue<bool>("EnableVolumetricRays", "EFFECT"),
			.sun = settings.GetValue<bool>("EnableSunRays", "EFFECT") || settings.GetValue<bool>("EnableMoonRays", "EFFECT") };
	}

	using ObservedSwitches = RF::Observed<Switches>;

	Switches SwitchesIn(const ObservedSwitches& a_observed, const RF::Inputs& a_in)
	{
		const auto* switches = a_observed.Get(a_in);
		return switches ? *switches : Switches{};
	}

	/** @brief Nothing while both effects are off. */
	std::optional<Shape> ShapeFor(const Switches& a_switches, const RF::Inputs& a_in)
	{
		if (!a_switches.volumetric && !a_switches.sun)
			return std::nullopt;
		// The scene depth of the frame's shared data (SceneDepth::NotedId), from the values that make Terrain Blending blend it.
		return Shape{ .volumetric = a_switches.volumetric,
			.sun = a_switches.sun,
			.depth = TerrainBlendingPasses::BlendsDepthIn(a_in) ? TerrainBlendingPasses::kBlendedDepth16Id : SceneDepth::kDepthCopyId };
	}

	bool MakeClient(const std::shared_ptr<const Fixed>& a_fixed, const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		const auto sampler = Bind::Handle(a_fixed->linearSampler.Index());
		const auto depth = Bind::Published(a_shape.depth);
		// Both exist from setup on. Without a heightmap the shared constants turn terrain shadows off (EnableTerrainShadow).
		const auto shadowHeights = globals::features::terrainShadows.loaded ? Bind::Published(TerrainShadowsPasses::kShadowHeightId) : Bind::Unused();
		const auto clouds = globals::features::cloudShadows.loaded ? Bind::Published(CloudShadowsPasses::kOcclusionId) : Bind::Unused();

		AP::Builder builder(FrameAnchors::Anchor::PostComposite, kClientId, kOrder);
		const auto frame = builder.EachRun(&FrameNow);
		// The half-size draws write every texel, so they load nothing. The last draw of each effect adds to kMAIN.
		if (a_shape.volumetric) {
			const auto draw = [frame](AP::DrawRun<>& a_run) {
				if (frame->volumetric)
					a_run.Draw();
			};
			builder.Add(AP::Draw{ .name = "volumetric.raymarch",
				.program = a_fixed->raymarch.Get(),
				.bindings = { Bind::Shared(), sampler, depth, shadowHeights, clouds },
				.target = AP::TextureOf(*a_fixed->vlScattering),
				.extraTargets = { AP::TextureOf(*a_fixed->vlDepth) },
				.load = rhi::LoadOp::DontCare,
				.prepare = draw });
			builder.Add(AP::Dispatch{ .name = "volumetric.blur-h",
				.program = a_fixed->blurH.Get(),
				.bindings = { Bind::Srv(*a_fixed->vlScattering), Bind::Srv(*a_fixed->vlDepth), Bind::Uav(*a_fixed->vlBlur) },
				.prepare = [frame](AP::Run<>& a_run) {
					if (frame->volumetric)
						a_run.Dispatch({ Util::DivideRoundUp(frame->halfWidth, kBlurGroupPixels), frame->halfHeight });
				} });
			builder.Add(AP::Dispatch{ .name = "volumetric.blur-v",
				.program = a_fixed->blurV.Get(),
				.bindings = { Bind::Srv(*a_fixed->vlBlur), Bind::Srv(*a_fixed->vlDepth), Bind::Uav(*a_fixed->vlScattering) },
				.prepare = [frame](AP::Run<>& a_run) {
					if (frame->volumetric)
						a_run.Dispatch({ frame->halfWidth, Util::DivideRoundUp(frame->halfHeight, kBlurGroupPixels) });
				} });
			builder.Add(AP::Draw{ .name = "volumetric.apply",
				.program = a_fixed->apply.Get(),
				.bindings = { Bind::Shared(), Bind::Srv(*a_fixed->vlScattering), Bind::Srv(*a_fixed->vlDepth), depth },
				.target = a_fixed->main,
				.prepare = draw });
		}
		if (a_shape.sun) {
			struct Step
			{
				const char* name;
				std::shared_ptr<const RasterProgram> program;
				Bind rays;
				FrameAnchors::Texture target;
			};
			const auto a = AP::TextureOf(*a_fixed->sunA), b = AP::TextureOf(*a_fixed->sunB);
			const std::array<Step, Effects11::kSunRaysPasses> steps{ {
				{ "sun.mask", a_fixed->sunMask.Get(), Bind::Unused(), a },
				{ "sun.blur-1", a_fixed->sunBlur.Get(), Bind::Srv(a), b },
				{ "sun.blur-2", a_fixed->sunBlur.Get(), Bind::Srv(b), a },
				{ "sun.blur-3", a_fixed->sunBlur.Get(), Bind::Srv(a), b },
				{ "sun.composite", a_fixed->sunComposite.Get(), Bind::Srv(b), a_fixed->main },
			} };
			for (std::uint32_t i = 0; i < Effects11::kSunRaysPasses; ++i) {
				const bool mask = i == 0, composite = i == Effects11::kSunRaysPasses - 1;
				builder.Add(AP::Draw{ .name = steps[i].name,
					.program = steps[i].program,
					.bindings = { Bind::Shared(), sampler, steps[i].rays, Bind::Latch<Effects11::SunRaysData>(), mask ? depth : Bind::Unused(), mask ? clouds : Bind::Unused() },
					.target = steps[i].target,
					.load = composite ? rhi::LoadOp::Load : rhi::LoadOp::DontCare,
					.prepare = [frame, i](AP::DrawRun<Effects11::SunRaysData>& a_run) {
						if (frame->sun)
							a_run.Draw((*frame->sun)[i]);
					} });
			}
		}
		builder.Finish(a_client);
		logger::info("[ORG] Effects11 rays: client for the next revision (volumetric {}, sun {}, scene depth {})", a_shape.volumetric ? "on" : "off",
			a_shape.sun ? "on" : "off", a_shape.depth);
		return true;
	}
}

struct SunRaysPasses::Impl
{
	std::shared_ptr<ObservedSwitches> switches;
	RF::DeclaredClient client;
};

SunRaysPasses::SunRaysPasses() = default;
SunRaysPasses::~SunRaysPasses() = default;

void SunRaysPasses::Setup()
{
	if (!BeginSetup())
		return;
	const auto switches = std::make_shared<ObservedSwitches>("Effects11.Rays.Switches");
	switches->Observe(ReadSwitches());
	auto fixed = std::make_shared<Fixed>();
	fixed->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	if (!fixed->linearSampler)
		Fatal("the sampler could not be made");
	fixed->main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
	if (!fixed->main)
		Fatal("kMAIN has no slot");

	// Declared textures keep their own memory, so Persistent. They are half the render size. A new size, or an effect turned on or off, is a
	// new version of the same slot.
	{
		const GraphResources::Options own{ .lifetime = GraphResources::Lifetime::Persistent };
		constexpr UINT kTarget = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		constexpr UINT kStorage = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		// Each is one texel while its effect is off (the existence rule).
		const auto declare = [&](const char* a_name, bool Switches::* a_effect, DXGI_FORMAT a_format, UINT a_bind) {
			return RF::DeclareTexture2D(
				a_name, RF::RenderSized(CD3D11_TEXTURE2D_DESC(a_format, 1, 1, 1, 1, a_bind), 2), own,
				RF::ExistsWhen(RF::DependsOn(switches->Var()), [switches, a_effect](const RF::Inputs& a_in) { return SwitchesIn(*switches, a_in).*a_effect; }));
		};
		fixed->vlScattering = declare("Effects11::VLTexA", &Switches::volumetric, DXGI_FORMAT_R16_FLOAT, kTarget | kStorage);
		fixed->vlBlur = declare("Effects11::VLTexB", &Switches::volumetric, DXGI_FORMAT_R16_FLOAT, kStorage);
		fixed->vlDepth = declare("Effects11::VLDepthHalf", &Switches::volumetric, DXGI_FORMAT_R32_FLOAT, kTarget);
		fixed->sunA = declare("Effects11::SunRaysTexA", &Switches::sun, DXGI_FORMAT_R16_FLOAT, kTarget);
		fixed->sunB = declare("Effects11::SunRaysTexB", &Switches::sun, DXGI_FORMAT_R16_FLOAT, kTarget);
		for (const auto* texture : { &fixed->vlScattering, &fixed->vlBlur, &fixed->vlDepth, &fixed->sunA, &fixed->sunB }) {
			if (!*texture || !**texture)
				Fatal("the half-res textures could not be made");
		}
	}

	QueuePrograms(*fixed);

	auto made = std::make_unique<Impl>();
	made->client = RF::DeclareClient<Shape>(
		kClientId, RF::DependsOn(switches->Var(), globals::features::terrainBlending.settings.Enabled, DrawcallLimitFix::PipelineDependency()),
		[switches](const RF::Inputs& a_in) { return ShapeFor(SwitchesIn(*switches, a_in), a_in); },
		[shared = std::shared_ptr<const Fixed>(fixed)](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) { return MakeClient(shared, a_shape, a_client); });
	made->switches = switches;
	impl = std::move(made);
	logger::info("[ORG] Effects11 rays run on the render graph; their textures and client follow the frame revisions");
}

void SunRaysPasses::ObserveSwitches()
{
	if (IsActive())
		impl->switches->Observe(ReadSwitches());
}
