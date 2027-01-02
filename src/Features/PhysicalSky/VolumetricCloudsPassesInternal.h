#pragma once

// Shared by VolumetricCloudsPasses.cpp and VolumetricCloudsPassesBuild.cpp only.

#include "Features/PhysicalSky/VolumetricCloudsPasses.h"

#include "Features/PhysicalSky/CloudInputs.h"
#include "RenderGraph/FrameClock.h"

#include "Buffer.h"
#include "Deferred.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RunGate.h"
#include <Render/RunReadback.h>
#include <Render/Runtime/NullViews.h>

// The handle table's names, in the shader's order.
#include "../../../features/Physical Sky/Shaders/PhysicalSky/CloudTableList.hlsli"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace VolumetricCloudsPassesDetail
{
	inline constexpr const char* kCloudsClientId = "cs.physical-sky.clouds";

	namespace PhysSkyCloudSlot
	{
		enum Value : std::uint32_t
		{
#define PHYSSKY_CLOUD_SLOT(D, N) N,
			PHYSSKY_CLOUD_TABLE(PHYSSKY_CLOUD_SLOT)
#undef PHYSSKY_CLOUD_SLOT
			Count
		};
	}
	using Slot = PhysSkyCloudSlot::Value;

	// The latch of the cloud programs' per-frame values. Offsets are multiples of 16.
	inline constexpr std::uint32_t kMaxLatchStorms = CloudStormSet::kMaxStorms;
	inline constexpr std::uint32_t kMaxLatchWeights = 64;
	// The voxel lighting array holds 32 slices per placement, so the largest texture array holds 64 placements.
	inline constexpr std::uint32_t kMaxLatchVoxels = D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 32u;
	inline constexpr std::uint32_t kCloudOffset = 0;
	inline constexpr std::uint32_t kStormRectOffset = kCloudOffset + sizeof(PhysicalSky::VolumetricCloudCB);
	inline constexpr std::uint32_t kVoxelRectOffset = kStormRectOffset + 16;
	// Never written: the zero rect of the passes that use none.
	inline constexpr std::uint32_t kZeroRectOffset = kVoxelRectOffset + 16;
	inline constexpr std::uint32_t kAmbientOffset = kZeroRectOffset + 16;
	inline constexpr std::uint32_t kVoxelUpdateOffset = kAmbientOffset + sizeof(PhysicalSky::CloudAmbientVolumeCB);
	inline constexpr std::uint32_t kShadowLightOffset = kVoxelUpdateOffset + 16;
	inline constexpr std::uint32_t kBoundaryOffset = kShadowLightOffset + sizeof(PhysicalSkyPasses::ShadowLatch);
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

	// The Volumetrics.cs.hlsl programs (CloudProgramDescs).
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

	// Programs that read the handle table as a constant buffer (CLOUD_CONSTANT_TABLE), which is faster for full-screen passes on
	// NVIDIA's D3D12 driver. CirrusDensity needs the raw table.
	constexpr bool ReadsConstantTable(CloudProgram a_program)
	{
		return a_program >= CloudProgram::Filter && a_program <= CloudProgram::ReprojectFast;
	}

	// The run gate's entries, one for each dispatch, draw, copy group or clear group a frame may take.
	enum CloudEntry : std::uint32_t
	{
		kShadowVoxel,
		kShadowColumns,
		kShadowWeather,
		// Without the local weather code, while no local weather map is active.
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
		kAmbientProject,                                                                // one per cascade
		kAmbientSourceCopy = kAmbientProject + PhysicalSky::kCloudAmbientCascadeCount,  // one per cascade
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
		// Two entries each, one per slot of the screen histories.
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

	constexpr bool FollowsHistory(std::uint32_t a_entry) { return a_entry >= kReproject && a_entry < kCubeVoxel; }

	// One trace texel per four render texels, rounded up. The half-resolution trace uses a part of it.
	constexpr std::uint32_t TraceExtent(std::uint32_t a_render) { return (a_render + 3u) / 4u; }

	struct CloudScreenTarget
	{
		RenderGraph::Frame::DeclaredTexture2D twin;
		bool lightning = false;  // exists around strikes only, so its versions say nothing about the clouds
	};

	// The cloud textures, made once at setup and kept for the session, as the feature's members point at them. Render thread.
	struct CloudTwins
	{
		std::vector<RenderGraph::Frame::DeclaredTexture2D> textures2D;
		std::vector<RenderGraph::Frame::DeclaredTexture3D> textures3D;
		std::vector<CloudScreenTarget> screens;
	};

	CloudTwins& Twins();

	// What the last Stage found for the registration.
	struct CloudRegistrationKey
	{
		CloudInputs::Inputs inputs;
		CloudMapSets mapSets;  // the placements the maps are for (CloudPlacement)

		bool operator==(const CloudRegistrationKey&) const = default;
	};

	// What the raw shadow volume was marched from. A change means it is for another place or direction.
	struct ShadowVolumeKey
	{
		std::int64_t cellX = INT64_MIN;  // CloudShadowVolume::GridCenter's cell: the camera snapped to whole voxels
		std::int64_t cellY = INT64_MIN;
		std::uint32_t axis = UINT32_MAX;  // the march axis: the sun direction's dominant component in voxel units
		float bottom = 0.f;
		float top = 0.f;
		float range = 0.f;
		std::uint32_t entry = UINT32_MAX;  // names the march's program

		bool operator==(const ShadowVolumeKey&) const = default;
	};

	struct VoxelLightingMaps
	{
		FrameAnchors::Texture lighting;
		std::array<FrameAnchors::Texture, 8> modeling;
		std::array<FrameAnchors::Texture, 8> distance;

		bool operator==(const VoxelLightingMaps&) const = default;
	};

	// The screen extent is baked into the copies.
	struct CloudClientKey
	{
		CloudRegistrationKey observed;
		bool cascades = false;  // the engine made its cascade shadow map
		std::array<std::uint32_t, 2> screen{};

		bool operator==(const CloudClientKey&) const = default;
	};

	// The dimension each slot is declared with. A slot without one is set wherever it is read, so its null does not matter.
	inline constexpr std::array kNullKinds = [] {
		using enum org::runtime::NullViewKind;
		constexpr auto Other = Texture2D;
#define PHYSSKY_CLOUD_SLOT(D, N) D,
		return std::array{ PHYSSKY_CLOUD_TABLE(PHYSSKY_CLOUD_SLOT) };
#undef PHYSSKY_CLOUD_SLOT
	}();
	static_assert(kNullKinds.size() == Slot::Count);

	// Heap indices by NullViewKind.
	using CloudNulls = std::array<std::uint32_t, static_cast<std::size_t>(org::runtime::NullViewKind::TextureCube) + 1>;

	// The handle table at one point of the passes. An unset slot holds the null descriptor of its dimension.
	class CloudTable
	{
	public:
		using Bind = RenderGraph::AnchorPasses::Bind;

		explicit CloudTable(const CloudNulls& a_nulls) :
			nulls(a_nulls)
		{
			for (std::uint32_t i = 0; i < Slot::Count; ++i)
				Reset(static_cast<Slot>(i));
		}

		// The null texture (nulls' first) becomes the null of the slot's dimension.
		void Set(Slot a_slot, Bind a_bind)
		{
			if (a_bind.kind == Bind::Kind::Handle && a_bind.value == nulls.front())
				Reset(a_slot);
			else
				entries[a_slot] = std::move(a_bind);
		}
		void Reset(Slot a_slot) { entries[a_slot] = NullOf(a_slot); }

		// The table for a dispatch that writes a_outputs. Slots that read a written resource are left out, as a pass cannot do both.
		std::vector<Bind> With(std::initializer_list<std::pair<Slot, Bind>> a_outputs) const
		{
			std::vector<Bind> table(entries.begin(), entries.end());
			for (const auto& [slot, bind] : a_outputs)
				table[slot] = bind;
			for (std::uint32_t i = 0; i < Slot::Count; ++i) {
				auto& bind = table[i];
				if (bind.kind != Bind::Kind::Srv)
					continue;
				const bool written = std::ranges::any_of(a_outputs, [&](const auto& a_output) {
					return bind.resource && bind.resource == a_output.second.resource;
				});
				if (written)
					bind = NullOf(static_cast<Slot>(i));
			}
			return table;
		}

	private:
		Bind NullOf(Slot a_slot) const { return Bind::Handle(nulls[static_cast<std::size_t>(kNullKinds[a_slot])]); }

		CloudNulls nulls;
		std::array<Bind, Slot::Count> entries;
	};
}

using namespace VolumetricCloudsPassesDetail;

struct VolumetricCloudsPasses::Impl
{
	std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kCloudProgramCount> programs;
	RenderGraph::Programs::Fixed<ComputeProgram> middleBounds, middleBoundsReduce;
	RenderGraph::Programs::Fixed<RasterProgram> boundary;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::shared_ptr<org::LatchBlock> latch;
	org::OwnedDescriptorBinding tileable;
	std::shared_ptr<org::RunReadback> readback;
	std::unique_ptr<GraphResources::StructuredBuffer> candidates;
	std::unique_ptr<GraphResources::StructuredBuffer> reflectionLower;  // the cube trace's low layer, read by the upper pass

	// Clouds are drawn while the adopted revision holds a registration.
	RenderGraph::Frame::DeclaredClientOf<const CloudClientKey> client;
	RenderGraph::Frame::Observed<CloudRegistrationKey> observed{ "PhysicalSky.Clouds" };

	// Staged by Stage, taken by the next commit.
	struct Pending
	{
		std::vector<std::byte> latch = std::vector<std::byte>(kLatchBytes);
		std::vector<std::pair<std::uint32_t, std::array<std::uint32_t, 3>>> dispatches;
		bool boundary = false;
		bool query = false;
		// Commit marches every other run, or when the key changed or the history restarted.
		std::optional<std::pair<std::uint32_t, std::array<std::uint32_t, 3>>> shadowMarch;
		ShadowVolumeKey shadowKey;
		float3 shadowIncrement{};  // the march's step in voxels
		bool shadowRebuild = false;
		// What this run makes true for the next ones. Executed calls them: a staged or committed run can be dropped.
		std::vector<std::function<void()>> marks;
	};
	// What the last commit did, for Executed. A dropped run's is replaced by the next commit's.
	struct Committed
	{
		// The screen targets' versions it read, in Twins().screens' order. Executed marks them written.
		std::vector<const void*> screens;
		std::vector<std::function<void()>> marks;
	};
	std::optional<Pending> pending;
	std::optional<Committed> committed;
	std::uint64_t pendingFrame = UINT64_MAX;  // the FrameClock frame that staged pending
	// The screen histories are two sets: a run writes the current slot and reads the other.
	std::uint32_t slot = 0;
	std::uint32_t writtenSlot = 0;            // by the last commit
	std::optional<std::uint32_t> queryStamp;  // of the last lightning query, once submitted
	VoxelLightingMaps voxelLightingMaps;      // what the last PlanLighting saw bound
	ShadowVolumeKey shadowKey;                // what the raw shadow volume was last marched from
	float3 shadowIncrement{};                 // and its step, from which the resample takes its sub-voxel offsets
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

	bool Active() const { return pending.has_value() && pendingFrame == RenderGraph::FrameClock::BeginFrame(); }

	void Commit()
	{
		committed.reset();
		if (!Active()) {
			pending.reset();
			return;
		}
		auto& frame = *pending;
		auto& done = committed.emplace();
		const auto run = RenderGraph::RunGate::Current();
		const std::uint32_t stamp = readback->Commit(run);
		latch->Write(run, 0, std::span<const std::byte>(frame.latch));
		// Half-rate march. The resample blends the kept raw volume in slowly, so reusing it for one run is invisible.
		if (frame.shadowMarch) {
			const float3 drift = frame.shadowIncrement - shadowIncrement;
			const float maxDrift = std::max({ std::abs(drift.x), std::abs(drift.y), std::abs(drift.z) }) * PhysicalSky::kShadowVolW;
			const bool march = frame.shadowRebuild || frame.shadowKey != shadowKey || maxDrift > PhysicalSky::kShadowVolumeMaxDriftVoxels ||
			                   !shadowMarchedLastRun;
			if (march) {
				const auto& [entry, groups] = *frame.shadowMarch;
				gate->OpenDispatch(entry, groups[0], groups[1], groups[2]);
			}
			frame.marks.push_back([this, march, key = frame.shadowKey, increment = frame.shadowIncrement] {
				shadowMarchedLastRun = march;
				if (march) {
					shadowKey = key;
					shadowIncrement = increment;
				}
			});
		}
		const auto& adopted = RenderGraph::Frame::Revision::Adopted();
		for (const auto& screen : Twins().screens)
			done.screens.push_back(adopted.Version(screen.twin));
		for (const auto& [entry, groups] : frame.dispatches)
			gate->OpenDispatch(entry + (FollowsHistory(entry) ? slot : 0u), groups[0], groups[1], groups[2]);
		writtenSlot = slot;
		if (frame.boundary)
			gate->OpenDraw(kBoundary, PhysicalSky::kCloudBoundaryCells * PhysicalSky::kCloudBoundaryCells * 6u, 2);
		if (frame.query)
			frame.marks.push_back([this, stamp] { queryStamp = stamp; });
		done.marks = std::move(frame.marks);
		pending.reset();
	}

	void Executed()
	{
		readback->Executed();
		const auto done = std::exchange(committed, std::nullopt);
		if (!done)
			return;
		slot ^= 1u;
		std::size_t i = 0;
		for (const auto& screen : Twins().screens) {
			if (i < done->screens.size() && done->screens[i])
				RenderGraph::Frame::NoteWritten(screen.twin, done->screens[i]);
			++i;
		}
		for (const auto& mark : done->marks)
			mark();
	}

	void Make(const PhysicalSky& a_feature, const CloudClientKey& a_key, const std::shared_ptr<Impl>& a_self, FrameAnchors::ClientDesc& a_client);
};
