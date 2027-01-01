
#include "Features/PhysicalSky/VolumetricCloudsPassesInternal.h"
#include "Globals.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"

namespace
{
	constexpr const char* kVolumetricsShader = "PhysicalSky/Volumetrics.cs.hlsl";
	constexpr const char* kMiddleBoundsShader = "PhysicalSky/MidCloudBounds.cs.hlsl";
	constexpr const char* kBoundaryShader = "PhysicalSky/CloudBoundary.hlsl";
	// The push blocks' words. Volumetrics.cs.hlsl: the shared handles, the table, the cloud constants, then nine latches.
	constexpr std::uint32_t kCloudWords = SharedConstants::kWords + 2 + 1 + 9 * 2;
	// MidCloudBounds.cs.hlsl: the weather map, the finer mip and the output mip.
	constexpr std::uint32_t kMiddleBoundsWords = 3;
	// CloudBoundary.hlsl: the shared handles, the NDF height and modeling maps, the sampler and the parameters' latch.
	constexpr std::uint32_t kBoundaryWords = SharedConstants::kWords + 1 + 1 + 1 + 2;

	struct CloudProgramDesc
	{
		const wchar_t* entry;
		std::vector<const wchar_t*> defines;
	};

	/** @brief In CloudProgram's order. */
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

	/** @brief The render size while the sky and its clouds are on, else one texel. */
	std::array<std::uint32_t, 2> CloudScreenExtent(const RenderGraph::Frame::Inputs& a_in)
	{
		const auto& settings = globals::features::physicalSky.settings;
		if (!a_in.Get(settings.enabled) || !a_in.Get(settings.enableVolumetricClouds))
			return { 1, 1 };
		const auto render = a_in.Get(RenderGraph::Frame::Vars::RenderSize());
		return { render.width, render.height };
	}
}

namespace VolumetricCloudsPassesDetail
{
	CloudTwins& Twins()
	{
		static CloudTwins s_twins;
		return s_twins;
	}
}

VolumetricCloudsPasses::VolumetricCloudsPasses() = default;
VolumetricCloudsPasses::~VolumetricCloudsPasses() = default;

namespace
{
	template <class Desc>
	Desc CloudTextureDesc(Desc a_desc)
	{
		a_desc.Usage = D3D11_USAGE_DEFAULT;
		a_desc.CPUAccessFlags = 0;
		a_desc.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE;
		return a_desc;
	}

	/** @brief A later frame reads the target, so it is History. */
	GraphResources::Options CloudTargetOptions(const std::array<float, 4>& a_neutral)
	{
		using RenderGraph::Frame::Birth;
		return { .lifetime = GraphResources::Lifetime::History, .birth = a_neutral == std::array<float, 4>{} ? Birth::Zero() : Birth::Value(a_neutral) };
	}

	/** @brief Keeps a new texture, and publishes it when it has an id. */
	template <class Kept, class Declared, class... More>
	auto* CloudKeep(std::vector<Kept>& a_store, Declared a_declared, std::string_view a_publishedId, More... a_more)
	{
		const auto* texture = a_declared.Get();
		if (!a_publishedId.empty())
			PublishedResources::Publish(a_publishedId, *texture);
		a_store.push_back(Kept{ std::move(a_declared), a_more... });
		return texture;
	}

	std::string CloudTextureName(const char* a_name, std::string_view a_publishedId)
	{
		return a_publishedId.empty() ? std::string(a_name) : std::string(a_publishedId);
	}
}

const GraphResources::Texture2D* VolumetricCloudsPasses::MakeTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId,
	const std::array<float, 4>& a_neutral)
{
	using namespace RenderGraph::Frame;
	return CloudKeep(Twins().textures2D,
		DeclareTexture2D(CloudTextureName(a_name, a_publishedId), Dependencies{}, [desc = CloudTextureDesc(a_desc)](const Inputs&) { return desc; }, CloudTargetOptions(a_neutral)), a_publishedId);
}

const GraphResources::Texture3D* VolumetricCloudsPasses::MakeTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const char* a_name, std::string_view a_publishedId,
	const std::array<float, 4>& a_neutral)
{
	using namespace RenderGraph::Frame;
	return CloudKeep(Twins().textures3D,
		DeclareTexture3D(CloudTextureName(a_name, a_publishedId), Dependencies{}, [desc = CloudTextureDesc(a_desc)](const Inputs&) { return desc; }, CloudTargetOptions(a_neutral)), a_publishedId);
}

void VolumetricCloudsPasses::Setup(const PhysicalSky& a_feature)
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
		if (ReadsConstantTable(static_cast<CloudProgram>(i))) {
			// The table takes one word instead of two.
			desc.constantWords = kCloudWords - 1;
			desc.defines.emplace_back(L"CLOUD_CONSTANT_TABLE", std::wstring());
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
	// The camera basis reverses the boundary mesh's winding, so the counter-clockwise face is in front.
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
	CD3D11_BUFFER_DESC candidates(SkyLightning::kCandidates * sizeof(float4), D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(float4));
	// Read back on later runs.
	next->candidates = std::make_unique<GraphResources::StructuredBuffer>(candidates, SkyLightning::kCandidates, "PhysicalSky::LightningCandidates",
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::History });
	constexpr UINT kCubeTraceTexels = (PhysicalSky::kVolCubeSize / 4u) * (PhysicalSky::kVolCubeSize / 4u) * 6u;
	CD3D11_BUFFER_DESC lower(kCubeTraceTexels * sizeof(PhysicalSky::CloudReflectionLayer), D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(PhysicalSky::CloudReflectionLayer));
	next->reflectionLower = std::make_unique<GraphResources::StructuredBuffer>(lower, kCubeTraceTexels, "PhysicalSky::CloudReflectionLower", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	next->tileable = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap);
	if (!next->readback || !*next->candidates || !*next->reflectionLower || !next->tileable)
		Fatal("the readback, candidates buffer, reflection buffer or tileable sampler could not be made");
	using namespace RenderGraph::Frame;
	const auto& settings = a_feature.settings;
	const std::weak_ptr<Impl> weak = next;
	next->client = DeclareKeyedClient<CloudClientKey>(
		kCloudsClientId, DependsOn(Vars::RenderSize(), settings.enabled, settings.enableVolumetricClouds, Vars::MemoryDemands(), Vars::ShadowCascades(), next->observed.Var()),
		[weak](const Inputs& a_in) -> std::optional<CloudClientKey> {
			const auto state = weak.lock();
			const auto& sky = globals::features::physicalSky.settings;
			// Without their memory the screen targets have one texel.
			if (!state || !a_in.Get(sky.enabled) || !a_in.Get(sky.enableVolumetricClouds) || !MemoryDemand::Has(a_in, MemoryDemand::Use::Clouds))
				return std::nullopt;
			const auto* seen = state->observed.Get(a_in);
			if (!seen)
				return std::nullopt;
			return CloudClientKey{ *seen, a_in.Get(Vars::ShadowCascades()).size.width != 0, CloudScreenExtent(a_in) };
		},
		[weak](const CloudClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			if (!state)
				return false;
			state->Make(globals::features::physicalSky, a_key, state, a_client);
			return true;
		});
	impl = next;
	logger::info("[ORG] Physical Sky clouds: {} programs loaded; the client follows the frame revisions once a frame found its inputs", kCloudProgramCount + 3);
}

bool VolumetricCloudsPasses::OutputsWritten()
{
	const auto& screens = Twins().screens;
	if (screens.empty())
		return false;
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	return std::ranges::all_of(screens, [&](const auto& a_entry) { return a_entry.lightning || adopted.Written(a_entry.twin); });
}

const GraphResources::Texture2D* VolumetricCloudsPasses::MakeScreenTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId,
	const std::array<float, 4>& a_neutral, bool a_lightning)
{
	using namespace RenderGraph::Frame;
	const auto& settings = globals::features::physicalSky.settings;
	auto exists = MemoryDemand::ExistsFor(MemoryDemand::Use::Clouds, ExistsWhen(settings.enabled, settings.enableVolumetricClouds));
	if (a_lightning)
		exists = MemoryDemand::ExistsFor(MemoryDemand::Use::Lightning, std::move(exists));
	return CloudKeep(Twins().screens,
		DeclareTexture2D(CloudTextureName(a_name, a_publishedId), RenderSized(CloudTextureDesc(a_desc)), CloudTargetOptions(a_neutral), std::move(exists)), a_publishedId, a_lightning);
}

const GraphResources::Texture2D* VolumetricCloudsPasses::MakeTraceTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::uint32_t a_tile,
	const std::array<float, 4>& a_neutral)
{
	using namespace RenderGraph::Frame;
	const auto sized = [desc = CloudTextureDesc(a_desc), a_tile](const Inputs& a_inputs) {
		const auto render = a_inputs.Get(Vars::RenderSize());
		const auto extent = [a_tile](std::uint32_t a_size) { return (std::max)((TraceExtent(a_size) + a_tile - 1) / a_tile, 1u); };
		auto out = desc;
		out.Width = extent(render.width);
		out.Height = extent(render.height);
		return out;
	};
	const auto& settings = globals::features::physicalSky.settings;
	return CloudKeep(Twins().textures2D,
		DeclareTexture2D(a_name, DependsOn(Vars::RenderSize()), sized, CloudTargetOptions(a_neutral),
			MemoryDemand::ExistsFor(MemoryDemand::Use::Clouds, ExistsWhen(settings.enabled, settings.enableVolumetricClouds))),
		{});
}

void VolumetricCloudsPasses::WantScreenTargets()
{
	RenderGraph::Frame::MemoryDemand::Want(RenderGraph::Frame::MemoryDemand::Use::Clouds);
}

void VolumetricCloudsPasses::FollowVersions(PhysicalSky& a_feature)
{
	bool changed = false;
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	for (const auto& screen : Twins().screens)
		if (screen.twin && !screen.lightning)
			changed |= !adopted.Written(screen.twin);
	if (changed) {
		a_feature.volMainHistoryValid = false;
		a_feature.volHistoryFrameDim = float2{};
	}
}

std::optional<CloudMapSets> VolumetricCloudsPasses::AdoptedMapSets()
{
	const auto& state = Get().impl;
	const auto adopted = state ? state->client.Adopted() : nullptr;
	return adopted ? std::optional(adopted->observed.mapSets) : std::nullopt;
}

const CloudInputs::Inputs* VolumetricCloudsPasses::LatestInputs()
{
	const auto& state = Get().impl;
	const auto* seen = state ? state->observed.Latest() : nullptr;
	return seen ? &seen->inputs : nullptr;
}

std::uint32_t VolumetricCloudsPasses::WrittenSlot()
{
	const auto& state = Get().impl;
	return state ? state->writtenSlot : 0u;
}

bool VolumetricCloudsPasses::QueueLightningQuery()
{
	if (!impl || !impl->pending)
		return false;
	impl->pending->query = true;
	// An older query's stamp would take its candidates for this one's, also when this run is dropped.
	impl->queryStamp.reset();
	impl->Open(*impl->pending, kLightningQuery, 1);
	return true;
}

bool VolumetricCloudsPasses::TakeLightningCandidates(std::array<float4, SkyLightning::kCandidates>& a_out)
{
	if (!impl || !impl->readback || !impl->queryStamp)
		return false;
	std::uint32_t stamp = 0;
	const auto bytes = impl->readback->Take(0, &stamp);
	// A copy from before the query holds an older query's candidates.
	if (bytes.size() < sizeof(a_out) || stamp < *impl->queryStamp)
		return false;
	std::memcpy(a_out.data(), bytes.data(), sizeof(a_out));
	impl->queryStamp.reset();
	return true;
}

namespace
{
	/** @brief What Stage's steps share once the frame stages work. */
	struct CloudFrameStager
	{
		using Impl = VolumetricCloudsPasses::Impl;

		Impl& state;
		Impl::Pending& frame;
		PhysicalSky& f;
		const VolumetricCloudsPasses::Frame& a_frame;
		const PhysicalSky::VolumetricCloudCB& c = *a_frame.cloud;
		const bool mapMenu = globals::state->isMapMenuOpen;
		const CloudStormSet& storms = f.cloudPlacement.Storms();
		const bool volcanic = storms.VolcanicOnly();

		void PutLatch(const PhysicalSkyPasses::ShadowLatch& light)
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
			const auto& instances = storms.active;
			const auto stormCount = std::min<std::size_t>(instances.size(), kMaxLatchStorms);
			std::memcpy(frame.latch.data() + kStormsOffset, instances.data(), stormCount * sizeof(CloudStormData));
			if (instances.size() == 1)
				Impl::Put(frame, kSingleStormOffset, instances.front());
			const auto& weights = f.cloudPlacement.Local().layerWeights;
			std::memcpy(frame.latch.data() + kWeightsOffset, weights.data(), std::min<std::size_t>(weights.size(), kMaxLatchWeights) * sizeof(float4));
			const auto& voxels = f.cloudPlacement.Voxels().active;
			std::memcpy(frame.latch.data() + kVoxelsOffset, voxels.data(), std::min<std::size_t>(voxels.size(), kMaxLatchVoxels) * sizeof(VoxelCloudData));
			const auto& channel = f.lightning.Channel();
			std::memcpy(frame.latch.data() + kSegmentsOffset, channel.data(), std::min<std::size_t>(channel.size(), SkyLightning::kMaxSegments) * sizeof(SkyLightning::Segment));
		}

		void StageShadowVolume()
		{
			constexpr auto W = PhysicalSky::kShadowVolW, H = PhysicalSky::kShadowVolH, D = PhysicalSky::kShadowVolD;
			const float shadowRangeGu = f.settings.shadowVolumeRange / Util::Units::GAME_UNIT_TO_KM;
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

		bool StageVoxelLightingAndSH()
		{
			// The lighting cache is built only into the target that the adopted registration binds. A registration made before the cache, or
			// with an older one, leaves it to be built again.
			const auto adoptedKey = state.client.Adopted();
			// A reload or another asset in a slot can bring new volumes for the same cache and placements.
			VoxelLightingMaps maps;
			if (adoptedKey) {
				const auto& inputs = adoptedKey->observed.inputs;
				maps = { inputs.voxelLighting, inputs.voxelModeling, inputs.voxelDistance };
			}
			if (maps != state.voxelLightingMaps) {
				state.voxelLightingMaps = maps;
				f.voxelCloudManager.InvalidateLighting();
			}
			if (a_frame.voxelActive && maps.lighting)
				if (const auto update = f.voxelCloudManager.PlanLighting(f.cloudPlacement.Voxels(), c.dirlightDir)) {
					Impl::Put(frame, kVoxelUpdateOffset, std::array<std::uint32_t, 4>{ (*update)[0], (*update)[1], 0u, 0u });
					state.Open(frame, kVoxelLighting, 64, 64, ((*update)[1] + 3u) / 4u);
					frame.marks.push_back([&f = f, count = (*update)[1]] { f.voxelCloudManager.LightingBuilt(count); });
				}
			state.Open(frame, kAmbientSH, 8);
			state.Open(frame, kAmbientReduce, 1);
			const bool ambient = !f.settings.cloudAmbientSHOnly && c.ambientStrength > 0.f && (c.msAlbedo > 0.f || c.stormCount > 0u);
			if (ambient)
				state.Open(frame, kAmbientLighting, 1, 5);
			return ambient;
		}

		void StageBounds()
		{
			// Each run makes the bounds again from the maps it reads, so they can't be older than the maps.
			if (c.middleLayer.z > 0.f) {
				state.Open(frame, kMiddleBounds, PhysicalSky::kMiddleBoundsSize, PhysicalSky::kMiddleBoundsSize);
				for (std::uint32_t mip = 1; mip < PhysicalSky::kMiddleBoundsLevels; ++mip) {
					const auto groups = ((PhysicalSky::kMiddleBoundsSize >> mip) + 7u) / 8u;
					state.Open(frame, kMiddleBounds + mip, groups, groups);
				}
			}
			if (c.middleLayer.z > 0.f || a_frame.renderCirrus)
				state.Open(frame, kUpperSunDepth, 32, 32);
			state.Open(frame, kHeightBounds, 16, 16);
			state.Open(frame, kHeightBoundsReduce, 1);
		}

		void StageAmbientTransport(bool ambient)
		{
			if (ambient) {
				const bool resetField = !f.cloudAmbientValid;
				if (resetField)
					state.Open(frame, kAmbientReset, 1);
				const std::uint32_t updateIndex = resetField ? 0u : f.cloudAmbientUpdateIndex;
				static constexpr std::uint32_t schedule[] = { 0, 1, 0, 2, 0, 3 };
				const std::uint32_t cascade = schedule[updateIndex % std::size(schedule)];
				const std::uint32_t iterations = resetField ? 1u : f.cloudAmbientIterations[cascade] + 1u;
				frame.marks.push_back([&f = f, resetField, updateIndex, cascade, iterations] {
					if (resetField)
						f.cloudAmbientIterations.fill(0);
					f.cloudAmbientIterations[cascade] = iterations;
					f.cloudAmbientUpdateIndex = updateIndex + 1u;
					f.cloudAmbientValid = true;
				});
				const std::uint32_t width = cascade == 0 ? PhysicalSky::kCloudAmbientVolumeWidth : PhysicalSky::kCloudAmbientVolumeWidth / 2;
				const std::uint32_t depth = width / 2;
				const PhysicalSky::CloudAmbientVolumeCB volume{
					.phase = a_frame.ambientPhase,
					.cascade = cascade,
					.width = width,
					.reset = resetField ? 1u : 0u,
					.iterations = iterations
				};
				Impl::Put(frame, kAmbientOffset, volume);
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

		void StageMainView()
		{
			const auto lowW = a_frame.lowW, lowH = a_frame.lowH;
			const auto voxelRect = f.cloudPlacement.Voxels().ScreenRect(c.bottomZ, lowW, lowH);
			const bool voxelVisible = !voxelRect.Empty() && !mapMenu;
			f.lightning.QuerySource();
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

				const auto stormRect = c.stormCount ? storms.ScreenRect(c.bottomZ, lowW, lowH, { c.lowCloudTraceBottomAltitude, c.lowCloudTraceTopAltitude }, c.cloudCurvatureRadius) :
				                                      Util::ScreenRect{};
				const bool stormVisible = !stormRect.Empty();
				Impl::Put(frame, kStormRectOffset, stormRect);
				if (stormVisible)
					state.Open(frame, kStormTiles, (lowW + 63u) / 64u, (lowH + 63u) / 64u);
				// With a storm in view the storm-free shader skips the storm's tiles.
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
					state.Open(frame, f.cloudPlacement.Voxels().Count() == 1 ? kVoxelViewSingle : kVoxelView, (lowW + 7u) / 8u, (lowH + 7u) / 8u);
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

		void StageCompositeAndCube()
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

		void FinishHistory()
		{
			frame.marks.push_back([&f = f, usedHistory = f.volMainHistoryValid && !mapMenu, wind = f.volWind, viewProj = Snapshot::FrameCamera::Main().GetCameraViewProj(),
									  camera = a_frame.camera, curvatureRadius = c.cloudCurvatureRadius, frameDim = mapMenu ? float2{} : a_frame.frameDim] {
				f.lightning.CloudFrameComplete(usedHistory);
				f.volMainHistoryValid = true;
				f.volHistoryWind = wind;
				f.cloudStormManager.Storms().CommitMotion();
				f.cloudPlacement.CommitMotion();
				f.volHistoryViewProj = viewProj;
				f.volHistoryCamera = camera;
				f.volHistoryCurvatureRadius = curvatureRadius;
				f.volHistoryFrameDim = frameDim;
				++f.volFrameIndex;
			});
		}
	};
}

void VolumetricCloudsPasses::Stage(PhysicalSky& a_feature, const Frame& a_frame)
{
	auto& f = a_feature;
	if (!impl || !a_frame.cloud)
		return;
	auto& state = *impl;
	state.pending.reset();
	CloudRegistrationKey key;
	// Without the frame's inputs the adopted registration goes on with its own.
	const bool gathered = CloudInputs::Gather(f, key.inputs);

	if (gathered) {
		key.mapSets = { f.localNdfManager.MapSet(), f.cloudStormManager.MapSet(), f.voxelCloudManager.MapSet() };
		f.cloudPlacement.Keep(f.localNdfManager, f.cloudStormManager, f.voxelCloudManager, key.mapSets);
		state.observed.Observe(key);
	}
	// Until then the targets keep the neutral values they were born with.
	if (!state.client.Adopted())
		return;

	auto& frame = state.pending.emplace();
	state.pendingFrame = RenderGraph::FrameClock::BeginFrame();
	CloudFrameStager stager{ state, frame, f, a_frame };

	// No light without a map or in the map menu, so the shader does not read another frame's.
	const auto& sun = Deferred::Sun();
	stager.PutLatch({ .light = sun.light, .lightCount = sun.map && !globals::state->isMapMenuOpen ? 1u : 0u });
	stager.StageShadowVolume();
	const bool ambient = stager.StageVoxelLightingAndSH();
	stager.StageBounds();
	stager.StageAmbientTransport(ambient);
	stager.StageMainView();
	stager.StageCompositeAndCube();
	stager.FinishHistory();
}
