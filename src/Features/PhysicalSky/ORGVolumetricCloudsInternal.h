#pragma once

// What ORGVolumetricClouds.cpp and ORGVolumetricCloudsPasses.cpp share: the handle table, the latch layout,
// the program and gate entry lists, the twins, the registration keys and the client state (Impl).
// The pass declarations live in their own file because they are long; the rest of the client stays in
// ORGVolumetricClouds.cpp. Include this only from those two files.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "Features/PhysicalSky/ORGCloudInputs.h"
#include "Features/PhysicalSky/ORGCloudMaps.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/FrameClock.h"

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

namespace ORGVolumetricCloudsDetail
{
	inline constexpr const char* kCloudsClientId = "cs.physical-sky.clouds";

	/** @brief The handle table's slots. */
	namespace PhysSkyCloudSlot
	{
		enum Value : std::uint32_t
		{
#define PHYSSKY_CLOUD_SLOT(N) N,
			PHYSSKY_CLOUD_TABLE(PHYSSKY_CLOUD_SLOT)
#undef PHYSSKY_CLOUD_SLOT
			Count
		};
	}
	using Slot = PhysSkyCloudSlot::Value;

	/**
	* @brief The AP shadow's latch, as ORGPhysicalSky.cpp's ShadowLatch (PhysicalSky/ApShadow.hlsli): the light's bytes as
	* D3D11's structured buffer holds them, the light count and the clear flag.
	*/
	struct CloudShadowLight
	{
		Deferred::DirectionalShadowLightData light{};
		std::uint32_t lightCount = 0;
		std::uint32_t clear = 0;
		std::uint32_t pad[2]{};
	};
	static_assert(sizeof(CloudShadowLight) == 368 && offsetof(CloudShadowLight, lightCount) == 352, "PhysicalSky/ApShadow.hlsli's latch layout");

	// The latch: every per-frame value the cloud programs read, at fixed offsets (multiples of 16).
	inline constexpr std::uint32_t kMaxLatchStorms = 16;
	inline constexpr std::uint32_t kMaxLatchWeights = 64;
	// The voxel lighting array holds 32 slices per placement, so D3D11 allows at most 64.
	inline constexpr std::uint32_t kMaxLatchVoxels = D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 32u;
	inline constexpr std::uint32_t kCloudOffset = 0;
	inline constexpr std::uint32_t kStormRectOffset = kCloudOffset + sizeof(PhysicalSky::VolumetricCloudCB);
	inline constexpr std::uint32_t kVoxelRectOffset = kStormRectOffset + 16;
	// Never written, so it reads zeros, as D3D11's unbound b3 does for the passes that leave it unbound.
	inline constexpr std::uint32_t kZeroRectOffset = kVoxelRectOffset + 16;
	inline constexpr std::uint32_t kAmbientOffset = kZeroRectOffset + 16;
	inline constexpr std::uint32_t kVoxelUpdateOffset = kAmbientOffset + sizeof(PhysicalSky::CloudAmbientVolumeCB);
	inline constexpr std::uint32_t kStampOffset = kVoxelUpdateOffset + 16;
	inline constexpr std::uint32_t kShadowLightOffset = kStampOffset + sizeof(org::RunReadback::Stamp);
	inline constexpr std::uint32_t kBoundaryOffset = kShadowLightOffset + sizeof(CloudShadowLight);
	inline constexpr std::uint32_t kSingleStormOffset = kBoundaryOffset + sizeof(PhysicalSky::CloudBoundaryCB);
	inline constexpr std::uint32_t kStormsOffset = kSingleStormOffset + sizeof(CloudStormData);
	inline constexpr std::uint32_t kWeightsOffset = kStormsOffset + kMaxLatchStorms * sizeof(CloudStormData);
	inline constexpr std::uint32_t kVoxelsOffset = kWeightsOffset + kMaxLatchWeights * sizeof(float4);
	inline constexpr std::uint32_t kSegmentsOffset = kVoxelsOffset + kMaxLatchVoxels * sizeof(VoxelCloudData);
	inline constexpr std::uint32_t kLatchBytes = kSegmentsOffset + SkyLightning::kMaxSegments * sizeof(SkyLightning::Segment);
	static_assert(sizeof(PhysicalSky::VolumetricCloudCB) == 1344 && sizeof(CloudStormData) == 1840 && sizeof(VoxelCloudData) == 96 &&
					  sizeof(SkyLightning::Segment) == 32 && sizeof(float4) == 16,
		"Volumetrics.cs.hlsl's latch strides");
	static_assert(kCloudOffset % org::ConstantViews::kAlignment == 0, "the cloud constants are read through a constant buffer view");
	// The storm and voxel rects are put as the shader's uint4 (left, top, right, bottom).
	static_assert(sizeof(Util::ScreenRect) == 16 && offsetof(Util::ScreenRect, bottom) == 12, "CloudDispatch's rect layout");
	static_assert(kStormRectOffset % 16 == 0 && kAmbientOffset % 16 == 0 && kShadowLightOffset % 16 == 0 && kBoundaryOffset % 16 == 0 &&
					  kSingleStormOffset % 16 == 0 && kStormsOffset % 16 == 0 && kWeightsOffset % 16 == 0 && kVoxelsOffset % 16 == 0 &&
					  kSegmentsOffset % 16 == 0,
		"latch regions start on 16-byte rows");

	/** @brief The Volumetrics.cs.hlsl programs, as CompileVolumetricShaders builds them. */
	enum class CloudProgram : std::uint32_t
	{
		HeightBounds,
		HeightBoundsReduce,
		AmbientSH,
		AmbientReduce,
		AmbientLighting,
		AmbientDensity,
		AmbientBoundary,
		AmbientSweep,
		AmbientSweepFar,
		AmbientProject,
		AmbientLayout,
		AmbientView,
		MainView,
		UpperSunDepth,
		UpperView,
		UpperTiles,
		UpperViewTiles,
		StormTiles,
		MainWithoutStorm,
		MainWeather,
		MainVolcanic,
		MainSingleVolcanic,
		CubeVolcanic,
		ShadowVolcanic,
		AmbientDensityVolcanic,
		VoxelView,
		VoxelViewSingle,
		VoxelLighting,
		CubeVoxel,
		ShadowVoxel,
		AmbientDensityVoxel,
		Filter,
		FilterWide,
		FilterWideFast,
		Reproject,
		ReprojectFast,
		CubeReproject,
		ShadowVolume,
		ShadowWeather,
		ShadowColumns,
		ShadowWeatherNoLocal,
		ShadowColumnsNoLocal,
		ShadowResample,
		ShadowMean,
		ShadowMeanWeather,
		ShadowMeanVolcanic,
		ShadowMeanVoxel,
		Cube,
		LightningQuery,
		LightningComposite,
		LightningCubeComposite,
		CubeUpper,
		Count
	};
	inline constexpr auto kCloudProgramCount = static_cast<std::size_t>(CloudProgram::Count);

	/** @brief The run gate's entries: every dispatch, draw, copy group and clear group the D3D11 passes may issue. */
	enum CloudEntry : std::uint32_t
	{
		kNeutral,  // the neutral clears of a fresh start or of ClearVolumetricToNeutral
		// The shadow volume pass.
		kShadowVoxel,
		kShadowColumns,
		kShadowWeather,
		// The same without the local weather code, while no local weather map is active.
		kShadowColumnsNoLocal,
		kShadowWeatherNoLocal,
		kShadowVolcanic,
		kShadowVolume,
		kShadowHistoryCopy,
		kShadowResample,
		kShadowMeanVoxel,
		kShadowMeanWeather,
		kShadowMeanVolcanic,
		kShadowMean,
		// The main view and cubemap pass.
		kVoxelLighting,
		kAmbientSH,
		kAmbientReduce,
		kAmbientLighting,
		kMiddleBounds,  // and the next kMiddleBoundsLevels - 1 entries, one per mip
		kUpperSunDepth = kMiddleBounds + PhysicalSky::kMiddleBoundsLevels,
		kHeightBounds,
		kHeightBoundsReduce,
		kAmbientReset,
		kAmbientBoundary,
		kAmbientDensityVoxel,
		kAmbientDensityVolcanic,
		kAmbientDensity,
		kAmbientSweep,
		kAmbientSweepFar,
		kAmbientProject,                                                                // and one more per cascade
		kAmbientSourceCopy = kAmbientProject + PhysicalSky::kCloudAmbientCascadeCount,  // the same
		kAmbientLayoutIn = kAmbientSourceCopy + PhysicalSky::kCloudAmbientCascadeCount,
		kAmbientLayout,
		kAmbientLayoutOut,
		kAmbientView,
		kLightningQuery,
		kBoundary,
		kStormTiles,
		kMainWeather,
		kMainWeatherTiles,
		kMainWithoutStorm,
		kMainWithoutStormTiles,
		kMainStorm,
		kMainVolcanic,
		kMainSingleVolcanic,
		kVoxelView,
		kVoxelViewSingle,
		kVoxelCopy,
		kUpperTiles,
		kUpperViewTiles,
		kUpperView,
		kUpperCopy,
		// Two entries each, one per slot of the screen histories (FollowsHistory).
		kReproject,
		kReprojectFast = kReproject + 2,
		kFilter = kReprojectFast + 2,
		kFilterWide = kFilter + 2,
		kFilterWideFast = kFilterWide + 2,
		kFilterCopy = kFilterWideFast + 2,
		kMapMenuClear = kFilterCopy + 2,
		kLightningComposite = kMapMenuClear + 2,
		kCubeVoxel = kLightningComposite + 2,
		kCubeVolcanic,
		kCube,
		kCubeUpper,  // after whichever trace ran
		kCubeReproject,
		kLightningCube,
		kHistories,
		kEntryCount
	};

	/** @brief Whether an entry has one pass per slot of the screen histories: a run opens the slot it writes. */
	constexpr bool FollowsHistory(std::uint32_t a_entry) { return a_entry >= kReproject && a_entry < kCubeVoxel; }

	/** @brief The trace's extent for a render extent: one texel of four, rounded up. The half-resolution trace uses a part of it. */
	constexpr std::uint32_t TraceExtent(std::uint32_t a_render) { return (a_render + 3u) / 4u; }

	/** @brief A full-resolution target: its declared twin and the feature's D3D11 wrapper, which follows the bound version. */
	struct CloudScreenTarget
	{
		RenderGraph::Frame::DeclaredTexture2D twin;
		GraphResources::D3D11Wrapper<::Texture2D> wrapper;  // the object is owned by the feature's member
		bool lightning = false;                             // exists around strikes only, so its versions say nothing about the clouds
	};

	/** @brief The 2D and 3D twins, their wrappers' registrations, and each twin by the feature's wrapper object. Render thread. */
	struct CloudTwins
	{
		std::map<std::string, std::unique_ptr<GraphResources::Texture2D>> textures2D;
		std::map<std::string, std::unique_ptr<GraphResources::Texture3D>> textures3D;
		std::map<std::string, GraphResources::D3D11Wrapper<::Texture2D>> wrappers2D;
		std::map<std::string, GraphResources::D3D11Wrapper<::Texture3D>> wrappers3D;
		std::map<std::string, CloudScreenTarget> screens;
		std::map<std::string, CloudScreenTarget> traces;  // the trace's targets (TraceExtent) and their tiles
		// The wrapper object stays the same across versions, so it names its twin for the session.
		std::map<const void*, const GraphResources::Resource*> byWrapper;
		std::uint64_t generation = 0;  // bumped by every new twin, which registers the client again
	};

	/** @brief The session's twins. One instance, defined in ORGVolumetricClouds.cpp. Render thread. */
	CloudTwins& Twins();

	/** @brief What a registration is made from. A change registers the client again. */
	struct CloudRegistrationKey
	{
		ORGCloudInputs::Inputs inputs;
		FrameAnchors::Texture shadowMap;  // null when the frame has no directional shadow map
		std::string terrain;              // Terrain Shadows' published heights, empty for none
		std::string cloudLayer;           // Cloud Shadows' last layer, published, empty for none
		std::uint64_t twins = 0;

		bool operator==(const CloudRegistrationKey&) const = default;
	};

	/**
	* @brief What the last Stage found that is not a frame variable: the registration key without its shadow map, and
	* the shadow map as an engine depth target or another view. The client's key imports the shadow map from it.
	*/
	struct CloudSeen
	{
		CloudRegistrationKey key;                               // shadowMap left empty
		std::uint32_t shadowDepth = UINT32_MAX;                 // the engine depth target, UINT32_MAX for none
		winrt::com_ptr<ID3D11ShaderResourceView> shadowOther;  // a view that is no engine target

		bool operator==(const CloudSeen& a_other) const
		{
			return key == a_other.key && shadowDepth == a_other.shadowDepth && shadowOther.get() == a_other.shadowOther.get();
		}

		/** @brief The registration key, with the shadow map imported. The engine depth's slot never changes. */
		CloudRegistrationKey Resolved() const
		{
			auto resolved = key;
			if (shadowDepth != UINT32_MAX)
				resolved.shadowMap = FrameAnchors::EngineTexture(FrameAnchors::Depth(shadowDepth));
			else if (shadowOther)
				resolved.shadowMap = FrameAnchors::ImportDepthView("cs.physical-sky.clouds.directional-shadow-map", shadowOther.get());
			return resolved;
		}
	};

	/**
	* @brief What the last shadow volume march was made from, as PhysicalSky::ShadowVolumeKey with the march's gate entry in place
	* of its shader. A change means the kept raw volume is for another place or direction.
	*/
	struct ShadowVolumeKey
	{
		std::int64_t cellX = INT64_MIN;
		std::int64_t cellY = INT64_MIN;
		std::uint32_t axis = UINT32_MAX;
		float bottom = 0.f;
		float top = 0.f;
		float range = 0.f;
		std::uint32_t entry = UINT32_MAX;

		bool operator==(const ShadowVolumeKey&) const = default;
	};

	/** @brief The client's key: what the last Stage found, and the screen targets' extent the copies bake in. */
	struct CloudClientKey
	{
		CloudRegistrationKey observed;
		std::array<std::uint32_t, 2> screen{};

		bool operator==(const CloudClientKey&) const = default;
	};

	/** @brief The handle table as D3D11's bindings stand at one point of the passes: each slot's entry, or the null descriptor. */
	class CloudTable
	{
	public:
		using Bind = RenderGraph::AnchorPasses::Bind;

		explicit CloudTable(Bind a_null) :
			null(a_null) { entries.fill(a_null); }

		void Set(Slot a_slot, Bind a_bind) { entries[a_slot] = std::move(a_bind); }
		void Reset(Slot a_slot) { entries[a_slot] = null; }

		/**
		* @brief The table for one dispatch writing a_outputs. A read of a resource the dispatch writes is left out, as D3D11
		* unbinds an SRV whose resource is bound as a UAV.
		*/
		std::vector<Bind> With(std::initializer_list<std::pair<Slot, Bind>> a_outputs) const
		{
			std::vector<Bind> table(entries.begin(), entries.end());
			for (const auto& [slot, bind] : a_outputs)
				table[slot] = bind;
			for (auto& bind : table) {
				if (bind.kind != Bind::Kind::Srv)
					continue;
				const bool written = std::ranges::any_of(a_outputs, [&](const auto& a_output) {
					const auto& output = a_output.second;
					return (bind.resource && bind.resource == output.resource) || (bind.slot && bind.slot == output.slot);
				});
				if (written)
					bind = null;
			}
			return table;
		}

	private:
		Bind null;
		std::array<Bind, Slot::Count> entries;
	};
}

// Both including files use these names unqualified, as when they were file-local.
using namespace ORGVolumetricCloudsDetail;

struct ORGVolumetricClouds::Impl
{
	// Queued at setup.
	std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kCloudProgramCount> programs;
	RenderGraph::Programs::Fixed<ComputeProgram> middleBounds, middleBoundsReduce;
	RenderGraph::Programs::Fixed<RasterProgram> boundary;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::shared_ptr<org::LatchBlock> latch;
	org::OwnedDescriptorBinding tileable;
	std::shared_ptr<org::RunReadback> readback;
	std::unique_ptr<GraphResources::StructuredBuffer> candidates;
	std::unique_ptr<GraphResources::StructuredBuffer> reflectionLower;  // the cube trace's low layer, read by the upper pass

	// The null descriptor, for what D3D11 leaves unbound: it reads zero, as an unbound register does.
	std::uint32_t nullIndex = DCLF::GpuTextures::kInvalid;
	std::shared_ptr<const void> nullOwner;
	// SampTr and SampSv, ORGPhysicalSky's.
	std::uint32_t samplerTr = ORGPhysicalSky::kNoSampler, samplerSv = ORGPhysicalSky::kNoSampler;
	std::shared_ptr<const void> samplerTrOwner, samplerSvOwner;

	// The declared client, and what its key adds: the inputs the last Stage found. A change is an event, and the next revision
	// registers the client for it. Each registration keeps its key. While the adopted revision holds one (Adopted()), the frame
	// renders the clouds.
	RenderGraph::Frame::DeclaredClientOf<const CloudClientKey> client;
	RenderGraph::Frame::Observed<CloudSeen> observed{ "PhysicalSky.Clouds" };

	// Render thread. Staged by Stage, taken by the next commit.
	struct Pending
	{
		std::vector<std::byte> latch = std::vector<std::byte>(kLatchBytes);
		std::vector<std::pair<std::uint32_t, std::array<std::uint32_t, 3>>> dispatches;
		bool boundary = false;
		bool query = false;
		// The shadow volume march. Commit opens it every other run, or whenever the key changed or the history restarted.
		std::optional<std::pair<std::uint32_t, std::array<std::uint32_t, 3>>> shadowMarch;
		ShadowVolumeKey shadowKey;
		float3 shadowIncrement{};  // the march's step in voxels
		bool shadowRebuild = false;
	};
	std::optional<Pending> pending;
	std::uint64_t pendingFrame = UINT64_MAX;  // the render frame (FrameClock) Stage staged pending for
	// The next commit opens the neutral clears (ClearVolumetricToNeutral, a declared reset). On at first: the feature asks for
	// them at setup (EnsureVolumetricScreenResources), before Setup makes this. The plain twins get their first contents so.
	bool neutral = true;
	bool neutralCommitted = false;  // a commit opened them, and its run has not executed yet
	// The screen histories are two sets of targets. A run writes the current slot and reads the other, which the last run wrote.
	std::uint32_t slot = 0;
	bool slotCommitted = false;     // a commit wrote the current slot, and its run has not executed yet
	std::uint32_t writtenSlot = 0;  // the slot the last commit wrote
	// The screen targets' versions the last commit read, in Twins().screens' order. Its run's executed callback marks them written.
	std::vector<const void*> committedScreens;
	std::optional<std::uint32_t> queryStamp;  // the stamp of the run that last dispatched the lightning query
	std::uint64_t middleCommits = 0;          // the middle weather map's updates committed when the bounds were last asked for
	std::uint64_t ndfCommits = 0;             // the same for the NDF maps and the noise LUTs the height bounds read
	FrameAnchors::Texture voxelLightingTarget;  // the voxel lighting cache the adopted registration binds, when PlanLighting last ran
	ShadowVolumeKey shadowKey;                  // what the raw shadow volume was last marched from
	float3 shadowIncrement{};                   // and the step it marched with, from which the resample takes its sub-voxel offsets
	bool shadowMarchedLastRun = false;

	void Open(Pending& a_pending, std::uint32_t a_entry, std::uint32_t a_x, std::uint32_t a_y = 1, std::uint32_t a_z = 1)
	{
		a_pending.dispatches.push_back({ a_entry, { a_x, a_y, a_z } });
	}

	template <class T>
	static void Put(Pending& a_pending, std::uint32_t a_offset, const T& a_value)
	{
		std::memcpy(a_pending.latch.data() + a_offset, &a_value, sizeof(T));
	}

	/** @brief Whether this frame staged work: a frame that did not stage leaves the clouds as they are. */
	bool Active() const { return pending.has_value() && pendingFrame == RenderGraph::FrameClock::BeginFrame(); }

	void Commit()
	{
		if (!Active()) {
			pending.reset();
			return;
		}
		auto& frame = *pending;
		const auto run = RenderGraph::RunGate::Current();
		const org::RunReadback::Stamp stamp{ .value = readback->Commit(run) };
		Put(frame, kStampOffset, stamp);
		latch->Write(run, 0, std::span<const std::byte>(frame.latch));
		if (neutral) {
			gate->OpenDispatch(kNeutral, 1);
			neutralCommitted = true;
		}
		// Half-rate march. The resample blends the kept raw volume in slowly, so reusing it for one run is invisible.
		if (frame.shadowMarch) {
			const float3 drift = frame.shadowIncrement - shadowIncrement;
			const float maxDrift = std::max({ std::abs(drift.x), std::abs(drift.y), std::abs(drift.z) }) * PhysicalSky::kShadowVolW;
			const bool march = neutral || frame.shadowRebuild || frame.shadowKey != shadowKey || maxDrift > PhysicalSky::kShadowVolumeMaxDriftVoxels ||
			                   !shadowMarchedLastRun;
			shadowMarchedLastRun = march;
			if (march) {
				const auto& [entry, groups] = *frame.shadowMarch;
				gate->OpenDispatch(entry, groups[0], groups[1], groups[2]);
				shadowKey = frame.shadowKey;
				shadowIncrement = frame.shadowIncrement;
			}
		}
		// The bound screen versions this run writes. OutputsWritten reads them once it was submitted.
		const auto& adopted = RenderGraph::Frame::Revision::Adopted();
		committedScreens.clear();
		for (const auto& [_, screen] : Twins().screens)
			committedScreens.push_back(adopted.Version(screen.twin));
		for (const auto& [entry, groups] : frame.dispatches)
			gate->OpenDispatch(entry + (FollowsHistory(entry) ? slot : 0u), groups[0], groups[1], groups[2]);
		writtenSlot = slot;
		slotCommitted = true;
		if (frame.boundary)
			gate->OpenDraw(kBoundary, PhysicalSky::kCloudBoundaryCells * PhysicalSky::kCloudBoundaryCells * 6u, 2);
		if (frame.query)
			queryStamp = stamp.value;
		pending.reset();
	}

	void Executed()
	{
		readback->Executed();
		if (std::exchange(neutralCommitted, false))
			neutral = false;
		if (std::exchange(slotCommitted, false))
			slot ^= 1u;
		std::size_t i = 0;
		for (const auto& [_, screen] : Twins().screens) {
			if (i < committedScreens.size() && committedScreens[i])
				RenderGraph::Frame::NoteWritten(screen.twin, committedScreens[i]);
			++i;
		}
		committedScreens.clear();
	}

	/** @brief The null descriptor and ORGPhysicalSky's samplers. False, logged, when a sampler is missing. */
	bool MakeHandles()
	{
		if (nullIndex == DCLF::GpuTextures::kInvalid) {
			auto binding = DCLF::GpuTextures::Get().NullBinding();
			if (!binding)
				Fatal("the null descriptor could not be made");
			nullIndex = binding.index;
			nullOwner = std::move(binding.owner);
		}
		auto& sky = ORGPhysicalSky::Get();
		samplerTr = sky.SamplerIndex(ORGPhysicalSky::Sampler::Transmittance, &samplerTrOwner);
		samplerSv = sky.SamplerIndex(ORGPhysicalSky::Sampler::SkyView, &samplerSvOwner);
		if (samplerTr == ORGPhysicalSky::kNoSampler || samplerSv == ORGPhysicalSky::kNoSampler) {
			logger::error("[ORG] Physical Sky clouds: the LUTs are not on the render graph (no samplers)");
			return false;
		}
		return true;
	}

	/** @brief The client's registration for a key, when a revision starts. False, logged, when it cannot be made (fatal). */
	bool Make(const PhysicalSky& a_feature, const CloudClientKey& a_key, const std::shared_ptr<Impl>& a_self, FrameAnchors::ClientDesc& a_client);
};
