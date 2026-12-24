// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGLocalContactShadows.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/ORGLightCulling.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenSpaceShadows/PrepassDepth.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainBlending/ORGTerrainBlending.h"
#include "Globals.h"
#include "Utils/Game.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.screen-space-shadows.local-contact";
	constexpr const char* kTraceShader = "ScreenSpaceShadows/LocalContactCS.hlsl";
	constexpr const char* kPyramidBaseShader = "Common/HiZ/GrassHiZCS.hlsl";
	constexpr const char* kPyramidMipsShader = "Common/HiZ/SPD.hlsl";
	// After the sun's raymarch, and so after the light culling and Terrain Blending's depth.
	constexpr std::int32_t kOrder = 110;

	// GrassHiZCS.hlsl's HIZ_DOWNSAMPLE_FACTOR, and what SPD.hlsl makes from the base: a group of it covers 64x64 texels down to one.
	constexpr std::uint32_t kPyramidFactor = 4;
	constexpr std::uint32_t kPyramidOutputs = 6;
	constexpr std::uint32_t kPyramidTile = 1u << kPyramidOutputs;

	enum Entry : std::uint32_t
	{
		kPyramidBase,
		kPyramidMips,
		kTrace,
		kFill,
		kBlur,
		kEntries,
	};

	// GrassHiZCS.hlsl's block.
	struct PyramidBaseBlock
	{
		ShaderBindings::Handle depth, base;
		ShaderBindings::Latch constants;
	};
	struct PyramidMipsBlock
	{
		ShaderBindings::Handle base, mips[kPyramidOutputs];
		ShaderBindings::Latch constants;
	};
	// LOCAL_CONTACT_RESOURCES, for its three entry points.
	struct TraceBlock
	{
		ShaderBindings::Handle shared[4];
		ShaderBindings::Latch constants, fixtures;
		ShaderBindings::Handle sceneDepth, input, nearestDepth, output, lights, lightList, lightGrid;
	};

	struct LatchData
	{
		ScreenSpaceShadows::LocalContactCB constants{};
		std::uint32_t pyramidBase[4]{};  // HiZParameters: the depth's size, then the base's
		std::uint32_t pyramidMips[4]{};  // SpdParameters
	};
	constexpr std::uint32_t kFixturesOffset = static_cast<std::uint32_t>(sizeof(LatchData));
	constexpr std::uint32_t kLatchBytes = kFixturesOffset + static_cast<std::uint32_t>(sizeof(float4)) * LightLimitFix::MAX_LIGHTS;

	using RenderGraph::Frame::Inputs;
	using Extent = RenderGraph::Frame::DeclaredTransient2D::Extent;

	/** @brief The pyramid base's size: whole tiles, so every level has the texels a group writes. The padding holds far depth. */
	std::array<std::uint32_t, 2> PyramidSize(std::uint32_t a_width, std::uint32_t a_height)
	{
		const auto padded = [](std::uint32_t a_size) {
			const std::uint32_t texels = (std::max(a_size, 1u) + kPyramidFactor - 1) / kPyramidFactor;
			return (texels + kPyramidTile - 1) / kPyramidTile * kPyramidTile;
		};
		return { padded(a_width), padded(a_height) };
	}

	D3D11_TEXTURE2D_DESC StorageDesc(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, std::uint32_t a_mips = 1)
	{
		return { .Width = a_width,
			.Height = a_height,
			.MipLevels = a_mips,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	}

	/** @brief Occlusion and view depth at half the render size. */
	RenderGraph::Frame::SizedDesc2D HalfSize()
	{
		using namespace RenderGraph::Frame;
		return { DependsOn(Vars::RenderSize()), [](const Inputs& a_in) {
					const auto render = a_in.Get(Vars::RenderSize());
					return StorageDesc(std::max((render.width + 1) / 2, 1u), std::max((render.height + 1) / 2, 1u), DXGI_FORMAT_R16G16_FLOAT);
				} };
	}

	bool Traced(const Inputs& a_in)
	{
		return globals::features::lightLimitFix.loaded && a_in.Get(globals::features::screenSpaceShadows.localContact.LocalContactEnable);
	}

	/** @brief What the client is made for. */
	struct Shape
	{
		ScreenSpaceShadowsDetail::DepthSource depth;
		Extent half{}, pyramid{};

		bool operator==(const Shape&) const = default;
	};

	/** @brief Made at setup and kept. */
	struct Fixed
	{
		RenderGraph::Programs::Fixed<ComputeProgram> pyramidBase, pyramidMips, trace, fill, blur;
		RenderGraph::Frame::DeclaredTexture2D blurred;
		RenderGraph::Frame::DeclaredTransient2D filled, nearestDepth;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
	};

	void Commit(const Fixed& a_fixed)
	{
		const auto size = Util::RenderSize();
		const auto width = static_cast<std::uint32_t>(size.x), height = static_cast<std::uint32_t>(size.y);
		const std::uint32_t halfWidth = (width + 1) / 2, halfHeight = (height + 1) / 2;
		const auto pyramid = PyramidSize(width, height);
		const std::uint32_t tilesX = pyramid[0] / kPyramidTile, tilesY = pyramid[1] / kPyramidTile;

		LatchData data;
		data.constants.FullSize[0] = size.x;
		data.constants.FullSize[1] = size.y;
		data.constants.OutputSize[0] = static_cast<float>(halfWidth);
		data.constants.OutputSize[1] = static_cast<float>(halfHeight);
		data.constants.Strength = globals::features::screenSpaceShadows.localContact.LocalContactStrength.Adopted();
		data.constants.NearestDepthMips = kPyramidOutputs + 1;
		data.pyramidBase[0] = width;
		data.pyramidBase[1] = height;
		data.pyramidBase[2] = pyramid[0];
		data.pyramidBase[3] = pyramid[1];
		data.pyramidMips[0] = pyramid[0];
		data.pyramidMips[1] = pyramid[1];
		data.pyramidMips[2] = kPyramidOutputs;
		data.pyramidMips[3] = tilesX * tilesY;
		const auto run = RenderGraph::RunGate::Current();
		a_fixed.latch->WriteValue(run, 0, data);
		if (const auto& fixtures = globals::features::lightLimitFix.lightFixtures; !fixtures.empty())
			a_fixed.latch->Write(run, kFixturesOffset, std::as_bytes(std::span(fixtures).first(std::min<std::size_t>(fixtures.size(), LightLimitFix::MAX_LIGHTS))));

		const auto& gate = *a_fixed.gate;
		const std::uint32_t groupsX = (halfWidth + 7) / 8, groupsY = (halfHeight + 7) / 8;
		gate.OpenDispatch(kPyramidBase, pyramid[0] / 8, pyramid[1] / 8);
		gate.OpenDispatch(kPyramidMips, tilesX, tilesY);
		gate.OpenDispatch(kTrace, (groupsX + 1) / 2, (groupsY + 1) / 2);
		gate.OpenDispatch(kFill, groupsX, groupsY);
		gate.OpenDispatch(kBlur, groupsX, groupsY);
	}

	/** @brief The registration for a new shape, when a revision starts. */
	bool MakeClient(const std::shared_ptr<const Fixed>& a_fixed, const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		const std::shared_ptr<GraphResources::Texture2D> filled = a_fixed->filled.Make(a_shape.half);
		const std::shared_ptr<GraphResources::Texture2D> nearestDepth = a_fixed->nearestDepth.Make(a_shape.pyramid);
		const auto pyramid = TextureOf(*nearestDepth);
		const auto depth = a_shape.depth.resource ? Bind::Srv(a_shape.depth.resource) : Bind::Published(a_shape.depth.published);

		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, kOrder, a_fixed->latch, a_fixed->gate);
		builder.Add(Dispatch{ .name = "pyramid-base",
			.program = a_fixed->pyramidBase.Get(),
			.bindings = { depth, Bind::Uav(pyramid, 0), Bind::Latch(static_cast<std::uint32_t>(offsetof(LatchData, pyramidBase))) },
			.gate = kPyramidBase });
		std::vector<Bind> mips{ Bind::Srv(pyramid, 0) };
		for (std::uint32_t mip = 1; mip <= kPyramidOutputs; ++mip)
			mips.push_back(Bind::Uav(pyramid, mip));
		mips.push_back(Bind::Latch(static_cast<std::uint32_t>(offsetof(LatchData, pyramidMips))));
		builder.Add(Dispatch{ .name = "pyramid-mips", .program = a_fixed->pyramidMips.Get(), .bindings = std::move(mips), .gate = kPyramidMips });

		const auto traced = [&](const char* a_name, const auto& a_program, const Bind& a_input, const Bind& a_output, std::uint32_t a_entry) {
			builder.Add(Dispatch{ .name = a_name,
				.program = a_program.Get(),
				.bindings = { Bind::Shared(), Bind::Latch(0), Bind::Latch(kFixturesOffset), depth, a_input, Bind::Srv(pyramid), a_output,
					Bind::Published(ORGLightCulling::kLightsId), Bind::Published(ORGLightCulling::kLightIndexListId), Bind::Published(ORGLightCulling::kLightGridId) },
				.gate = a_entry });
		};
		// The sparse trace covers every other texel per axis, packed in the corner of the result until the blur overwrites it.
		traced("trace", a_fixed->trace, Bind::Unused(), Bind::Uav(*a_fixed->blurred), kTrace);
		traced("fill", a_fixed->fill, Bind::Srv(*a_fixed->blurred), Bind::Uav(*filled), kFill);
		builder.Add(Dispatch{ .name = "blur",
			.program = a_fixed->blur.Get(),
			.bindings = { Bind::Shared(), Bind::Latch(0), Bind::Latch(kFixturesOffset), Bind::Unused(), Bind::Srv(*filled), Bind::Unused(), Bind::Uav(*a_fixed->blurred),
				Bind::Unused(), Bind::Unused(), Bind::Unused() },
			.gate = kBlur });

		a_client.id = kClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(ORGLocalContactShadows::kName);
		a_client.gates = { a_fixed->gate };
		a_client.registerResources = [a_fixed, filled, nearestDepth](org::RenderGraph& a_graph) {
			a_fixed->blurred->Register(a_graph);
			RenderGraph::Frame::RegisterTransients(a_graph, { filled.get(), nearestDepth.get() });
		};
		a_client.commit = [a_fixed](const FrameAnchors::Point&) { Commit(*a_fixed); };
		logger::info("[ORG] Local contact shadows: a client for the next revision ({}x{}, depth from {})", a_shape.half[0], a_shape.half[1],
			ScreenSpaceShadowsDetail::DepthLabel(a_shape.depth));
		return true;
	}
}

struct ORGLocalContactShadows::Impl
{
	std::shared_ptr<const Fixed> fixed;
	RenderGraph::Frame::DeclaredClient client;
};

ORGLocalContactShadows::ORGLocalContactShadows() = default;
ORGLocalContactShadows::~ORGLocalContactShadows() = default;

void ORGLocalContactShadows::Setup()
{
	if (!BeginSetup())
		return;
	using namespace RenderGraph::Frame;
	const auto& enable = globals::features::screenSpaceShadows.localContact.LocalContactEnable;
	auto fixed = std::make_shared<Fixed>();

	const auto queue = [](const char* a_source, const wchar_t* a_entry, std::uint32_t a_words, const wchar_t* a_define) {
		ComputeProgram::Desc desc{ .source = a_source, .entry = a_entry, .constantWords = a_words };
		if (a_define)
			desc.defines.emplace_back(a_define, L"");
		return RenderGraph::Programs::Queue("ScreenSpaceShadows", std::move(desc));
	};
	fixed->pyramidBase = queue(kPyramidBaseShader, L"main", ShaderBindings::Words<PyramidBaseBlock>(), L"NEAREST_DEPTH");
	fixed->pyramidMips = queue(kPyramidMipsShader, L"main", ShaderBindings::Words<PyramidMipsBlock>(), L"NEAREST_DEPTH");
	// As the D3D11 build, the depth texture's HLSL type follows Terrain Blending.
	const wchar_t* terrain = globals::features::terrainBlending.loaded ? L"TERRAIN_BLENDING" : nullptr;
	fixed->trace = queue(kTraceShader, L"main", ShaderBindings::Words<TraceBlock>(), terrain);
	fixed->fill = queue(kTraceShader, L"Fill", ShaderBindings::Words<TraceBlock>(), terrain);
	fixed->blur = queue(kTraceShader, L"Blur", ShaderBindings::Words<TraceBlock>(), terrain);

	// Written whole every frame, but published, and only a texture that never shares memory can be.
	fixed->blurred = DeclareTexture2D(std::string(kTextureId), HalfSize(),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = GraphResources::Export::None }, ExistsWhen(DependsOn(enable), &Traced));
	const GraphResources::Options transient{ .lifetime = GraphResources::Lifetime::Transient };
	fixed->filled = DeclareTransient2D("ScreenSpaceShadows::LocalContact Filled", HalfSize(), transient);
	fixed->nearestDepth = DeclareTransient2D("ScreenSpaceShadows::NearestDepth", SizedDesc2D{ DependsOn(Vars::RenderSize()), [](const Inputs& a_in) {
																								 const auto render = a_in.Get(Vars::RenderSize());
																								 const auto size = PyramidSize(render.width, render.height);
																								 return StorageDesc(size[0], size[1], DXGI_FORMAT_R32_FLOAT, kPyramidOutputs + 1);
																							 } },
		transient);
	fixed->latch = RenderGraph::MakeLatch("cs.screen-space-shadows.local-contact.latch", kLatchBytes);
	fixed->gate = RenderGraph::RunGate::Create("cs.screen-space-shadows.local-contact.dispatches", kEntries);
	PublishedResources::Publish(*fixed->blurred);

	auto made = std::make_unique<Impl>();
	made->fixed = fixed;
	made->client = DeclareClient<Shape>(
		kClientId, DependsOn(enable, Vars::RenderSize(), globals::features::terrainBlending.settings.Enabled, ORGTerrainBlending::PagesVar()),
		[fixed](const Inputs& a_in) -> std::optional<Shape> {
			if (!Traced(a_in))
				return std::nullopt;
			Shape shape{ .depth = ScreenSpaceShadowsDetail::DepthFor(a_in), .half = fixed->filled.ExtentAt(a_in), .pyramid = fixed->nearestDepth.ExtentAt(a_in) };
			if (!shape.depth)
				Fatal("the z-prepass copy has no slot");
			return shape;
		},
		[shared = std::shared_ptr<const Fixed>(fixed)](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) { return MakeClient(shared, a_shape, a_client); });
	impl = std::move(made);
}
