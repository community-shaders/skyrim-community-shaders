// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/PhysicalSky/ORGVolumetricCloudsInternal.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "Features/PhysicalSky/ORGCloudInputs.h"
#include "Features/PhysicalSky/ORGCloudMaps.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/FrameClock.h"

void ORGVolumetricClouds::SetInputSource(InputSource a_source) { inputs = std::move(a_source); }

#include "Buffer.h"
#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/ORGTerrainShadows.h"
#include "Features/ViewAtmosphere.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/D3D11Wrapper.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include <Render/RunReadback.h>
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

// The handle table's names, in the shader's order.
#include "../../../features/Physical Sky/Shaders/PhysicalSky/CloudTableList.hlsli"

#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kVolumetricsShader = "PhysicalSky/Volumetrics.cs.hlsl";
	constexpr const char* kMiddleBoundsShader = "PhysicalSky/MidCloudBounds.cs.hlsl";
	constexpr const char* kBoundaryShader = "PhysicalSky/CloudBoundary.hlsl";
	// Volumetrics.cs.hlsl's push block: the shared handles, the table, the cloud constants, then nine latches.
	constexpr std::uint32_t kCloudWords = 4 + 2 + 1 + 9 * 2;
	// MidCloudBounds.cs.hlsl's: the weather map, the finer mip and the output mip.
	constexpr std::uint32_t kMiddleBoundsWords = 3;
	// CloudBoundary.hlsl's: the shared handles, the NDF height and modeling maps, the sampler and the parameters' latch.
	constexpr std::uint32_t kBoundaryWords = 4 + 1 + 1 + 1 + 2;

	struct CloudProgramDesc
	{
		const wchar_t* entry;
		std::vector<const wchar_t*> defines;
	};

	/** @brief Each program's entry and defines, in CloudProgram's order. */
	const std::array<CloudProgramDesc, kCloudProgramCount>& CloudProgramDescs()
	{
		static const std::array<CloudProgramDesc, kCloudProgramCount> descs{ {
			{ L"buildCloudHeightBounds", {} },
			{ L"reduceCloudHeightBounds", {} },
			{ L"buildCloudAmbientSH", {} },
			{ L"reduceCloudAmbientSH", {} },
			{ L"buildCloudAmbientLighting", {} },
			{ L"buildCloudAmbientDensity", {} },
			{ L"buildCloudAmbientBoundary", {} },
			{ L"sweepCloudAmbient", {} },
			{ L"sweepCloudAmbient", { L"CLOUD_AMBIENT_SWEEP_THREADS=16" } },
			{ L"projectCloudAmbient", {} },
			{ L"updateCloudAmbientLayout", {} },
			{ L"resolveCloudAmbientView", {} },
			{ L"main", { L"CLOUD_AP_SHADOW", L"CLOUD_MAIN_DISPATCH" } },
			{ L"buildUpperSunDepth", { L"NO_CLOUD_STORMS" } },
			{ L"renderUpperView", { L"NO_CLOUD_STORMS" } },
			{ L"classifyUpperTiles", { L"NO_CLOUD_STORMS" } },
			{ L"renderUpperTiles", { L"NO_CLOUD_STORMS" } },
			{ L"classifyStormTiles", {} },
			{ L"main", { L"CLOUD_AP_SHADOW", L"CLOUD_MAIN_DISPATCH", L"NO_CLOUD_STORMS" } },
			{ L"main", { L"CLOUD_AP_SHADOW", L"CLOUD_MAIN_DISPATCH", L"NO_CLOUD_STORMS", L"NO_LOCAL_NDF" } },
			{ L"main", { L"CLOUD_AP_SHADOW", L"CLOUD_MAIN_DISPATCH", L"VOLCANIC_STORMS_ONLY" } },
			{ L"main", { L"CLOUD_AP_SHADOW", L"CLOUD_MAIN_DISPATCH", L"VOLCANIC_STORMS_ONLY", L"SINGLE_CLOUD_STORM" } },
			{ L"renderCubemap", { L"CLOUD_REFLECTION", L"VOLCANIC_STORMS_ONLY" } },
			{ L"renderShadowVolume", { L"VOLCANIC_STORMS_ONLY" } },
			{ L"buildCloudAmbientDensity", { L"VOLCANIC_STORMS_ONLY" } },
			{ L"renderVoxelView", { L"CLOUD_AP_SHADOW", L"CLOUD_VOXELS", L"CLOUD_VOXEL_VIEW", L"NO_CLOUD_STORMS" } },
			{ L"renderVoxelView", { L"CLOUD_AP_SHADOW", L"CLOUD_VOXELS", L"CLOUD_VOXEL_SINGLE", L"CLOUD_VOXEL_VIEW", L"NO_CLOUD_STORMS" } },
			{ L"buildVoxelLighting", { L"CLOUD_VOXELS" } },
			{ L"renderCubemap", { L"CLOUD_REFLECTION", L"CLOUD_VOXELS", L"CLOUD_VOXEL_COARSE" } },
			{ L"renderShadowVolume", { L"CLOUD_VOXELS" } },
			{ L"buildCloudAmbientDensity", { L"CLOUD_VOXELS" } },
			{ L"filterCloud", {} },
			{ L"filterCloud", { L"CLOUD_BLUR_RADIUS=2" } },
			{ L"filterCloudWideFast", {} },
			{ L"reproject", {} },
			{ L"reproject", { L"CLOUD_FAST_RECONSTRUCTION" } },
			{ L"reprojectCubemap", {} },
			{ L"renderShadowVolume", {} },
			{ L"renderShadowVolume", { L"NO_CLOUD_STORMS" } },
			{ L"renderShadowColumns", { L"NO_CLOUD_STORMS" } },
			{ L"renderShadowVolume", { L"NO_CLOUD_STORMS", L"NO_LOCAL_NDF" } },
			{ L"renderShadowColumns", { L"NO_CLOUD_STORMS", L"NO_LOCAL_NDF" } },
			{ L"resampleShadowVolume", {} },
			{ L"buildCloudShadowMean", {} },
			{ L"buildCloudShadowMean", { L"NO_CLOUD_STORMS" } },
			{ L"buildCloudShadowMean", { L"VOLCANIC_STORMS_ONLY" } },
			{ L"buildCloudShadowMean", { L"CLOUD_VOXELS" } },
			{ L"renderCubemap", { L"CLOUD_REFLECTION" } },
			{ L"findLightningSource", { L"CLOUD_VOXELS" } },
			{ L"compositeLightning", { L"CLOUD_VOXELS" } },
			{ L"compositeLightningCube", { L"CLOUD_VOXELS" } },
			{ L"renderCubemapUpper", { L"CLOUD_REFLECTION" } },
		} };
		return descs;
	}

	constexpr float KilometersToGameUnits(float a_value) { return a_value / Util::Units::GAME_UNIT_TO_KM; }

	/** @brief The screen targets' extent for a revision's values: the render size while the sky and its clouds are on, else one texel. */
	std::array<std::uint32_t, 2> CloudScreenExtent(const RenderGraph::Frame::Inputs& a_in)
	{
		const auto& settings = globals::features::physicalSky.settings;
		if (!a_in.Get(settings.enabled) || !a_in.Get(settings.enableVolumetricClouds))
			return { 1, 1 };
		const auto render = a_in.Get(RenderGraph::Frame::Vars::RenderSize());
		return { render.width, render.height };
	}
}

namespace ORGVolumetricCloudsDetail
{
	CloudTwins& Twins()
	{
		static CloudTwins s_twins;
		return s_twins;
	}
}

ORGVolumetricClouds::ORGVolumetricClouds() = default;
ORGVolumetricClouds::~ORGVolumetricClouds() = default;

namespace
{
	/** @brief The export flags a D3D11 description's bind flags ask for. */
	GraphResources::Export CloudExports(UINT a_bindFlags)
	{
		auto exports = GraphResources::Export::SRV;
		if (a_bindFlags & D3D11_BIND_UNORDERED_ACCESS)
			exports = exports | GraphResources::Export::UAV;
		if (a_bindFlags & D3D11_BIND_RENDER_TARGET)
			exports = exports | GraphResources::Export::RTV;
		return exports;
	}

	/**
	* @brief Keeps a new twin and its wrapper's registration under its name, replacing one made before, and notes the twin by the
	* wrapper object. Returns the wrapper object, which the feature owns.
	*/
	template <class Twin, class Wrapper>
	auto* CloudKeep(std::map<std::string, std::unique_ptr<Twin>>& a_store, std::map<std::string, GraphResources::D3D11Wrapper<Wrapper>>& a_wrappers,
		std::unique_ptr<Twin> a_twin, const char* a_name)
	{
		auto& twins = Twins();
		const auto name = a_twin->Name();
		if (const auto found = a_store.find(name); found != a_store.end()) {
			std::erase_if(twins.byWrapper, [&](const auto& a_entry) { return a_entry.second == found->second.get(); });
			a_wrappers.erase(name);
			a_store.erase(found);
		}
		auto wrapper = GraphResources::MakeWrapper(*a_twin, a_name);
		auto* object = wrapper.Get();
		twins.byWrapper[static_cast<const void*>(object)] = a_twin.get();
		a_wrappers.insert_or_assign(name, std::move(wrapper));
		a_store.emplace(name, std::move(a_twin));
		++twins.generation;
		return object;
	}
}

Texture2D* ORGVolumetricClouds::MakeTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId)
{
	if (!On())
		return nullptr;
	const std::string name = a_publishedId.empty() ? std::string(a_name) : std::string(a_publishedId);
	D3D11_TEXTURE2D_DESC desc = a_desc;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE;
	const auto exports = CloudExports(desc.BindFlags);
	// Every cloud texture is read in a later frame or written only on a change, and D3D11 binds them for engine draws.
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = exports };
	auto texture = std::make_unique<GraphResources::Texture2D>(desc, name, options);
	if (!texture->D3D11() || !texture->SRV() || (GraphResources::Has(exports, GraphResources::Export::UAV) && !texture->UAV()) ||
		(GraphResources::Has(exports, GraphResources::Export::RTV) && !texture->RTV()))
		Fatal(fmt::format("{} could not be made on the render graph", name));
	if (!a_publishedId.empty())
		PublishedResources::Publish(a_publishedId, *texture);
	// The twin keeps the image, the wrapper the D3D11 texture and its views.
	auto& twins = Twins();
	return CloudKeep(twins.textures2D, twins.wrappers2D, std::move(texture), a_name);
}

Texture3D* ORGVolumetricClouds::MakeTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const char* a_name, std::string_view a_publishedId)
{
	if (!On())
		return nullptr;
	const std::string name = a_publishedId.empty() ? std::string(a_name) : std::string(a_publishedId);
	D3D11_TEXTURE3D_DESC desc = a_desc;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = CloudExports(desc.BindFlags) };
	auto texture = std::make_unique<GraphResources::Texture3D>(desc, name, options);
	if (!texture->D3D11() || !texture->SRV() || ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) && !texture->UAV()))
		Fatal(fmt::format("{} could not be made on the render graph", name));
	if (!a_publishedId.empty())
		PublishedResources::Publish(a_publishedId, *texture);
	auto& twins = Twins();
	return CloudKeep(twins.textures3D, twins.wrappers3D, std::move(texture), a_name);
}

void ORGVolumetricClouds::Setup(const PhysicalSky& a_feature)
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	const auto& descs = CloudProgramDescs();
	for (std::size_t i = 0; i < kCloudProgramCount; ++i) {
		ComputeProgram::Desc desc{ .source = kVolumetricsShader, .entry = descs[i].entry, .constantWords = kCloudWords };
		for (const auto* define : descs[i].defines) {
			const std::wstring_view text(define);
			const auto equals = text.find(L'=');
			desc.defines.emplace_back(std::wstring(text.substr(0, equals)), equals == std::wstring_view::npos ? std::wstring() : std::wstring(text.substr(equals + 1)));
		}
		next->programs[i] = RenderGraph::Programs::Queue("VolumetricClouds", std::move(desc));
	}
	next->middleBounds = RenderGraph::Programs::Queue("VolumetricClouds", ComputeProgram::Desc{ .source = kMiddleBoundsShader, .constantWords = kMiddleBoundsWords });
	next->middleBoundsReduce = RenderGraph::Programs::Queue("VolumetricClouds",
		ComputeProgram::Desc{ .source = kMiddleBoundsShader, .entry = L"reduceBounds", .constantWords = kMiddleBoundsWords });
	RasterProgram::Desc boundary{ .pixelSource = kBoundaryShader,
		.pixelEntry = L"pixelMain",
		.vertexSource = kBoundaryShader,
		.vertexEntry = L"vertexMain",
		.constantWords = kBoundaryWords };
	// As D3D11's boundary states: MIN blending of every channel, no culling, the counter-clockwise face in front.
	rhi::BlendAttachment minimum{ .enable = true,
		.srcColor = rhi::BlendFactor::One,
		.dstColor = rhi::BlendFactor::One,
		.colorOp = rhi::BlendOp::Min,
		.srcAlpha = rhi::BlendFactor::One,
		.dstAlpha = rhi::BlendFactor::One,
		.alphaOp = rhi::BlendOp::Min };
	boundary.targets = { { .format = rhi::Format::R32G32B32A32_Float, .blend = minimum } };
	boundary.raster = { .cull = rhi::CullMode::None, .frontCCW = true };
	next->boundary = RenderGraph::Programs::Queue("VolumetricClouds", std::move(boundary));
	next->gate = RenderGraph::RunGate::Create("cs.physical-sky.clouds.gate", kEntryCount);
	next->latch = RenderGraph::MakeLatch("cs.physical-sky.clouds.latch", kLatchBytes);
	next->readback = org::RunReadback::Create("PhysicalSky::LightningCandidates", { SkyLightning::kCandidates * static_cast<std::uint32_t>(sizeof(float4)) },
		RenderGraph::FatalHandler(kName));
	D3D11_BUFFER_DESC candidates{};
	candidates.ByteWidth = SkyLightning::kCandidates * sizeof(float4);
	candidates.Usage = D3D11_USAGE_DEFAULT;
	candidates.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	candidates.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	candidates.StructureByteStride = sizeof(float4);
	// Written by the query and read back on later runs, so it keeps its contents.
	next->candidates = std::make_unique<GraphResources::StructuredBuffer>(candidates, SkyLightning::kCandidates, "PhysicalSky::LightningCandidates",
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::History });
	// Written by the cube trace and read by the upper pass right after it, so transient.
	constexpr UINT kCubeTraceTexels = (PhysicalSky::kVolCubeSize / 4u) * (PhysicalSky::kVolCubeSize / 4u) * 6u;
	D3D11_BUFFER_DESC lower{};
	lower.ByteWidth = kCubeTraceTexels * sizeof(PhysicalSky::CloudReflectionLayer);
	lower.Usage = D3D11_USAGE_DEFAULT;
	lower.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	lower.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	lower.StructureByteStride = sizeof(PhysicalSky::CloudReflectionLayer);
	next->reflectionLower = std::make_unique<GraphResources::StructuredBuffer>(lower, kCubeTraceTexels, "PhysicalSky::CloudReflectionLower", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	if (a_feature.sampTileable) {
		D3D11_SAMPLER_DESC sampler{};
		a_feature.sampTileable->GetDesc(&sampler);
		next->tileable = ShaderBindings::CreateSamplerFromD3D11(sampler);
	}
	if (!next->readback || !*next->candidates || !*next->reflectionLower || !next->tileable)
		Fatal("the readback, candidates buffer, reflection buffer or tileable sampler could not be made");
	// On the sky's and the clouds' toggles and the render size, with the inputs the last Stage found.
	using namespace RenderGraph::Frame;
	const auto& settings = a_feature.settings;
	const std::weak_ptr<Impl> weak = next;
	next->client = DeclareClient<CloudClientKey, const CloudClientKey>(
		kCloudsClientId, DependsOn(Vars::RenderSize(), settings.enabled, settings.enableVolumetricClouds, Vars::MemoryDemands(), next->observed.Var()),
		[weak](const Inputs& a_in) -> std::optional<CloudClientKey> {
			const auto state = weak.lock();
			const auto& sky = globals::features::physicalSky.settings;
			// Without their memory the screen targets are one texel: no client, so no pass imports them.
			if (!state || !a_in.Get(sky.enabled) || !a_in.Get(sky.enableVolumetricClouds) || !MemoryDemand::Has(a_in, MemoryDemand::Use::Clouds))
				return std::nullopt;
			const auto* seen = state->observed.Get(a_in);
			if (!seen)
				return std::nullopt;
			return CloudClientKey{ seen->Resolved(), CloudScreenExtent(a_in) };
		},
		[weak](const CloudClientKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<const CloudClientKey> {
			const auto state = weak.lock();
			if (!state || !state->Make(globals::features::physicalSky, a_key, state, a_client))
				return nullptr;
			return std::make_shared<const CloudClientKey>(a_key);
		});
	impl = next;
	logger::info("[ORG] Physical Sky clouds: {} programs loaded; the client follows the frame revisions once a frame found its inputs", kCloudProgramCount + 3);
}

void ORGVolumetricClouds::RequestNeutral()
{
	if (!impl)
		return;
	impl->neutral = true;
	// A run committed before this request does not answer it, though it may be submitted after.
	impl->neutralCommitted = false;
}

bool ORGVolumetricClouds::OutputsWritten()
{
	// Every screen target is born neutral. A run of the client wrote the bound versions once Written says so, and its first run
	// cleared the plain twins (the shadow volume and its mean) to neutral.
	const auto& screens = Twins().screens;
	if (screens.empty())
		return false;
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	return std::ranges::all_of(screens, [&](const auto& a_entry) { return a_entry.second.lightning || adopted.Written(a_entry.second.twin); });
}

Texture2D* ORGVolumetricClouds::MakeScreenTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId,
	const std::array<float, 4>& a_neutral, bool a_lightning)
{
	if (!On())
		return nullptr;
	using namespace RenderGraph::Frame;
	const std::string name = a_publishedId.empty() ? std::string(a_name) : std::string(a_publishedId);
	auto& twins = Twins();
	if (twins.screens.contains(name))
		return nullptr;
	D3D11_TEXTURE2D_DESC desc = a_desc;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	const auto& settings = globals::features::physicalSky.settings;
	// History: read in a later frame. D3D11 binds them for engine draws. One texel while the clouds are off or have not been wanted
	// for a while (the existence rule, WantScreenTargets). Every version is born neutral, as the D3D11 path clears new targets, so
	// a new size or an on switch needs no clear.
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History,
		.d3d11 = CloudExports(desc.BindFlags),
		.birth = a_neutral == std::array<float, 4>{} ? Birth::Zero() : Birth::Value(a_neutral) };
	auto exists = MemoryDemand::ExistsFor(MemoryDemand::Use::Clouds, ExistsWhen(settings.enabled, settings.enableVolumetricClouds));
	if (a_lightning)
		exists = MemoryDemand::ExistsFor(MemoryDemand::Use::Lightning, std::move(exists));
	auto declared = DeclareTexture2D(name, RenderSized(desc), options, std::move(exists));
	if (!declared->D3D11() || !declared->SRV() || !declared->UAV())
		Fatal(fmt::format("{} could not be made on the render graph", name));
	// Published once, for the session. Readers follow the versions.
	if (!a_publishedId.empty())
		PublishedResources::Publish(a_publishedId, *declared);
	// The wrapper follows the bound version: RetargetWrappers re-points it at each adoption.
	auto wrapper = GraphResources::MakeWrapper(declared, a_name);
	auto* object = wrapper.Get();
	twins.byWrapper[static_cast<const void*>(object)] = declared.Get();
	twins.screens.emplace(name, CloudScreenTarget{ std::move(declared), std::move(wrapper), a_lightning });
	++twins.generation;
	return object;
}

Texture2D* ORGVolumetricClouds::MakeTraceTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::uint32_t a_tile,
	const std::array<float, 4>& a_neutral)
{
	if (!On())
		return nullptr;
	using namespace RenderGraph::Frame;
	const std::string name = a_name;
	auto& twins = Twins();
	if (twins.traces.contains(name))
		return nullptr;
	D3D11_TEXTURE2D_DESC desc = a_desc;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	const auto exports = CloudExports(desc.BindFlags);
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History,
		.d3d11 = exports,
		.birth = a_neutral == std::array<float, 4>{} ? Birth::Zero() : Birth::Value(a_neutral) };
	const auto sized = [desc, a_tile](const Inputs& a_inputs) {
		const auto render = a_inputs.Get(Vars::RenderSize());
		const auto extent = [a_tile](std::uint32_t a_size) { return (std::max)((TraceExtent(a_size) + a_tile - 1) / a_tile, 1u); };
		auto out = desc;
		out.Width = extent(render.width);
		out.Height = extent(render.height);
		return out;
	};
	const auto& settings = globals::features::physicalSky.settings;
	auto declared = DeclareTexture2D(name, DependsOn(Vars::RenderSize()), sized, options,
		MemoryDemand::ExistsFor(MemoryDemand::Use::Clouds, ExistsWhen(settings.enabled, settings.enableVolumetricClouds)));
	if (!declared->D3D11() || !declared->SRV() || (GraphResources::Has(exports, GraphResources::Export::UAV) && !declared->UAV()) ||
		(GraphResources::Has(exports, GraphResources::Export::RTV) && !declared->RTV()))
		Fatal(fmt::format("{} could not be made on the render graph", name));
	auto wrapper = GraphResources::MakeWrapper(declared, a_name);
	auto* object = wrapper.Get();
	twins.byWrapper[static_cast<const void*>(object)] = declared.Get();
	twins.traces.emplace(name, CloudScreenTarget{ std::move(declared), std::move(wrapper), false });
	++twins.generation;
	return object;
}

void ORGVolumetricClouds::WantScreenTargets()
{
	if (On())
		RenderGraph::Frame::MemoryDemand::Want(RenderGraph::Frame::MemoryDemand::Use::Clouds);
}

void ORGVolumetricClouds::FollowVersions(PhysicalSky& a_feature)
{
	// The wrappers were re-pointed at this frame's adoption. A screen target no run wrote yet holds a new version.
	bool changed = false;
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	for (const auto& [_, screen] : Twins().screens)
		if (screen.twin && !screen.lightning)
			changed |= !adopted.Written(screen.twin);
	if (changed) {
		// New targets are born neutral, as D3D11 clears new ones (EnsureVolumetricScreenResources). The history restarts.
		a_feature.volMainHistoryValid = false;
		a_feature.volHistoryFrameDim = float2{};
	}
}

std::uint32_t ORGVolumetricClouds::WrittenSlot()
{
	const auto& state = Get().impl;
	return state ? state->writtenSlot : 0u;
}

std::array<ID3D11ShaderResourceView*, 2> ORGVolumetricClouds::CurrentViews(const PhysicalSky& a_feature)
{
	const auto& state = Get().impl;
	const bool second = state && (state->Active() ? state->slot : state->writtenSlot) == 1;
	const auto& tr = second ? a_feature.texVolHistoryTr : a_feature.texVolTr;
	const auto& lum = second ? a_feature.texVolHistoryLum : a_feature.texVolLum;
	return { tr ? tr->srv.get() : nullptr, lum ? lum->srv.get() : nullptr };
}

bool ORGVolumetricClouds::QueueLightningQuery()
{
	if (!impl || !impl->pending)
		return false;
	impl->pending->query = true;
	impl->Open(*impl->pending, kLightningQuery, 1);
	return true;
}

bool ORGVolumetricClouds::TakeLightningCandidates(std::array<float4, SkyLightning::kCandidates>& a_out)
{
	if (!impl || !impl->readback || !impl->queryStamp)
		return false;
	std::uint32_t stamp = 0;
	const auto bytes = impl->readback->Take(0, &stamp);
	// A copy from a run before the query's holds an older query's candidates.
	if (bytes.size() < sizeof(a_out) || stamp < *impl->queryStamp)
		return false;
	std::memcpy(a_out.data(), bytes.data(), sizeof(a_out));
	impl->queryStamp.reset();
	return true;
}

namespace
{
	/** @brief As RenderVolumetricClouds' cleanup binds them for the pixel shaders: the filtered result and the shadow volume. */
	void CloudBindPixel(const PhysicalSky& a_feature)
	{
		std::array<ID3D11ShaderResourceView*, 3> outputs{ a_feature.texVolFilteredTr ? a_feature.texVolFilteredTr->srv.get() : nullptr,
			a_feature.texVolFilteredLum ? a_feature.texVolFilteredLum->srv.get() : nullptr,
			a_feature.texShadowVolume ? a_feature.texShadowVolume->srv.get() : nullptr };
		globals::d3d::context->PSSetShaderResources(110, static_cast<UINT>(outputs.size()), outputs.data());
	}

	/** @brief The AP shadow's inputs and what the key reads of them. Fills key and seen; returns the latch's light. */
	CloudShadowLight CloudObserveShadowInputs(ORGVolumetricClouds::Impl& state, CloudRegistrationKey& key, CloudSeen& seen)
	{
		// The AP shadow's inputs, as RenderVolumetricClouds binds them for the main view (t7, t36, t37, t98).
		CloudShadowLight light{};
		if (!globals::state->isMapMenuOpen) {
			const auto shadow = Deferred::LatchDirectionalShadow();
			light.light = shadow.light;
			light.lightCount = shadow.lit ? 1u : 0u;
			if (shadow.map) {
				seen.shadowDepth = FrameAnchors::EngineDepthOf(shadow.map);
				if (seen.shadowDepth == UINT32_MAX)
					seen.shadowOther.copy_from(shadow.map);
			}
			auto& terrainShadows = globals::features::terrainShadows;
			if (terrainShadows.IsShadowMapReady() && PublishedResources::IsExportOf(terrainShadows.GetShadowHeightSRV(), ORGTerrainShadows::kShadowHeightId))
				key.terrain = ORGTerrainShadows::kShadowHeightId;
			if (globals::features::cloudShadows.loaded)
				key.cloudLayer = ORGCloudShadows::PublishedLayerId(CloudShadows::kMaxCloudLayers - 1);
		} else if (const auto* last = state.observed.Latest()) {
			seen.shadowDepth = last->shadowDepth;
			seen.shadowOther = last->shadowOther;
			key.terrain = last->key.terrain;
			key.cloudLayer = last->key.cloudLayer;
		}
		return light;
	}

	/** @brief What Stage's steps share once the frame stages work: the client state, the frame's pending work and its values. */
	struct CloudFrameStager
	{
		using Impl = ORGVolumetricClouds::Impl;

		Impl& state;
		Impl::Pending& frame;
		PhysicalSky& f;
		const ORGVolumetricClouds::Frame& a_frame;
		const PhysicalSky::VolumetricCloudCB& c;
		const bool mapMenu;
		const CloudStormManager& storms;
		const bool volcanic;

		/** @brief Puts the frame's values into the latch. */
		void PutLatch(const CloudShadowLight& light);
		/** @brief Opens the shadow volume pass's dispatches. */
		void StageShadowVolume();
		/** @brief Opens the voxel lighting and the ambient SH. @return Whether the ambient transport runs this frame. */
		bool StageVoxelLightingAndSH();
		/** @brief Opens the middle bounds, the upper sun depth and the height bounds when their inputs changed. */
		void StageBounds();
		/** @brief Opens one cascade of the ambient transport, or resets the field when it is off. */
		void StageAmbientTransport(bool ambient);
		/** @brief Opens the main view, or the map menu clears. */
		void StageMainView();
		/** @brief Opens the lightning composite, the cubemap and the history copies. */
		void StageCompositeAndCube();
		/** @brief Updates the feature's history state, as the D3D11 pass leaves it. */
		void FinishHistory();
	};
}

void CloudFrameStager::PutLatch(const CloudShadowLight& light)
{
	// The latch's per-frame values.
	{
		auto cloud = c;
		if (cloud.stormCount > kMaxLatchStorms || cloud.voxelCount > kMaxLatchVoxels || cloud.localNdfAltitude.w > float(kMaxLatchWeights)) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::warn("[ORG] Physical Sky clouds: more storms ({}), voxel clouds ({}) or local layers ({}) than the latch holds; the rest are left out",
					cloud.stormCount, cloud.voxelCount, cloud.localNdfAltitude.w);
			cloud.stormCount = std::min(cloud.stormCount, kMaxLatchStorms);
			cloud.voxelCount = std::min(cloud.voxelCount, kMaxLatchVoxels);
			cloud.localNdfAltitude.w = std::min(cloud.localNdfAltitude.w, float(kMaxLatchWeights));
		}
		Impl::Put(frame, kCloudOffset, cloud);
		Impl::Put(frame, kShadowLightOffset, light);
		const auto& instances = storms.Instances();
		const auto stormCount = std::min<std::size_t>(instances.size(), kMaxLatchStorms);
		std::memcpy(frame.latch.data() + kStormsOffset, instances.data(), stormCount * sizeof(CloudStormData));
		if (instances.size() == 1)
			Impl::Put(frame, kSingleStormOffset, instances.front());
		const auto& weights = f.localNdfManager.LayerWeights();
		std::memcpy(frame.latch.data() + kWeightsOffset, weights.data(), std::min<std::size_t>(weights.size(), kMaxLatchWeights) * sizeof(float4));
		const auto& voxels = f.voxelCloudManager.Instances();
		std::memcpy(frame.latch.data() + kVoxelsOffset, voxels.data(), std::min<std::size_t>(voxels.size(), kMaxLatchVoxels) * sizeof(VoxelCloudData));
		const auto& channel = f.lightning.Channel();
		std::memcpy(frame.latch.data() + kSegmentsOffset, channel.data(), std::min<std::size_t>(channel.size(), SkyLightning::kMaxSegments) * sizeof(SkyLightning::Segment));
	}
}

void CloudFrameStager::StageShadowVolume()
{
	// The shadow volume pass, as RenderVolumetricClouds picks its dispatch.
	{
		constexpr auto W = PhysicalSky::kShadowVolW, H = PhysicalSky::kShadowVolH, D = PhysicalSky::kShadowVolD;
		const float shadowRangeGu = KilometersToGameUnits(f.settings.shadowVolumeRange);
		const float shadowThicknessGu = std::max(c.shadowVolumeTop - c.shadowVolumeBottom, 1.f);
		float3 ray = { -c.dirlightDir.x, -c.dirlightDir.y, -c.dirlightDir.z };
		ray.x *= W / shadowRangeGu;
		ray.y *= H / shadowRangeGu;
		ray.z *= D / shadowThicknessGu;
		const float largest = std::max({ std::abs(ray.x), std::abs(ray.y), std::abs(ray.z) });
		const bool horizontal = std::abs(ray.x) == largest || std::abs(ray.y) == largest;
		const bool serialColumns = !a_frame.voxelActive && c.stormCount == 0u && (!horizontal || c.middleLayer.z > 0.f);
		const bool local = c.localNdfAltitude.z > 0.f;  // InLocalNdf's test
		const std::uint32_t entry = a_frame.voxelActive ? kShadowVoxel :
		                            c.stormCount == 0u  ? (serialColumns ? (local ? kShadowColumns : kShadowColumnsNoLocal) : (local ? kShadowWeather : kShadowWeatherNoLocal)) :
		                            volcanic            ? kShadowVolcanic :
		                                                  kShadowVolume;
		std::array<std::uint32_t, 3> groups{};
		if (serialColumns) {
			const std::uint32_t columnsY = horizontal ? D : H;
			groups = { (W + 7u) / 8u, (columnsY + 7u) / 8u, 1u };
		} else if (horizontal) {
			groups = { W, D, 1u };
		} else {
			constexpr std::uint32_t columnsPerGroup = W / D;
			groups = { W / columnsPerGroup, H, 1u };
		}
		// Commit opens the march at half rate. A new place, direction, range or variant marches at once.
		const float cellSize = shadowRangeGu / W;  // Mirrors CloudShadowVolume::GridCenter (W == H)
		static_assert(W == H);
		frame.shadowMarch.emplace(entry, groups);
		frame.shadowKey = {
			.cellX = static_cast<std::int64_t>(std::floor(a_frame.camera.x / cellSize)),
			.cellY = static_cast<std::int64_t>(std::floor(a_frame.camera.y / cellSize)),
			// Same x, then y, then z tie-break as renderShadowColumns and renderShadowVolume.
			.axis = std::abs(ray.x) == largest ? 0u : (std::abs(ray.y) == largest ? 1u : 2u),
			.bottom = c.shadowVolumeBottom,
			.top = c.shadowVolumeTop,
			.range = shadowRangeGu,
			.entry = entry,
		};
		frame.shadowIncrement = ray / largest;
		frame.shadowRebuild = !f.volMainHistoryValid;
		state.Open(frame, kShadowHistoryCopy, 1);
		state.Open(frame, kShadowResample, (W + 7u) / 8u, (H + 7u) / 8u, (D + 3u) / 4u);
		const std::uint32_t mean = a_frame.voxelActive ? kShadowMeanVoxel : (c.stormCount == 0u ? kShadowMeanWeather : (volcanic ? kShadowMeanVolcanic : kShadowMean));
		state.Open(frame, mean, 1, PhysicalSky::kShadowMeanHeights);
	}
}

bool CloudFrameStager::StageVoxelLightingAndSH()
{
	// The main view and cubemap pass.
	// The lighting cache is built only into the target the adopted registration binds. A registration without it (the cache is
	// made with the placements, a revision before the graph registers it) or with an older one leaves the cache to build again.
	const auto adoptedKey = state.client.Adopted();
	const auto lightingTarget = adoptedKey ? adoptedKey->observed.inputs.voxelLighting : FrameAnchors::Texture{};
	if (lightingTarget != state.voxelLightingTarget) {
		state.voxelLightingTarget = lightingTarget;
		f.voxelCloudManager.InvalidateLighting();
	}
	if (a_frame.voxelActive && lightingTarget)
		if (const auto update = f.voxelCloudManager.PlanLighting(c.dirlightDir)) {
			Impl::Put(frame, kVoxelUpdateOffset, std::array<std::uint32_t, 4>{ (*update)[0], (*update)[1], 0u, 0u });
			state.Open(frame, kVoxelLighting, 64, 64, ((*update)[1] + 3u) / 4u);
		}
	state.Open(frame, kAmbientSH, 8);
	state.Open(frame, kAmbientReduce, 1);
	const bool ambient = !f.settings.cloudAmbientSHOnly && c.ambientStrength > 0.f && (c.msAlbedo > 0.f || c.stormCount > 0u);
	if (ambient)
		state.Open(frame, kAmbientLighting, 1, 5);
	return ambient;
}

void CloudFrameStager::StageBounds()
{
	// The middle weather map is made on the graph, maybe frames after the manager's update. Its bounds are built again in the
	// run after each committed update, so they never keep a map the update had not written yet.
	if (const auto middleCommits = ORGCloudMaps::Get().Committed("middle"); middleCommits != state.middleCommits) {
		state.middleCommits = middleCommits;
		f.middleBoundsDirty = true;
	}
	if (c.middleLayer.z > 0.f && f.middleBoundsDirty) {
		state.Open(frame, kMiddleBounds, PhysicalSky::kMiddleBoundsSize, PhysicalSky::kMiddleBoundsSize);
		for (std::uint32_t mip = 1; mip < PhysicalSky::kMiddleBoundsLevels; ++mip) {
			const auto groups = ((PhysicalSky::kMiddleBoundsSize >> mip) + 7u) / 8u;
			state.Open(frame, kMiddleBounds + mip, groups, groups);
		}
		f.middleBoundsDirty = false;
	}
	if (c.middleLayer.z > 0.f || a_frame.renderCirrus)
		state.Open(frame, kUpperSunDepth, 32, 32);
	// The height bounds read the NDF maps and the noise LUTs, which the graph also makes frames after their updates.
	if (const auto& maps = ORGCloudMaps::Get(); maps.Committed("ndf") + maps.Committed("noise") != state.ndfCommits) {
		state.ndfCommits = maps.Committed("ndf") + maps.Committed("noise");
		f.cloudHeightBoundsDirty = true;
	}
	if (!f.volMainHistoryValid || f.cloudHeightBoundsDirty) {
		state.Open(frame, kHeightBounds, 16, 16);
		state.Open(frame, kHeightBoundsReduce, 1);
		f.cloudHeightBoundsDirty = false;
	}
}

void CloudFrameStager::StageAmbientTransport(bool ambient)
{
	if (ambient) {
		const bool resetField = !f.cloudAmbientValid;
		if (resetField) {
			state.Open(frame, kAmbientReset, 1);
			f.cloudAmbientIterations.fill(0);
			f.cloudAmbientUpdateIndex = 0;
			f.cloudAmbientValid = true;
		}
		static constexpr std::uint32_t schedule[] = { 0, 1, 0, 2, 0, 3 };
		const std::uint32_t cascade = schedule[f.cloudAmbientUpdateIndex++ % std::size(schedule)];
		const std::uint32_t width = cascade == 0 ? PhysicalSky::kCloudAmbientVolumeWidth : PhysicalSky::kCloudAmbientVolumeWidth / 2;
		const std::uint32_t depth = width / 2;
		const PhysicalSky::CloudAmbientVolumeCB volume{
			.phase = a_frame.ambientPhase,
			.cascade = cascade,
			.width = width,
			.reset = resetField ? 1u : 0u,
			.iterations = ++f.cloudAmbientIterations[cascade]
		};
		Impl::Put(frame, kAmbientOffset, volume);
		static std::once_flag first;
		std::call_once(first, [&] { logger::info("[ORG] volumetric clouds: the first ambient transport step (cascade {}, width {})", cascade, width); });
		state.Open(frame, kAmbientBoundary, 1, 5);
		const std::uint32_t density = a_frame.voxelActive ? kAmbientDensityVoxel : (volcanic ? kAmbientDensityVolcanic : kAmbientDensity);
		state.Open(frame, density, width / 4, width / 4, depth / 4);
		state.Open(frame, cascade == 0 ? kAmbientSweep : kAmbientSweepFar, 2 * width, 2 * width, 26);
		state.Open(frame, kAmbientProject + cascade, width / 4, width / 4, depth / 4);
		state.Open(frame, kAmbientSourceCopy + cascade, 1);
		state.Open(frame, kAmbientLayoutIn, 1);
		state.Open(frame, kAmbientLayout, 1);
		state.Open(frame, kAmbientLayoutOut, 1);
		constexpr std::uint32_t nearViewGroups = (PhysicalSky::kCloudAmbientVolumeWidth / 4) * (PhysicalSky::kCloudAmbientVolumeWidth / 4) * (PhysicalSky::kCloudAmbientVolumeDepth / 4);
		constexpr std::uint32_t farViewGroups = nearViewGroups / 8;
		state.Open(frame, kAmbientView, nearViewGroups + (PhysicalSky::kCloudAmbientCascadeCount - 1) * farViewGroups);
	} else {
		f.cloudAmbientValid = false;
		// The SH-only main ray still reads the phase from the ambient constants.
		Impl::Put(frame, kAmbientOffset, PhysicalSky::CloudAmbientVolumeCB{ .phase = a_frame.ambientPhase });
	}
}

void CloudFrameStager::StageMainView()
{
	const auto lowW = a_frame.lowW, lowH = a_frame.lowH;
	const auto voxelRect = f.voxelCloudManager.ScreenRect(c.bottomZ, lowW, lowH);
	const bool voxelVisible = !voxelRect.Empty() && !mapMenu;
	f.lightning.QuerySource(nullptr);
	if (!mapMenu) {
		const PhysicalSky::CloudBoundaryCB boundary = {
			.gridOriginSpacing = { a_frame.boundaryOrigin.x, a_frame.boundaryOrigin.y, a_frame.boundarySpacing.x, a_frame.boundarySpacing.y },
			.fieldFrequencyWind = { c.lowNdfFrequency.x, c.lowNdfFrequency.y, a_frame.noiseWindOffset.x, a_frame.noiseWindOffset.y },
			.shearAltitude = { c.cloudShapeShear.x, c.cloudShapeShear.y, c.lowCloudBaseAltitude, c.lowCloudTopAltitude },
			.evolution = c.cloudEvolution,
			.frameDimensions = { a_frame.textureDim.x, a_frame.textureDim.y, static_cast<float>(lowW), static_cast<float>(lowH) },
			.cloudCurvatureRadius = c.cloudCurvatureRadius,
			.bottomZ = c.bottomZ,
			.gridCellCount = PhysicalSky::kCloudBoundaryCells,
			.cloudFrameIndex = f.volFrameIndex,
			.localRect = c.localNdfRect,
			.localAltitude = c.localNdfAltitude,
			.traceScale = c.cloudTraceScale
		};
		Impl::Put(frame, kBoundaryOffset, boundary);
		frame.boundary = true;

		const auto stormRect = storms.ScreenRect(c.bottomZ, lowW, lowH, { c.lowCloudTraceBottomAltitude, c.lowCloudTraceTopAltitude }, c.cloudCurvatureRadius);
		const bool stormVisible = !stormRect.Empty();
		Impl::Put(frame, kStormRectOffset, stormRect);
		if (stormVisible)
			state.Open(frame, kStormTiles, (lowW + 63u) / 64u, (lowH + 63u) / 64u);
		// Ordinary pixels keep the storm-free shader; with a storm in view it skips the storm's tiles.
		const bool weather = c.localNdfAltitude.z <= 0.f;
		const std::uint32_t ordinary = weather ? (stormVisible ? kMainWeatherTiles : kMainWeather) : (stormVisible ? kMainWithoutStormTiles : kMainWithoutStorm);
		state.Open(frame, ordinary, (lowW + 7u) / 8u, (lowH + 3u) / 4u);
		if (stormVisible) {
			const bool single = volcanic && storms.Count() == 1;
			const std::uint32_t groupWidth = volcanic ? 16u : 8u;
			const std::uint32_t groupHeight = volcanic && !single ? 4u : 8u;
			state.Open(frame, single ? kMainSingleVolcanic : (volcanic ? kMainVolcanic : kMainStorm), (stormRect.Width() + groupWidth - 1u) / groupWidth,
				(stormRect.Height() + groupHeight - 1u) / groupHeight);
		}
		if (voxelVisible) {
			Impl::Put(frame, kVoxelRectOffset, voxelRect);
			state.Open(frame, f.voxelCloudManager.Count() == 1 ? kVoxelViewSingle : kVoxelView, (lowW + 7u) / 8u, (lowH + 7u) / 8u);
			state.Open(frame, kVoxelCopy, 1);
		}
		if (c.middleLayer.z > 0.f || a_frame.renderCirrus) {
			// Below the middle layer, opaque foreground can hide whole tiles.
			const bool classify = c.middleLayer.z > 0.f && a_frame.camera.z - c.bottomZ < c.middleLayer.x;
			if (classify)
				state.Open(frame, kUpperTiles, (lowW + 7u) / 8u, (lowH + 7u) / 8u);
			state.Open(frame, classify ? kUpperViewTiles : kUpperView, (lowW + 7u) / 8u, (lowH + 7u) / 8u);
			state.Open(frame, kUpperCopy, 1);
		}
		const bool fast = f.settings.cloudFastReconstruction;
		state.Open(frame, fast ? kReprojectFast : kReproject, (a_frame.renderW + 7u) >> 3, (a_frame.renderH + 7u) >> 3);
		const int blurRadius = std::clamp(f.settings.cloudBlurRadius, 0, 2);
		if (blurRadius == 0)
			state.Open(frame, kFilterCopy, 1);
		else
			state.Open(frame, blurRadius == 1 ? kFilter : (fast ? kFilterWideFast : kFilterWide), (a_frame.renderW + 7u) >> 3, (a_frame.renderH + 7u) >> 3);
	} else {
		state.Open(frame, kMapMenuClear, 1);
	}
}

void CloudFrameStager::StageCompositeAndCube()
{
	if (!mapMenu && f.cbData.lightningColorIntensity.w > 0.f)
		state.Open(frame, kLightningComposite, (a_frame.renderW + 7u) / 8u, (a_frame.renderH + 7u) / 8u);
	state.Open(frame, a_frame.voxelActive ? kCubeVoxel : (volcanic ? kCubeVolcanic : kCube), PhysicalSky::kVolCubeSize / 4u, PhysicalSky::kVolCubeSize / 4u, 6);
	state.Open(frame, kCubeUpper, PhysicalSky::kVolCubeSize / 4u, PhysicalSky::kVolCubeSize / 4u, 6);
	state.Open(frame, kCubeReproject, (PhysicalSky::kVolCubeSize + 7u) >> 3, (PhysicalSky::kVolCubeSize + 7u) >> 3, 6);
	if (f.lightning.HasSource())
		state.Open(frame, kLightningCube, (PhysicalSky::kVolCubeSize + 7u) / 8u, (PhysicalSky::kVolCubeSize + 7u) / 8u, 6);
	state.Open(frame, kHistories, 1);
}

void CloudFrameStager::FinishHistory()
{
	// The feature's history state, as the D3D11 pass leaves it.
	f.lightning.CloudFrameComplete(f.volMainHistoryValid && !mapMenu);
	f.volMainHistoryValid = true;
	f.volHistoryWind = f.volWind;
	f.cloudStormManager.CommitMotion();
	f.volHistoryViewProj = Snapshot::FrameCamera::Main().GetCameraViewProj();
	f.volHistoryCamera = a_frame.camera;
	f.volHistoryCurvatureRadius = c.cloudCurvatureRadius;
	f.volHistoryFrameDim = mapMenu ? float2{} : a_frame.frameDim;
	++f.volFrameIndex;
}

void ORGVolumetricClouds::Stage(PhysicalSky& a_feature, const Frame& a_frame)
{
	auto& f = a_feature;
	CloudBindPixel(f);
	if (!impl || !a_frame.cloud)
		return;
	auto& state = *impl;
	state.pending.reset();
	if (!inputs)
		Fatal("no cloud inputs (ORGCloudInputs) are wired");
	CloudRegistrationKey key;
	CloudSeen seen;
	if (!inputs(f, key.inputs))
		return;

	const CloudShadowLight light = CloudObserveShadowInputs(state, key, seen);
	key.twins = Twins().generation;

	// What the client reads is not a variable yet. A change is an event: the next revision registers it again.
	seen.key = std::move(key);
	state.observed.Observe(seen);
	// Until the adopted revision holds a registration the clouds render nothing, and the targets keep their neutral clears.
	if (!state.client.Adopted())
		return;

	auto& frame = state.pending.emplace();
	state.pendingFrame = RenderGraph::FrameClock::BeginFrame();
	const auto& c = *a_frame.cloud;
	const bool mapMenu = globals::state->isMapMenuOpen;
	const auto& storms = f.cloudStormManager;
	const bool volcanic = storms.VolcanicOnly();

	CloudFrameStager stager{ state, frame, f, a_frame, c, mapMenu, storms, volcanic };

	stager.PutLatch(light);
	stager.StageShadowVolume();
	const bool ambient = stager.StageVoxelLightingAndSH();
	stager.StageBounds();
	stager.StageAmbientTransport(ambient);
	stager.StageMainView();
	stager.StageCompositeAndCube();
	stager.FinishHistory();
}
