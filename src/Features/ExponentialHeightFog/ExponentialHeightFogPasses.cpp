#include "ExponentialHeightFogPasses.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameClock.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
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
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "SceneDepth.h"
#include "Utils/Game.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/VersionedTexture.h>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.exp-height-fog";
	constexpr const char* kShaderDir = "ExponentialHeightFog/";
	// After IBL and Skylighting at the Prepass anchor. The graph orders the reads of their outputs anyway.
	constexpr std::int32_t kOrder = 300;

	using RenderGraph::AnchorPasses::Bind;

	// The frame's LATCH entries, plus the directional shadow light the upload pass copies into its buffer (t98).
	struct LatchData
	{
		ExponentialHeightFog::VolumetricFogCB fog;
		ExponentialHeightFog::EngineLocalShadows engineShadows;
		Deferred::DirectionalShadowLightData directionalShadow;
	};
	static_assert(offsetof(LatchData, engineShadows) % 16 == 0 && offsetof(LatchData, directionalShadow) % 16 == 0);

	/** @brief The client's key. The volumes' extents are not in it: they are versions. */
	struct FogKey
	{
		bool nearGroupReduce = false;
		bool farGroupReduce = false;
		// Whether the engine made the targets, which it does once.
		bool cascades = false;
		bool engineShadows = false;
		Bind depth;

		bool operator==(const FogKey&) const = default;
	};

	struct Programs
	{
		RenderGraph::Programs::Fixed<ComputeProgram> depth, depthGroupReduce, material, scattering, integration;
	};

	/** @brief Made once at Setup and shared by every registration. */
	struct Fixed
	{
		std::array<Programs, 2> programs;  // the near volume's, then the far volume's
		org::OwnedDescriptorBinding linearSampler, shadowSampler;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
	};

	enum class Step : std::uint8_t
	{
		Depth,
		Material,
		Scattering,
		Integration,
		Count
	};

	/** @brief The near volume's four steps, then the far volume's. The two history copies and the clear follow. */
	constexpr std::uint32_t GateEntry(bool a_far, Step a_step)
	{
		return (a_far ? static_cast<std::uint32_t>(Step::Count) : 0u) + static_cast<std::uint32_t>(a_step);
	}

	constexpr std::uint32_t kHistoryEntry = 2 * static_cast<std::uint32_t>(Step::Count);  // the near volume's, then the far volume's
	constexpr std::uint32_t kFarClearEntry = kHistoryEntry + 2;
	constexpr std::uint32_t kGateEntries = kFarClearEntry + 1;

	/** @brief Each is one texel while the volumes are off. None is aliased: a version's backing is placed when it is made. */
	struct VolumeTextures
	{
		RenderGraph::Frame::DeclaredTexture3D vBuffer, scattering, scatteringHistory, integrated;
		RenderGraph::Frame::DeclaredTexture2D conservativeDepth, conservativeDepthHistory;

		void Register(org::RenderGraph& a_graph) const
		{
			const auto all = [&](const auto&... a_textures) { (a_textures->Register(a_graph), ...); };
			all(vBuffer, scattering, scatteringHistory, integrated, conservativeDepth, conservativeDepthHistory);
		}

		/** @brief The adopted versions' extent, which all six share. */
		DirectX::XMUINT4 Size() const
		{
			const auto extent = RenderGraph::Frame::Revision::Adopted().Extent(integrated);
			return { extent[0], extent[1], extent[2], 0 };
		}

		/** @brief Whether a submitted run copied into the bound histories. */
		bool HistoryWritten() const
		{
			const auto& adopted = RenderGraph::Frame::Revision::Adopted();
			return adopted.Written(scatteringHistory) && adopted.Written(conservativeDepthHistory);
		}
	};

	/** @brief The versions a commit read, for its run's executed callback to mark written. Null: the run does not write it. */
	struct FogWrites
	{
		const void* integrated = nullptr;
		const void* scatteringHistory = nullptr;
		const void* depthHistory = nullptr;
	};

	std::array<std::uint32_t, 3> FogGroups(const DirectX::XMUINT4& a_size, Step a_step, bool a_groupReduce)
	{
		const std::uint32_t groupsX = (a_size.x + 7) / 8;
		const std::uint32_t groupsY = (a_size.y + 7) / 8;
		if (a_step == Step::Depth && a_groupReduce)
			return { a_size.x, a_size.y, 1 };
		return { groupsX, groupsY, a_step == Step::Depth || a_step == Step::Integration ? 1 : (a_size.z + 3) / 4 };
	}

	constexpr UINT kVolumeViews = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	RenderGraph::Programs::Fixed<ComputeProgram> QueueProgram(const char* a_source, const std::vector<std::string>& a_defines, std::uint32_t a_words)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		for (const auto& name : a_defines)
			defines.emplace_back(name, "");
		return RenderGraph::Programs::Queue("ExponentialHeightFog",
			ComputeProgram::Desc{ .source = std::string(kShaderDir) + a_source, .constantWords = a_words, .defines = RenderGraph::AnchorPasses::Defines(defines) });
	}

	void QueuePrograms(Programs& a_programs, bool a_far)
	{
		std::vector<std::string> volumeDefines;
		if (a_far)
			volumeDefines.emplace_back("VOLUMETRIC_FOG_FAR_GRID");
		auto scatteringDefines = volumeDefines;
		if (globals::features::lightLimitFix.loaded)
			scatteringDefines.emplace_back("LIGHT_LIMIT_FIX");
		if (globals::features::terrainShadows.loaded)
			scatteringDefines.emplace_back("TERRAIN_SHADOWS");
		if (globals::features::cloudShadows.loaded)
			scatteringDefines.emplace_back("CLOUD_SHADOWS");
		if (globals::features::physicalSky.loaded)
			scatteringDefines.emplace_back("PHYSICAL_SKY");
		auto groupDefines = volumeDefines;
		groupDefines.emplace_back("GROUP_REDUCE");

		a_programs.depth = QueueProgram("VolumetricFogConservativeDepthCS.hlsl", volumeDefines, SharedConstants::kWords + 4);
		a_programs.depthGroupReduce = QueueProgram("VolumetricFogConservativeDepthCS.hlsl", groupDefines, SharedConstants::kWords + 4);
		a_programs.material = QueueProgram("VolumetricFogMaterialCS.hlsl", volumeDefines, SharedConstants::kWords + 4);
		a_programs.scattering = QueueProgram("VolumetricFogLightScatteringCS.hlsl", scatteringDefines, SharedConstants::kWords + 28);
		a_programs.integration = QueueProgram("VolumetricFogIntegrationCS.hlsl", volumeDefines, SharedConstants::kWords + 5);
	}
}

struct ExponentialHeightFogPasses::Impl
{
	std::shared_ptr<const Fixed> fixed;
	// The near volume's, then the far volume's. A new extent is a new version, a new key a new client.
	std::array<VolumeTextures, 2> volumes;
	std::unique_ptr<GraphResources::StructuredBuffer> directionalShadowLights;
	RenderGraph::Frame::DeclaredClient declaredClient;
	std::array<RenderGraph::Frame::TemporalHistory, 2> histories;
	// By volume. The shared constants turn the volumetric fog on only once a run wrote the bound versions.
	std::optional<std::array<FogWrites, 2>> committedWrites;

	/** @brief Whether a submitted run wrote the bound versions of both integrated volumes. Render thread. */
	bool IntegratedWritten() const
	{
		const auto& adopted = RenderGraph::Frame::Revision::Adopted();
		return adopted.Written(volumes[0].integrated) && adopted.Written(volumes[1].integrated);
	}

	/** @brief After a submitted run. */
	void Executed()
	{
		const auto writes = std::exchange(committedWrites, std::nullopt);
		if (!writes)
			return;
		const bool before = IntegratedWritten();
		for (std::size_t i = 0; i < volumes.size(); ++i) {
			RenderGraph::Frame::NoteWritten(volumes[i].integrated, (*writes)[i].integrated);
			RenderGraph::Frame::NoteWritten(volumes[i].scatteringHistory, (*writes)[i].scatteringHistory);
			RenderGraph::Frame::NoteWritten(volumes[i].conservativeDepthHistory, (*writes)[i].depthHistory);
		}
		if (!before && IntegratedWritten())
			logger::info("[ORG] Exponential Height Fog: a run wrote the volumes at frame {}; DCLF reads them from the next Prepass",
				RenderGraph::FrameClock::BeginFrame());
	}

	/** @brief What VolumesWanted reads. */
	static RenderGraph::Frame::Dependencies VolumeDependencies()
	{
		const auto& fog = globals::features::exponentialHeightFog.settings;
		auto dependencies = RenderGraph::Frame::DependsOn(fog.enabled, fog.volumetricFogEnabled, fog.volumetricFogExtinctionScale, fog.fogDensity, fog.fogDensity2);
		for (const auto& dependency : ViewAtmospherePasses::Get().SharedVolumeDependencies())
			dependencies.push_back(dependency);
		return dependencies;
	}

	/** @brief Whether a revision's settings ask for the volumetric fog. */
	template <class Values>
	static bool FogWanted(const Values& a_values)
	{
		const auto& fog = globals::features::exponentialHeightFog.settings;
		return a_values.Get(fog.enabled) && a_values.Get(fog.volumetricFogEnabled) && a_values.Get(fog.volumetricFogExtinctionScale) > 0.0f &&
		       (a_values.Get(fog.fogDensity) > 0.0f || a_values.Get(fog.fogDensity2) > 0.0f);
	}

	/** @brief Whether the volumes exist: not while Atmosphere and Fog's shared volume replaces them. */
	static bool VolumesWanted(const RenderGraph::Frame::Inputs& a_in)
	{
		return FogWanted(a_in) && !ViewAtmospherePasses::Get().SharedVolumeAt(a_in);
	}

	void DeclareTextures()
	{
		using namespace RenderGraph::Frame;
		const auto& quality = globals::features::viewAtmosphere.settings;
		// While the volumes don't exist each is one texel. The ids stay published.
		const auto dependencies = DependsOn(Vars::DisplaySize(), quality.nearPixelSize, quality.nearSlices, quality.middlePixelSize, quality.middleSlices);
		// Atmosphere and Fog sets up first (the feature list's order), so its switch can be read here.
		if (ViewAtmospherePasses::Get().SharedVolumeDependencies().empty())
			RenderGraph::Fatal(ExponentialHeightFogPasses::kName, "Atmosphere and Fog must come before Exponential Height Fog in the feature list");
		const auto exists = ExistsWhen(VolumeDependencies(), &VolumesWanted);
		const auto sizeOf = [](const Inputs& a_in, bool a_far) {
			const auto& q = globals::features::viewAtmosphere.settings;
			const auto display = a_in.Get(Vars::DisplaySize());
			const auto sizes = ExponentialHeightFog::GridSizesFor(float2{ static_cast<float>(display.width), static_cast<float>(display.height) },
				a_in.Get(q.nearPixelSize), a_in.Get(q.nearSlices), a_in.Get(q.middlePixelSize), a_in.Get(q.middleSlices));
			return a_far ? sizes.farSize : sizes.nearSize;
		};
		for (const bool isFar : { false, true }) {
			auto& v = volumes[isFar];
			const auto volume = [&](const std::string& a_name, DXGI_FORMAT a_format, const GraphResources::Options& a_options) {
				return DeclareTexture3D(
					a_name, dependencies, [sizeOf, isFar, a_format](const Inputs& a_in) {
						const auto size = sizeOf(a_in, isFar);
						return CD3D11_TEXTURE3D_DESC(a_format, size.x, size.y, size.z, 1, kVolumeViews);
					},
					a_options, exists);
			};
			const auto depth = [&](const std::string& a_name, const GraphResources::Options& a_options) {
				return DeclareTexture2D(
					a_name, dependencies, [sizeOf, isFar](const Inputs& a_in) {
						const auto size = sizeOf(a_in, isFar);
						return CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, 1, kVolumeViews);
					},
					a_options, exists);
			};
			const std::string prefix = isFar ? "ExponentialHeightFog::Far" : "ExponentialHeightFog::";
			const GraphResources::Options own{ .lifetime = GraphResources::Lifetime::Persistent };
			const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History };
			// Published once and read by other features' passes, so never aliased. Born as no fog, for a reader before the first run
			// and while Atmosphere and Fog's shared volume replaces them.
			const GraphResources::Options published{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Value({ 0.0f, 0.0f, 0.0f, 1.0f }) };
			v.vBuffer = volume(prefix + "VBufferA", DXGI_FORMAT_R16G16B16A16_FLOAT, own);
			v.scattering = volume(prefix + "LightScattering", DXGI_FORMAT_R32G32B32A32_FLOAT, own);
			v.scatteringHistory = volume(prefix + "LightScatteringHistory", DXGI_FORMAT_R32G32B32A32_FLOAT, history);
			v.integrated = volume(std::string(isFar ? ExponentialHeightFogPasses::kFarIntegratedId : ExponentialHeightFogPasses::kNearIntegratedId),
				DXGI_FORMAT_R16G16B16A16_FLOAT, published);
			v.conservativeDepth = depth(prefix + "ConservativeDepth", own);
			v.conservativeDepthHistory = depth(prefix + "ConservativeDepthHistory", history);
			PublishedResources::Publish(*v.integrated);
		}
		CD3D11_BUFFER_DESC bufferDesc(sizeof(Deferred::DirectionalShadowLightData), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Deferred::DirectionalShadowLightData));
		directionalShadowLights = std::make_unique<GraphResources::StructuredBuffer>(bufferDesc, 1, "ExponentialHeightFog::DirectionalShadowLights",
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	}

	void DeclareClient()
	{
		using namespace RenderGraph::Frame;
		const auto& quality = globals::features::viewAtmosphere.settings;
		// No client while the shared volume replaces the volumes.
		auto dependencies = VolumeDependencies();
		for (const auto& dependency : DependsOn(quality.nearPixelSize, quality.middlePixelSize, Vars::ShadowCascades(), Vars::EngineShadowMap()))
			dependencies.push_back(dependency);
		declaredClient = RenderGraph::Frame::DeclareClient<FogKey>(
			kClientId, SceneDepth::PrepassDependencies(std::move(dependencies)),
			[](const Inputs& a_in) -> std::optional<FogKey> {
				if (!VolumesWanted(a_in))
					return std::nullopt;
				const auto& q = globals::features::viewAtmosphere.settings;
				const auto sizes = ExponentialHeightFog::GridSizesFor({ 1.0f, 1.0f }, a_in.Get(q.nearPixelSize), 16, a_in.Get(q.middlePixelSize), 16);
				return FogKey{ .nearGroupReduce = sizes.nearGroupReduce,
					.farGroupReduce = sizes.farGroupReduce,
					.cascades = a_in.Get(Vars::ShadowCascades()).size.width != 0,
					.engineShadows = a_in.Get(Vars::EngineShadowMap()).size.width != 0,
					.depth = SceneDepth::PrepassBind(a_in) };
			},
			[this](const FogKey& a_key, FrameAnchors::ClientDesc& a_client) { return MakeClient(a_key, a_client); });
	}

	void Commit(const FogKey& a_key)
	{
		auto& fog = globals::features::exponentialHeightFog;
		const auto& adopted = RenderGraph::Frame::Revision::Adopted();
		const bool temporal = Util::GetTemporal();
		const auto lights = ExponentialHeightFog::ReadLightInputs(true);
		const auto historyValid = [&](std::size_t a_volume) { return temporal && histories[a_volume].Valid() && volumes[a_volume].HistoryWritten(); };
		fixed->latch->WriteValue(RenderGraph::RunGate::Current(), 0,
			LatchData{ .fog = fog.BuildConstants({ .nearSize = volumes[0].Size(),
						   .farSize = volumes[1].Size(),
						   .lightFlags = lights.flags,
						   .temporal = temporal,
						   .historyValid = historyValid(0),
						   .historyValidFar = historyValid(1) }),
				.engineShadows = lights.engineShadows,
				.directionalShadow = Deferred::Sun().light });
		auto& writes = committedWrites.emplace();
		for (const bool isFar : { false, true }) {
			const auto& v = volumes[isFar];
			writes[isFar].integrated = adopted.Version(v.integrated);
			const bool runs = !isFar || fog.DepthsNow().HasFar();
			if (runs) {
				for (const Step step : { Step::Depth, Step::Material, Step::Scattering, Step::Integration }) {
					const auto groups = FogGroups(v.Size(), step, isFar ? a_key.farGroupReduce : a_key.nearGroupReduce);
					fixed->gate->OpenDispatch(GateEntry(isFar, step), groups[0], groups[1], groups[2]);
				}
			} else {
				fixed->gate->OpenDispatch(kFarClearEntry, 1);
			}
			if (runs && temporal) {
				fixed->gate->OpenDispatch(kHistoryEntry + isFar, 1);
				writes[isFar].scatteringHistory = adopted.Version(v.scatteringHistory);
				writes[isFar].depthHistory = adopted.Version(v.conservativeDepthHistory);
				FrameAnchors::AfterSubmit([this, isFar] { histories[isFar].Written(); });
			} else {
				histories[isFar].Clear();
			}
		}
	}

	bool MakeClient(const FogKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		namespace features = globals::features;
		using RenderGraph::AnchorPasses::Copy;
		using RenderGraph::AnchorPasses::Dispatch;
		using RenderGraph::AnchorPasses::TextureOf;
		constexpr auto kWholeArray = static_cast<std::uint32_t>(org::SRVViewType::Texture2DArrayFull);
		// Published for the session. The shaders ask the flags and the shared data whether an input holds anything yet.
		const auto when = [](bool a_loaded, std::string_view a_id, std::uint32_t a_variant = UINT32_MAX) { return a_loaded ? Bind::Published(a_id, a_variant) : Bind::Unused(); };
		const auto shadowMap = [](bool a_made, std::uint32_t a_target) {
			if (!a_made)
				return Bind::Unused();
			const auto map = FrameAnchors::EngineTexture(FrameAnchors::Depth(a_target));
			if (!map)
				RenderGraph::Fatal(ExponentialHeightFogPasses::kName, "a shadow map has no graph slot");
			return Bind::SrvArray(map);
		};
		RenderGraph::AnchorPasses::Builder passes(FrameAnchors::Anchor::Prepass, kClientId, kOrder, fixed->latch, fixed->gate);
		passes.Add("upload", FrameAnchors::PassKind::Copy, [this] {
			return RenderGraph::AnchorPasses::MakeLatchCopy(
				{ { directionalShadowLights->Graph(), offsetof(LatchData, directionalShadow), sizeof(Deferred::DirectionalShadowLightData) } }, fixed->latch);
		});
		for (const bool isFar : { false, true }) {
			const auto& v = volumes[isFar];
			const auto& programs = fixed->programs[isFar];
			const std::string prefix = isFar ? "far." : "near.";
			const auto fog = Bind::Latch(offsetof(LatchData, fog));
			// The far volume's shader leaves out local lights.
			const bool local = !isFar && features::lightLimitFix.loaded;
			const bool localShadows = local && LocalShadowsPasses::Get().IsActive();
			// Each list is its shader's resource list.
			passes.Add(Dispatch{
				.name = prefix + "depth",
				.program = ((isFar ? a_key.farGroupReduce : a_key.nearGroupReduce) ? programs.depthGroupReduce : programs.depth).Get(),
				.bindings = { Bind::Shared(), fog, Bind::Uav(*v.conservativeDepth), a_key.depth },
				.gate = GateEntry(isFar, Step::Depth),
			});
			passes.Add(Dispatch{
				.name = prefix + "material",
				.program = programs.material.Get(),
				.bindings = { Bind::Shared(), fog, Bind::Uav(*v.vBuffer), Bind::Unused() },
				.gate = GateEntry(isFar, Step::Material),
			});
			passes.Add(Dispatch{
				.name = prefix + "scattering",
				.program = programs.scattering.Get(),
				.bindings = {
					Bind::Shared(),
					fog,
					Bind::Handle(fixed->linearSampler.Index()),
					Bind::Handle(fixed->shadowSampler.Index()),
					Bind::Srv(*v.vBuffer),
					shadowMap(a_key.cascades, RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM),
					Bind::Srv(*v.scatteringHistory),
					Bind::Srv(*v.conservativeDepth),
					Bind::Srv(*v.conservativeDepthHistory),
					Bind::Uav(*v.scattering),
					Bind::Srv(*directionalShadowLights),
					Bind::Unused(),  // the scene depth
					when(features::ibl.loaded, IBLPasses::kEnvId),
					when(features::ibl.loaded, IBLPasses::kSkyId),
					when(features::skylighting.loaded, SkylightingPasses::kProbeArrayId),
					when(features::terrainShadows.loaded, TerrainShadowsPasses::kShadowHeightId),
					when(features::cloudShadows.loaded, CloudShadowsPasses::kOcclusionId),
					when(features::physicalSky.loaded, PhysicalSkyPasses::kTransmittanceLutId),
					when(features::physicalSky.loaded, VolumetricCloudsPasses::kShadowVolumeId),
					when(features::physicalSky.loaded, VolumetricCloudsPasses::kCloudShadowMeanId),
					when(local, LightCulling::kLightsId),
					when(local, LightCulling::kLightIndexListId),
					when(local, LightCulling::kLightGridId),
					when(localShadows, LocalShadowsPasses::kDataId),
					when(localShadows, LocalShadowsPasses::kCacheId, kWholeArray),
					shadowMap(local && a_key.engineShadows, ExponentialHeightFog::kEngineLocalShadowMaps),
					Bind::Latch(offsetof(LatchData, engineShadows)),
				},
				.gate = GateEntry(isFar, Step::Scattering),
			});
			passes.Add(Dispatch{
				.name = prefix + "integration",
				.program = programs.integration.Get(),
				.bindings = { Bind::Shared(), fog, Bind::Srv(*v.scattering), Bind::Uav(*v.integrated), Bind::Unused() },
				.gate = GateEntry(isFar, Step::Integration),
			});
			const auto keep = [&](const char* a_name, const auto& a_from, const auto& a_to) {
				passes.Add(Copy{ .name = prefix + a_name, .source = TextureOf(*a_from), .target = TextureOf(*a_to), .gate = kHistoryEntry + isFar, .depth = 0 });
			};
			keep("scattering-history", v.scattering, v.scatteringHistory);
			keep("depth-history", v.conservativeDepth, v.conservativeDepthHistory);
		}
		// No fog, on runs whose near volume reaches the end.
		passes.Add(RenderGraph::AnchorPasses::ClearOf("far.clear", *volumes[1].integrated, { 0.0f, 0.0f, 0.0f, 1.0f }, kFarClearEntry));
		a_client.id = kClientId;
		a_client.passes = passes.TakeOrFatal("Exponential Height Fog");
		a_client.registerResources = [this](org::RenderGraph& a_graph) {
			for (const auto& volume : volumes)
				volume.Register(a_graph);
			directionalShadowLights->Register(a_graph);
		};
		a_client.commit = [this, key = a_key](const FrameAnchors::Point&) { Commit(key); };
		a_client.executed = [this](const FrameAnchors::Point&) { Executed(); };
		a_client.active = [] { return ExponentialHeightFogPasses::Get().VolumesOn() && !globals::features::exponentialHeightFog.IsSuppressed(); };
		a_client.sharedConstants = true;
		const auto nearSize = volumes[0].Size();
		const auto farSize = volumes[1].Size();
		logger::info("[ORG] Exponential Height Fog: a client for the next revision (near volume now {}x{}x{}, far {}x{}x{})", nearSize.x, nearSize.y, nearSize.z,
			farSize.x, farSize.y, farSize.z);
		return true;
	}
};

ExponentialHeightFogPasses::ExponentialHeightFogPasses() = default;
ExponentialHeightFogPasses::~ExponentialHeightFogPasses() = default;

void ExponentialHeightFogPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto fixed = std::make_shared<Fixed>();
	QueuePrograms(fixed->programs[0], false);
	QueuePrograms(fixed->programs[1], true);
	fixed->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	fixed->shadowSampler = ShaderBindings::CreateSamplerFromD3D11(ExponentialHeightFog::ShadowSamplerDesc());
	fixed->latch = RenderGraph::MakeLatch("cs.exp-height-fog.latch", static_cast<std::uint32_t>(sizeof(LatchData)));
	fixed->gate = RenderGraph::RunGate::Create("cs.exp-height-fog.gate", kGateEntries);
	auto made = std::make_unique<Impl>();
	made->fixed = std::move(fixed);
	made->DeclareTextures();
	made->DeclareClient();
	impl = std::move(made);
	logger::info("[ORG] Exponential Height Fog: the volumetric fog runs on the render graph; its volumes and client follow the frame revisions");
}

bool ExponentialHeightFogPasses::VolumesOn() const
{
	return Impl::FogWanted(RenderGraph::Frame::Revision::Adopted()) && !ViewAtmospherePasses::Get().SharedVolumeActive();
}

bool ExponentialHeightFogPasses::Readable() const
{
	return IsActive() && VolumesOn() && impl->IntegratedWritten();
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> ExponentialHeightFogPasses::Slices() const
{
	if (!Readable())
		return std::nullopt;
	return std::pair{ impl->volumes[0].Size().z, impl->volumes[1].Size().z };
}
