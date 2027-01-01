#include "ViewAtmosphereVolume.h"

#include "Deferred.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/DynamicCubemapsPasses.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/IBL/IBLPasses.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LightCulling.h"
#include "Features/LightLimitFix/LocalShadowsPasses.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Features/ViewAtmosphere/ViewAtmosphereReflection.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "SceneDepth.h"
#include "State.h"
#include "Utils/Game.h"

// The handle tables' names, in the shaders' order.
#include "../../../features/Atmosphere and Fog/Shaders/ViewAtmosphere/MediumTableList.hlsli"

#include <Render/ConstantViews.h>
#include <Render/LatchBlock.h>
#include <Resources/GloballyIndexedResource.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <optional>

namespace
{
	using Bind = RenderGraph::AnchorPasses::Bind;
	constexpr std::string_view kName = "Atmosphere and Fog";
	constexpr const char* kInjectShader = "ViewAtmosphere/LightScattering.cs.hlsl";
	constexpr const char* kIntegrateShader = "ViewAtmosphere/Integrate.cs.hlsl";
	constexpr const char* kPyramidBaseShader = "Common/HiZ/FarthestDepth4x4CS.hlsl";
	constexpr const char* kPyramidMipsShader = "Common/HiZ/SPD.hlsl";
	// LightScattering.cs.hlsl: the shared handles, the table, two latches, the grid, the parameters and the shadow light.
	constexpr std::uint32_t kInjectWords = SharedConstants::kWords + 2 + 2 + 2 + 1 + 1 + 1;
	// Integrate.cs.hlsl: the shared handles, the table, the grid and the parameters.
	constexpr std::uint32_t kIntegrateWords = SharedConstants::kWords + 2 + 1 + 1;
	constexpr std::uint32_t kGrids = 3;

	// FarthestDepth4x4CS.hlsl's HIZ_DOWNSAMPLE_FACTOR, and SPD.hlsl's outputs: a group covers 64x64 texels down to one.
	constexpr std::uint32_t kPyramidFactor = 4;
	constexpr std::uint32_t kPyramidOutputs = 6;
	constexpr std::uint32_t kPyramidTile = 1u << kPyramidOutputs;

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

	/** @brief The base's size: whole tiles, so every level has the texels a group writes. The padding holds far depth. */
	std::array<std::uint32_t, 2> PyramidSize(std::uint32_t a_width, std::uint32_t a_height)
	{
		const auto padded = [](std::uint32_t a_size) {
			const std::uint32_t texels = (std::max(a_size, 1u) + kPyramidFactor - 1) / kPyramidFactor;
			return (texels + kPyramidTile - 1) / kPyramidTile * kPyramidTile;
		};
		return { padded(a_width), padded(a_height) };
	}

	namespace InjectSlot
	{
		enum Value : std::uint32_t
		{
#define VIEW_ATMOSPHERE_SLOT(N) N,
			VIEW_ATMOSPHERE_INJECT_TABLE(VIEW_ATMOSPHERE_SLOT)
#undef VIEW_ATMOSPHERE_SLOT
			Count
		};
	}

	namespace IntegrateSlot
	{
		enum Value : std::uint32_t
		{
#define VIEW_ATMOSPHERE_SLOT(N) N,
			VIEW_ATMOSPHERE_INTEGRATE_TABLE(VIEW_ATMOSPHERE_SLOT)
#undef VIEW_ATMOSPHERE_SLOT
			Count
		};
	}

	/** @brief LightScattering.cs.hlsl's ViewAtmosphereDepthPyramid. The size is the drawn part of the base. */
	struct FarthestDepthSize
	{
		std::uint32_t mips = 0;  // 0 lights every cell each frame
		std::uint32_t padding = 0;
		float size[2]{};
	};

	struct LatchData
	{
		Deferred::DirectionalShadowLightData light{};
		ExponentialHeightFog::EngineLocalShadows engineShadows{};
		alignas(org::ConstantViews::kAlignment) FarthestDepthSize farthestDepth;
		std::array<std::uint32_t, 4> pyramidBase{};  // HiZParameters
		std::array<std::uint32_t, 4> pyramidMips{};  // SpdParameters
		alignas(org::ConstantViews::kAlignment) ViewAtmosphere::Parameters parameters{};
	};
	constexpr std::uint32_t kEngineShadowsOffset = static_cast<std::uint32_t>(offsetof(LatchData, engineShadows));
	static_assert(offsetof(LatchData, light) == 0 && kEngineShadowsOffset % 16 == 0 &&
					  sizeof(ExponentialHeightFog::EngineLocalShadows) == 4 * 112,
		"LightScattering.cs.hlsl's latch layout");

	/** @brief Gate entries: per texture of the pair that is the history, the three injects, then the three integrates. */
	constexpr std::uint32_t Entry(std::uint32_t a_history, bool a_integrate, std::uint32_t a_grid)
	{
		return a_history * 2 * kGrids + (a_integrate ? kGrids : 0) + a_grid;
	}
	constexpr std::uint32_t kPyramidBase = 2 * 2 * kGrids;
	constexpr std::uint32_t kPyramidMips = kPyramidBase + 1;
	constexpr std::uint32_t kEntries = kPyramidMips + 1;

	/** @brief The grids and the atlas, whether the fog is on, and the shadow inputs. A history of other ones does not fit. */
	constexpr std::size_t kLayoutWords = offsetof(ViewAtmosphere::Parameters, flags) / sizeof(std::uint32_t);
	using HistoryKey = std::array<std::uint32_t, kLayoutWords + 2>;

	HistoryKey HistoryKeyOf(const ViewAtmosphere::Parameters& a_parameters)
	{
		HistoryKey key{};
		std::memcpy(key.data(), &a_parameters, kLayoutWords * sizeof(std::uint32_t));
		key[kLayoutWords] = a_parameters.flags.y;
		key[kLayoutWords + 1] = a_parameters.flags.z & (std::uint32_t{ ExponentialHeightFog::kFogDirectionalShadowMap } | ViewAtmosphere::kTerrainShadows);
		return key;
	}
}

struct ViewAtmosphereVolume::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> inject, integrate, pyramidBase, pyramidMips;
	RenderGraph::Frame::DeclaredTexture2D depthPyramid;
	org::OwnedDescriptorBinding linearSampler, shadowSampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	// Each version is born zero, which Written keeps from being read as history.
	std::array<RenderGraph::Frame::DeclaredTexture3D, 2> pair;

	RenderGraph::Frame::TemporalHistoryOf<HistoryKey> history;
	std::uint32_t written = 0;  // the texture of the pair that the last submitted run wrote
	const void* committedVersion = nullptr;
	std::optional<std::uint32_t> committedWritten;

	[[noreturn]] static void Fatal(std::string_view a_reason) { RenderGraph::Fatal(kName, a_reason); }
};

ViewAtmosphereVolume::ViewAtmosphereVolume() = default;
ViewAtmosphereVolume::~ViewAtmosphereVolume() = default;

void ViewAtmosphereVolume::Setup(const AtlasDeclaration& a_atlas)
{
	auto state = std::make_unique<Impl>();
	std::vector<std::pair<std::string, std::string>> injectDefines{ { "PHYSICAL_SKY", "" } };
	if (globals::features::exponentialHeightFog.loaded)
		injectDefines.emplace_back("EXP_HEIGHT_FOG", "");
	if (globals::features::lightLimitFix.loaded)
		injectDefines.emplace_back("LIGHT_LIMIT_FIX", "");
	if (globals::features::terrainShadows.loaded)
		injectDefines.emplace_back("TERRAIN_SHADOWS", "");
	if (globals::features::cloudShadows.loaded)
		injectDefines.emplace_back("CLOUD_SHADOWS", "");
	state->inject = RenderGraph::Programs::Queue("ViewAtmosphere",
		ComputeProgram::Desc{ .source = kInjectShader, .constantWords = kInjectWords, .defines = RenderGraph::AnchorPasses::Defines(injectDefines) });
	state->integrate = RenderGraph::Programs::Queue("ViewAtmosphere",
		ComputeProgram::Desc{ .source = kIntegrateShader, .constantWords = kIntegrateWords, .defines = RenderGraph::AnchorPasses::Defines({ { "PHYSICAL_SKY", "" } }) });
	state->pyramidBase = RenderGraph::Programs::Queue("ViewAtmosphere",
		ComputeProgram::Desc{ .source = kPyramidBaseShader, .constantWords = ShaderBindings::Words<PyramidBaseBlock>() });
	state->pyramidMips = RenderGraph::Programs::Queue("ViewAtmosphere",
		ComputeProgram::Desc{ .source = kPyramidMipsShader, .constantWords = ShaderBindings::Words<PyramidMipsBlock>() });
	namespace Vars = RenderGraph::Frame::Vars;
	state->depthPyramid = RenderGraph::Frame::DeclareTexture2D("ViewAtmosphere::FarthestDepth",
		RenderGraph::Frame::SizedDesc2D{ RenderGraph::Frame::DependsOn(Vars::RenderSize()),
			[](const RenderGraph::Frame::Inputs& a_in) {
				const auto render = a_in.Get(Vars::RenderSize());
				const auto size = PyramidSize(render.width, render.height);
				return D3D11_TEXTURE2D_DESC{ .Width = size[0],
					.Height = size[1],
					.MipLevels = kPyramidOutputs + 1,
					.ArraySize = 1,
					.Format = DXGI_FORMAT_R32_FLOAT,
					.SampleDesc = { .Count = 1 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			} },
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient }, a_atlas.exists);
	state->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	state->shadowSampler = ShaderBindings::CreateSamplerFromD3D11(ExponentialHeightFog::ShadowSamplerDesc());
	if (!state->linearSampler || !state->shadowSampler)
		Impl::Fatal("the shared volume's samplers could not be made");
	state->latch = RenderGraph::MakeLatch("cs.view-atmosphere.volume.latch", static_cast<std::uint32_t>(sizeof(LatchData)));
	state->gate = RenderGraph::RunGate::Create("cs.view-atmosphere.volume.gate", kEntries);

	const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History, .versioned = true };
	for (std::uint32_t i = 0; i < 2; ++i) {
		state->pair[i] = RenderGraph::Frame::DeclareTexture3D(std::format("ViewAtmosphere::Source{}", i == 0 ? 'A' : 'B'), a_atlas.dependencies, a_atlas.desc,
			history, a_atlas.exists);
	}
	impl = std::move(state);
}

RenderGraph::Frame::Dependencies ViewAtmosphereVolume::Dependencies()
{
	namespace Vars = RenderGraph::Frame::Vars;
	return SceneDepth::PrepassDependencies(RenderGraph::Frame::DependsOn(Vars::ShadowCascades(), Vars::EngineShadowMap()));
}

ViewAtmosphereVolume::Key ViewAtmosphereVolume::KeyAt(const RenderGraph::Frame::Inputs& a_in)
{
	namespace Vars = RenderGraph::Frame::Vars;
	return { a_in.Get(Vars::ShadowCascades()).size.width != 0, a_in.Get(Vars::EngineShadowMap()).size.width != 0, SceneDepth::PrepassBind(a_in) };
}

void ViewAtmosphereVolume::AddPasses(const Key& a_key, RenderGraph::AnchorPasses::Builder& a_builder, const GraphResources::Resource& a_luminance,
	const GraphResources::Resource& a_transmittance, const GraphResources::Resource& a_parameters)
{
	using Null = org::runtime::NullViewKind;
	const auto null = [](Null a_kind) { return Bind::Handle(DCLF::GpuTextures::Get().NullIndex(a_kind)); };
	// A loaded feature publishes for the session. The shaders ask the flags and the shared data whether an input holds anything yet.
	const auto published = [&](bool a_loaded, std::string_view a_id, Null a_kind) { return a_loaded ? Bind::Published(a_id) : null(a_kind); };
	const auto view = [&](bool a_loaded, std::string_view a_id, org::SRVViewType a_view, Null a_kind) {
		return a_loaded ? Bind::Published(a_id, static_cast<std::uint32_t>(a_view)) : null(a_kind);
	};
	const auto shadowMap = [&](bool a_made, std::uint32_t a_target) {
		if (!a_made)
			return null(Null::Texture2DArray);
		const auto map = FrameAnchors::EngineTexture(FrameAnchors::Depth(a_target));
		if (!map)
			Impl::Fatal("a shadow map has no graph slot");
		return Bind::SrvArray(map);
	};
	namespace features = globals::features;
	const bool lights = features::lightLimitFix.loaded;
	const bool localShadows = lights && LocalShadowsPasses::Get().IsActive();

	// The pair's entries are set per direction.
	std::vector<Bind> injectTable(InjectSlot::Count, Bind::Unused());
	injectTable[InjectSlot::LinearSampler] = Bind::Handle(impl->linearSampler.Index());
	injectTable[InjectSlot::ShadowSampler] = Bind::Handle(impl->shadowSampler.Index());
	injectTable[InjectSlot::DirectionalShadowMap] = shadowMap(a_key.cascades, RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM);
	injectTable[InjectSlot::MediumMsLut] = Bind::Published(PhysicalSkyPasses::kMultiscatterLutId);
	const auto& pyramid = *impl->depthPyramid;
	injectTable[InjectSlot::FarthestDepth] = Bind::Srv(pyramid);
	injectTable[InjectSlot::ViewAtmosphereData] = Bind::Srv(a_parameters);
	injectTable[InjectSlot::TexTrLut] = Bind::Published(PhysicalSkyPasses::kTransmittanceLutId);
	injectTable[InjectSlot::TexDiskPhaseLut] = Bind::Published(PhysicalSkyPasses::kDiskPhaseLutId);
	injectTable[InjectSlot::TexShadowVolume] = Bind::Published(VolumetricCloudsPasses::kShadowVolumeId);
	injectTable[InjectSlot::MeanProfile] = Bind::Published(VolumetricCloudsPasses::kCloudShadowMeanId);
	// The reflection sky SH's second row. Zero reads as no transport.
	injectTable[InjectSlot::TexCloudDiffuseTransport] = Bind::Published(ViewAtmosphereReflection::kSkySHId);
	injectTable[InjectSlot::ShadowHeightTexture] = published(features::terrainShadows.loaded, TerrainShadowsPasses::kShadowHeightId, Null::Texture2D);
	injectTable[InjectSlot::CloudShadowsTexture] = view(features::cloudShadows.loaded, CloudShadowsPasses::kTotalId, org::SRVViewType::TextureCube, Null::TextureCube);
	injectTable[InjectSlot::EnvIBLTexture] = published(features::ibl.loaded, IBLPasses::kEnvId, Null::Texture2D);
	injectTable[InjectSlot::SkyIBLTexture] = published(features::ibl.loaded, IBLPasses::kSkyId, Null::Texture2D);
	injectTable[InjectSlot::MediumEnvironment] = published(features::dynamicCubemaps.loaded, DynamicCubemapsPasses::kEnvBC6HId, Null::TextureCube);
	injectTable[InjectSlot::SkylightingProbeArray] = published(features::skylighting.loaded, SkylightingPasses::kProbeArrayId, Null::Texture3D);
	injectTable[InjectSlot::lights] = published(lights, LightCulling::kLightsId, Null::StructuredBuffer);
	injectTable[InjectSlot::lightList] = published(lights, LightCulling::kLightIndexListId, Null::StructuredBuffer);
	injectTable[InjectSlot::lightGrid] = published(lights, LightCulling::kLightGridId, Null::StructuredBuffer);
	injectTable[InjectSlot::LocalShadows] = published(localShadows, LocalShadowsPasses::kDataId, Null::StructuredBuffer);
	injectTable[InjectSlot::LocalShadowMaps] = view(localShadows, LocalShadowsPasses::kCacheId, org::SRVViewType::Texture2DArrayFull, Null::Texture2DArray);
	injectTable[InjectSlot::EngineLocalShadowMaps] = shadowMap(lights && a_key.engineShadows, ExponentialHeightFog::kEngineLocalShadowMaps);

	std::vector<Bind> integrateTable(IntegrateSlot::Count, Bind::Unused());
	integrateTable[IntegrateSlot::IntegratedLuminance] = Bind::Uav(a_luminance);
	integrateTable[IntegrateSlot::IntegratedTransmittance] = Bind::Uav(a_transmittance);
	integrateTable[IntegrateSlot::ViewAtmosphereData] = Bind::Srv(a_parameters);
	integrateTable[IntegrateSlot::SkylightingProbeArray] = injectTable[InjectSlot::SkylightingProbeArray];

	const auto constants = Bind::Constants(static_cast<std::uint32_t>(offsetof(LatchData, parameters)));
	const std::vector<Bind> integratePush{ Bind::Shared(), Bind::Table(), Bind::Step(), constants };
	const auto injectProgram = impl->inject.Get();
	const auto integrateProgram = impl->integrate.Get();
	a_builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "farthest-depth",
		.program = impl->pyramidBase.Get(),
		.bindings = { a_key.depth, Bind::Uav(pyramid, 0),
			Bind::Latch(static_cast<std::uint32_t>(offsetof(LatchData, pyramidBase))) },
		.gate = kPyramidBase });
	std::vector<Bind> mips{ Bind::Srv(pyramid, 0) };
	for (std::uint32_t mip = 1; mip <= kPyramidOutputs; ++mip)
		mips.push_back(Bind::Uav(pyramid, mip));
	mips.push_back(Bind::Latch(static_cast<std::uint32_t>(offsetof(LatchData, pyramidMips))));
	a_builder.Add(RenderGraph::AnchorPasses::Dispatch{
		.name = "farthest-depth-mips",
		.program = impl->pyramidMips.Get(),
		.bindings = std::move(mips),
		.gate = kPyramidMips });
	// The gate opens the direction whose history the last run wrote.
	for (std::uint32_t history = 0; history < 2; ++history) {
		const auto& from = *impl->pair[history];
		const auto& to = *impl->pair[1 - history];
		const char direction = history == 0 ? 'a' : 'b';
		auto inject = injectTable;
		inject[InjectSlot::MediumHistory] = Bind::Srv(from);
		inject[InjectSlot::MediumSource] = Bind::Uav(to);
		// One pass per grid: side by side the three injects take a quarter longer on D3D12 on NVIDIA.
		for (std::uint32_t grid = 0; grid < kGrids; ++grid)
			a_builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = std::format("{}.inject.{}", direction, grid),
				.program = injectProgram,
				.bindings = { Bind::Shared(), Bind::Table(), Bind::Latch(kEngineShadowsOffset),
					Bind::Latch(static_cast<std::uint32_t>(offsetof(LatchData, farthestDepth))), Bind::Handle(grid), constants,
					Bind::Constants(static_cast<std::uint32_t>(offsetof(LatchData, light))) },
				.gate = Entry(history, false, grid),
				.table = inject });
		// The grids are separate boxes of the same textures, so one pass integrates them side by side.
		auto integrate = integrateTable;
		integrate[IntegrateSlot::MediumSource] = Bind::Srv(to);
		a_builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = std::format("{}.integrate", direction),
			.program = integrateProgram,
			.bindings = integratePush,
			.gate = Entry(history, true, 0),
			.steps = kGrids,
			.table = std::move(integrate) });
	}
}

std::shared_ptr<const org::LatchBlock> ViewAtmosphereVolume::Latch() const
{
	return impl->latch;
}

std::shared_ptr<RenderGraph::RunGate> ViewAtmosphereVolume::Gate() const
{
	return impl->gate;
}

void ViewAtmosphereVolume::RegisterResources(org::RenderGraph& a_graph) const
{
	impl->pair[0]->Register(a_graph);
	impl->pair[1]->Register(a_graph);
	impl->depthPyramid->Register(a_graph);
}

ViewAtmosphere::Parameters ViewAtmosphereVolume::Commit()
{
	auto& state = *impl;
	const auto& atmosphere = globals::features::viewAtmosphere;
	const auto& fog = globals::features::exponentialHeightFog;
	const auto& cubemaps = globals::features::dynamicCubemaps;
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	const bool useFog = fog.IsActive();
	const auto lights = ExponentialHeightFog::ReadLightInputs(useFog && fog.settings.volumetricFogEnabled);
	// The adopted revision's, so the grids fit the bound versions.
	auto parameters = atmosphere.ParametersFor(atmosphere.LayoutAt(adopted.Values()), useFog);
	parameters.flags.z = lights.flags | (globals::features::terrainShadows.IsShadowMapReady() ? ViewAtmosphere::kTerrainShadows : 0u) |
	                     (cubemaps.loaded && cubemaps.cubemapValid[0] ? ViewAtmosphere::kEnvironment : 0u);
	const auto from = state.written;
	if (globals::state->isMapMenuOpen) {
		// The world map's frames have neither history nor jitter. Closing the map is a camera cut, so the world starts again.
		parameters.history = float4{};
		state.history.Clear();
	} else {
		const auto key = HistoryKeyOf(parameters);
		if (!state.history.Valid(key) || !adopted.Written(state.pair[from]))
			parameters.history.x = 0.0f;
		FrameAnchors::AfterSubmit([&state, key] { state.history.Written(key); });
	}
	// On every run, so the inject pass never binds texels nothing wrote.
	const auto render = Util::RenderSize();
	const auto width = static_cast<std::uint32_t>(std::lround(render.x)), height = static_cast<std::uint32_t>(std::lround(render.y));
	const auto pyramid = PyramidSize(width, height);
	LatchData data{ .light = Deferred::Sun().light, .engineShadows = lights.engineShadows, .parameters = parameters };
	// Fractional texels keep the cells aligned with the depth.
	data.farthestDepth = { .mips = parameters.history.x > 0.0f ? kPyramidOutputs + 1 : 0u,
		.size = { static_cast<float>(width) / kPyramidFactor, static_cast<float>(height) / kPyramidFactor } };
	data.pyramidBase = { width, height, pyramid[0], pyramid[1] };
	data.pyramidMips = { pyramid[0], pyramid[1], kPyramidOutputs, 0 };
	state.latch->WriteValue(RenderGraph::RunGate::Current(), 0, data);
	state.gate->OpenDispatch(kPyramidBase, pyramid[0] / 8, pyramid[1] / 8);
	state.gate->OpenDispatch(kPyramidMips, pyramid[0] / kPyramidTile, pyramid[1] / kPyramidTile);
	for (std::uint32_t grid = 0; grid < kGrids; ++grid) {
		const auto size = parameters.grids[grid].size;
		state.gate->OpenDispatch(Entry(from, false, grid), (size.x + 7u) / 8u, (size.y + 7u) / 8u, (size.z + 3u) / 4u);
		state.gate->OpenDispatch(Entry(from, true, grid), (size.x + 7u) / 8u, (size.y + 7u) / 8u, 1);
	}
	// The next frame reads it once this run is submitted (Executed).
	state.committedWritten = 1u - from;
	state.committedVersion = adopted.Version(state.pair[1u - from]);
	return parameters;
}

void ViewAtmosphereVolume::Executed()
{
	auto& state = *impl;
	if (const auto source = std::exchange(state.committedWritten, std::nullopt)) {
		state.written = *source;
		RenderGraph::Frame::NoteWritten(state.pair[*source], state.committedVersion);
	}
}
