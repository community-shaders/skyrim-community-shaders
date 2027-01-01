#pragma once

#include "RenderGraph/BufferRef.h"

// Capacities and GPU layouts for the DCLF draws. The culling's layouts are shared with the shaders in BuildDrawsLayout.hlsli.
// Features include this header directly, so it must stay self-contained.

#include "SceneRenderer/Scene/Model/Records.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "../../../../package/Shaders/SceneRenderer/SharedLayout.hlsli"

namespace SceneRenderer::Draws
{
#include "../../../../package/Shaders/SceneRenderer/BuildDrawsLayout.hlsli"

	static_assert(sizeof(DrawInput) == 64 && sizeof(GeometryDraw) == 48 && sizeof(ShadowBuildView) == 24 && sizeof(GpuPyramidCamera) == 80);
	static_assert(sizeof(BuildDrawsConstants) == 104);  // Vulkan's least maxPushConstantsSize is 128
	static_assert(sizeof(BuildDrawsLatch) == 384 && sizeof(BuildDrawsLatch) % 16 == 0, "latches follow each other in a block");
	// Members that DXC would move if they were not at a multiple of their size.
	static_assert(offsetof(BuildDrawsLatch, viewProj) % 16 == 0 && offsetof(BuildDrawsLatch, cullPlanes) % 16 == 0 && offsetof(BuildDrawsLatch, treeHeight) % 8 == 0 &&
				  offsetof(BuildDrawsLatch, fadeEye) % 16 == 0 && offsetof(BuildDrawsLatch, terrainNear) % 16 == 0 && offsetof(BuildDrawsLatch, frameRowsRef) % 8 == 0 &&
				  offsetof(BuildDrawsLatch, cullEye) % 16 == 0);
	// The planes are read one at a time.
	static_assert(sizeof(SunEntryProcess) == 112 && offsetof(SunEntryProcess, planes) == 16);
	static_assert(sizeof(GpuCascade) == 208 && offsetof(GpuCascade, planes) == 16);
	static_assert(sizeof(GpuShadowVolume) == 240 && offsetof(GpuShadowVolume, sphere) == 16 && offsetof(GpuShadowVolume, planes) == 32 && offsetof(GpuShadowVolume, portalContext) == 224);

	constexpr const char* kExtensionId = "cs.dclf.main-opaque";
	constexpr const char* kShadowExtensionId = "cs.dclf.shadow";
	// BSGraphics::VertexDesc: the position attribute's flag in the first stream (bit 44) and in the second (bit 54 + attribute 0).
	constexpr std::uint64_t kPositionInFirstStream = 1ull << 44;
	constexpr std::uint64_t kPositionInSecondStream = 1ull << 54;
	/** @brief Whether positions are in the second stream (a dynamic shape's). Bit 54 is also VF_FULLPREC, so bit 44 wins, as in the engine's layout. */
	constexpr bool PositionInSecondStream(std::uint64_t a_layout)
	{
		return (a_layout & kPositionInSecondStream) && !(a_layout & kPositionInFirstStream);
	}
	// An input's rows: the pipeline slot in the high 16 bits, the material slot in the low 16. A large list passes 4096 pipeline slots.
	constexpr std::uint32_t kRowPipelineShift = 16;
	constexpr std::uint32_t kRowMaterialMask = (1u << kRowPipelineShift) - 1;
	constexpr std::uint32_t RowsOf(std::uint32_t a_pipeline, std::uint32_t a_material) { return (a_pipeline << kRowPipelineShift) | a_material; }

	// Shaders get it as DCLF_POINT_LIGHT_TABLE_LIGHTS.
	constexpr std::uint32_t kPointLightTableLights = 128;
	// Shadow render modes 0xD plain, 0xE clamped, 0xF paraboloid, then one per occlusion view (render mode 0x1C).
	constexpr std::uint32_t kFirstOcclusionMode = 3;
	constexpr std::uint32_t kShadowModeCount = kFirstOcclusionMode + kOcclusionViews;
	constexpr std::uint32_t kOcclusionRenderMode = 0x1C;
	inline constexpr bool IsOcclusionMode(std::uint32_t a_mode) { return a_mode >= kFirstOcclusionMode; }
	inline constexpr std::uint32_t OcclusionOfMode(std::uint32_t a_mode) { return a_mode - kFirstOcclusionMode; }
	inline constexpr std::uint32_t OcclusionModeOf(std::uint32_t a_view) { return kFirstOcclusionMode + a_view; }
	// Occlusion views take the first view slots, then the frame's shadow views. Capacities named kInitial grow before each shadow epoch.
	constexpr std::uint32_t kInitialShadowViewSlots = 8;
	// Half again the draws, so the buckets can round up to powers of two.
	inline constexpr std::uint64_t ShadowSlotSequences(std::uint64_t a_draws) { return a_draws + a_draws / 2; }
	inline constexpr std::uint32_t OcclusionSlot(std::uint32_t a_view) { return a_view; }
	constexpr std::uint32_t kFirstShadowViewSlot = kOcclusionViews;
	constexpr std::uint32_t kInitialShadowKeySlots = 1024;
	constexpr std::uint32_t kInitialShadowRasterStates = 8;
	constexpr std::uint32_t kInitialSunProcesses = 8;
	constexpr std::uint32_t kInitialSunCascades = 4;
	constexpr std::uint32_t kInitialShadowVolumes = 8;
	constexpr std::uint64_t kShadowConstantBytes = 1ull << 20;
	// A view slot holds Utility PerTechnique (b0), then its VS_PerFrame copy (b12).
	constexpr std::uint64_t kShadowPerFrameOffset = 256;
	constexpr std::uint64_t kShadowViewSlotBytes = 256 + 1024;
	constexpr std::uint64_t kShadowFrameRecordOffset = 0;
	constexpr std::uint64_t kShadowArenaBlocksOffset = 1024;
	// The blocks sit at fixed offsets so shapes can name them without a build. The first is a zero block for registers a Utility shader
	// declares and nothing supplies: a read at address zero would lose the device.
	constexpr std::uint64_t kShadowZeroBlockBytes = 1024;
	// 256-byte aligned for D3D12 constant buffer views. The descriptor-buffer model needs 16.
	static_assert(kShadowPerFrameOffset % 256 == 0 && kShadowViewSlotBytes % 256 == 0 && kShadowFrameRecordOffset % 256 == 0 &&
				  kShadowArenaBlocksOffset % 256 == 0 && kShadowZeroBlockBytes % 256 == 0);
	// Depth targets: [0] cascades and spot lights, [1] point and focus lights, [2] depth target 10 as Skylighting swaps it in, [3] the
	// precipitation mask.
	constexpr std::uint32_t kShadowLightTarget = 1;
	constexpr std::uint32_t kFirstOcclusionTarget = 2;
	constexpr std::uint32_t kShadowDepthTargets = kFirstOcclusionTarget + kOcclusionViews;
	inline constexpr std::uint32_t OcclusionDepthTarget(std::uint32_t a_view) { return kFirstOcclusionTarget + a_view; }
	inline constexpr bool IsOcclusionTarget(std::uint32_t a_target) { return a_target >= kFirstOcclusionTarget; }
	// Start sizes, which grow to the scene's draw bound. A bound over maxSequenceCount is a hard failure.
	constexpr std::uint32_t kInitialSequenceDraws = 16384;
	constexpr std::uint32_t kInitialDecalDraws = 2048;
	constexpr std::uint64_t kConstantAlignment = 256;  // uniform buffer address alignment (conservative)
	static_assert((kConstantAlignment & (kConstantAlignment - 1)) == 0 && kConstantAlignment % 16 == 0);
	constexpr std::uint32_t kColorTargets = 8;
	constexpr std::uint32_t kForwardTargets = 2;  // the forward passes' colours: the main colour and the TAA mask
	// Start capacities, which double as the scene grows. The object capacity sizes every per-object buffer.
	constexpr std::uint32_t kInitialObjects = 32768;
	constexpr std::uint32_t kInitialGeometries = 16384;
	constexpr std::uint32_t kInitialPoolIndices = 1u << 23;  // shadow index pool, 16 MB
	inline constexpr std::uint32_t kZeroCounts[kCountWords] = {};
	// Phase 2's dispatch reset value. Phase 1 adds one group per 64 retests.
	inline constexpr std::uint32_t kRetestDispatchReset[4] = { 0, 1, 1, 0 };
	constexpr const char* kBuildDrawsShader = "SceneRenderer/BuildDrawsCS.hlsl";
	constexpr const char* kIndexPoolShader = "SceneRenderer/IndexPoolCS.hlsl";
	struct IndexPoolConstants
	{
		std::uint32_t latchIndex = 0, latchOffset = 0, copiesIndex = 0, poolIndex = 0;
	};
	constexpr std::uint32_t kIndexPoolConstantWords = sizeof(IndexPoolConstants) / 4;
	// One group per copy, in rows of IndexPoolCS's kGroupsX.
	constexpr std::uint32_t kIndexPoolGroupsX = 65535;
	// Start size of the visibility readback's root rows.
	constexpr std::uint32_t kInitialVisibilityRoots = 4096;
	// Threads cover root slots, then objects.
	constexpr const char* kVisibilityEventsShader = "SceneRenderer/VisibilityEventsCS.hlsl";
	struct VisibilityEventsConstants
	{
		std::uint32_t rootsIndex = 0, statesIndex = 0, frameIndex = 0, frustumIndex = 0;
		std::uint32_t rootReportedIndex = 0, objectReportedIndex = 0, eventsIndex = 0, eventCapacity = 0;
		std::uint32_t rootSlots = 0, objectSlots = 0;
	};
	static_assert(sizeof(VisibilityEventsConstants) == 40);
	constexpr std::uint32_t kVisibilityEventsConstantWords = sizeof(VisibilityEventsConstants) / 4;
	constexpr std::uint32_t kVisibilityEventsGroup = 64;
	/** @brief A slot whose visibility changed since it was last reported. A root's generation is its listing's, an object's is 0. */
	struct VisibilityEvent
	{
		std::uint32_t slot;
		std::uint32_t generation;
		std::uint32_t kind;  // kVisibilityKind*
		std::uint32_t bits;  // kVisibilityBit*
	};
	static_assert(sizeof(VisibilityEvent) == 16);
	constexpr std::uint32_t kVisibilityKindRoot = 0, kVisibilityKindObject = 1;
	constexpr std::uint32_t kVisibilityBitVisible = 1u << 0;     // root: InView. object: stamped and not fade-hidden
	constexpr std::uint32_t kVisibilityBitVerdict = 1u << 2;     // root: FadeStateCS updated it this frame
	constexpr std::uint32_t kVisibilityBitFadeHidden = 1u << 3;  // object: in view but hidden by its root's fade
	// The appended count, which can pass the capacity and sets how far the list grows, then the run's readback stamp.
	constexpr std::uint32_t kVisibilityEventHeaderWords = 4;
	constexpr std::uint32_t kInitialVisibilityEvents = 4096;
	inline constexpr std::uint64_t VisibilityEventBytes(std::uint32_t a_events)
	{
		return (kVisibilityEventHeaderWords + std::uint64_t(a_events) * 4) * sizeof(std::uint32_t);
	}

	constexpr std::uint32_t kStreamVertexBytes = 16;

	// The occlusion maps' view bits, in Api::OcclusionMap's order. The shaders compare them with the latch's and never name them.
	constexpr std::uint32_t kViewSkyOccluder = 1u << 5;
	constexpr std::uint32_t kViewPrecipOccluder = 1u << 6;
	/** @brief A feature's view bit must be none of these. */
	constexpr std::uint32_t kCoreViewBits = kViewMainCull | kViewMain | kViewSunCaster | kViewSpotCaster | kViewPointCaster | kViewSkyOccluder |
	                                        kViewPrecipOccluder | kViewDecal | kViewForward | kViewRefraction | kViewWater;
	// Depth culls every candidate; colour draws members and every decal's slot.
	constexpr std::uint32_t kDepthViewBits = kViewMainCull;
	constexpr std::uint32_t kColourViewBits = kViewMain | kViewDecal | kViewForward | kViewRefraction | kViewWater;
	// The main sequence buffer: phase 1 and colour draws, phase 2's range, then each decal bucket's staging half and sorted half.
	constexpr std::uint32_t kDecalGroups = 3;
	/** @brief a_draws per draw range and a_decals per decal sub-range, a_decalRanges of them. */
	constexpr std::uint64_t SequenceSlots(std::uint32_t a_draws, std::uint32_t a_decals, std::uint32_t a_decalRanges)
	{
		return 2ull * a_draws + std::uint64_t(a_decalRanges) * a_decals;
	}
	// Terrain colour draws reuse phase 2's range once depth is done with it. Group 2 starts after group 1's capacity.
	constexpr std::uint32_t kTerrainGroups = 2;
	// Second-pass range slots: the decal groups, then the terrain groups. BuildDrawsCS's layout fixes them.
	constexpr std::uint32_t kMainRangeSlotCount = kDecalGroups + kTerrainGroups;
	// BuildDraws appends a decal bucket's draws to its staging half with their ordinals, and this fills the sorted half.
	constexpr const char* kDecalSortShader = "SceneRenderer/DecalSortCS.hlsl";
	// The deferred ranges follow the terrain ranges, Range0 first (Api/DeferredRanges.h).
	constexpr std::uint32_t kDeferredRanges = 2;

	constexpr std::uint32_t kBuildDrawsConstantWords = sizeof(BuildDrawsConstants) / 4;

	/** @brief A radius margin of 4 to 8 ulps of the eye's largest component, which sets the rounding of tests near the eye. */
	inline float CullPlaneMargin(float a_x, float a_y, float a_z)
	{
		return std::max({ std::abs(a_x), std::abs(a_y), std::abs(a_z) }) * 0x1p-21f;
	}

	/**
	 * @brief Folds the eye into a camera-relative view-projection so it takes absolute positions. As float it is inexact: around 2^18 units
	 * the clip position is off by a few 1/32 units, so a cull from it needs a margin.
	 */
	template <class T>
	inline void FoldCullEye(const float* a_viewProj, const float* a_eye, T (&a_out)[16])
	{
		for (std::uint32_t row = 0; row < 4; ++row) {
			const float* m = a_viewProj + row * 4;
			for (std::uint32_t column = 0; column < 3; ++column)
				a_out[row * 4 + column] = static_cast<T>(m[column]);
			a_out[row * 4 + 3] = static_cast<T>(double(m[3]) - (double(m[0]) * double(a_eye[0]) + double(m[1]) * double(a_eye[1]) + double(m[2]) * double(a_eye[2])));
		}
	}

	// A pipeline slot with no bucket (BuildDrawsCS's kNoPipeline).
	constexpr std::uint32_t kNoBucket = 0xFFFFFFFFu;
	// A shadow draw is its first instance, which names its caster row, then DrawIndexedIndirect's arguments. D3D12's SV_InstanceID ignores
	// the first instance, so its signature also writes it into the draw push word.
	constexpr std::uint32_t kShadowDrawBytes = 24;
	constexpr std::uint32_t kShadowDrawArgumentsOffset = 4;
	// Half again a draw (ShadowSlotSequences), rounded to a word.
	constexpr std::uint32_t kShadowDrawUnitBytes = 36;

	template <class Record>
	constexpr std::uint32_t SunRegionBytes(std::uint32_t a_records)
	{
		return kSunRegionHeader + a_records * static_cast<std::uint32_t>(sizeof(Record));
	}

	/** @brief The sun's entry rule as BuildDrawsCS applies it. */
	inline bool OutsideSunEntryProcesses(std::span<const SunEntryProcess> a_processes, const float a_entry[4])
	{
		if (a_processes.empty())
			return false;
		for (const auto& process : a_processes) {
			bool outside = false;
			for (std::uint32_t p = 0; p < 6 && !outside; ++p) {
				if (!(process.mask & (1u << p)))
					continue;
				const float* plane = process.planes[p];
				outside = plane[0] * a_entry[0] + plane[1] * a_entry[1] + plane[2] * a_entry[2] - plane[3] < -a_entry[3];
			}
			if (!outside)
				return false;
		}
		return true;
	}

	/** @brief BuildDrawsCS's sphere test against one cascade. */
	inline bool InSunCascade(const GpuCascade& a_cascade, const float a_centre[3], float a_radius)
	{
		for (std::uint32_t set = 0; set < 2; ++set) {
			const std::uint32_t mask = a_cascade.masks[set];
			for (std::uint32_t p = 0; p < 6; ++p) {
				if (!(mask & (1u << p)))
					continue;
				const float* plane = a_cascade.planes[set * 6 + p];
				if (plane[0] * a_centre[0] + plane[1] * a_centre[1] + plane[2] * a_centre[2] - plane[3] < -a_radius)
					return false;
			}
		}
		return true;
	}
	/** @brief Copied into each draw's sequence by BuildDrawsCS. */
	struct ShadowSlotEntry
	{
		std::uint64_t vertexLayout = 0;
		std::uint32_t technique = 0;
		std::uint32_t reserved = 0;
		bool operator==(const ShadowSlotEntry&) const = default;
	};
	static_assert(sizeof(ShadowSlotEntry) == 16);
	constexpr std::uint32_t kShadowSlotTechniqueKnown = 0x80000000u;

	/** @brief The shadow latch block's region per frame slot. */
	struct ShadowLatchLayout
	{
		std::uint32_t viewSlots = 0, keySlots = 0, rasterStates = 0, sunProcesses = 0;
		std::uint32_t MapOffset() const { return viewSlots * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)); }
		std::uint32_t MapRowBytes() const { return keySlots * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t MapRows() const { return kShadowModeCount * rasterStates; }
		/** @brief A view's map row: its mode's rows, then its state's (1 to rasterStates). */
		std::uint32_t MapRowOf(std::uint32_t a_mode, std::uint32_t a_state) const { return a_mode * rasterStates + (a_state - 1); }
		// Shared by every view.
		std::uint32_t SlotLayoutsOffset() const { return MapOffset() + MapRows() * MapRowBytes(); }
		std::uint32_t SunEntryOffset() const { return SlotLayoutsOffset() + keySlots * static_cast<std::uint32_t>(sizeof(ShadowSlotEntry)); }
		// (first, capacity) per bucket, at most one bucket per key slot.
		std::uint32_t BucketTableBytes() const { return keySlots * 2 * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t BucketOffset(std::uint32_t a_slot) const
		{
			return SunEntryOffset() + SunRegionBytes<SunEntryProcess>(sunProcesses) + a_slot * BucketTableBytes();
		}
		// The index pool copies' dispatch groups, then their count.
		std::uint32_t PoolOffset() const { return BucketOffset(viewSlots); }
		// The one culling dispatch for all views.
		std::uint32_t BuildDispatchOffset() const { return PoolOffset() + 4u * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		// The caster rows' dispatch, then the inputs' descriptor and count.
		std::uint32_t RowsDispatchOffset() const { return BuildDispatchOffset() + 4u * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t RowsInputsOffset() const { return RowsDispatchOffset() + 4u * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		// Copied to the view-blocks buffer by LatchedCopiesPass.
		std::uint32_t ViewBlockOffset(std::uint32_t a_slot) const
		{
			const std::uint32_t first = (RowsInputsOffset() + 4 * static_cast<std::uint32_t>(sizeof(std::uint32_t)) + 255u) & ~255u;
			return first + a_slot * static_cast<std::uint32_t>(kShadowViewSlotBytes);
		}
		std::uint32_t Bytes() const { return ViewBlockOffset(viewSlots); }
		bool operator==(const ShadowLatchLayout&) const = default;
	};
	/** @brief The main latch block's region per frame slot. */
	struct MainLatchLayout
	{
		std::uint32_t cascades = 0;
		std::uint32_t shadowVolumes = 0;
		// Z-prepass buckets, one per group of pipeline slots that share a depth pipeline.
		std::uint32_t buckets = 0;
		std::uint32_t plainMapWords = 0;
		static constexpr std::uint32_t CascadeOffset() { return static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)); }
		std::uint32_t ShadowVolumeOffset() const { return CascadeOffset() + SunRegionBytes<GpuCascade>(cascades); }
		std::uint32_t BucketTableOffset() const { return ShadowVolumeOffset() + SunRegionBytes<GpuShadowVolume>(shadowVolumes); }
		std::uint32_t PhaseTwoBucketTableOffset() const { return BucketTableOffset() + buckets * 2 * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t BucketMapOffset() const { return PhaseTwoBucketTableOffset() + buckets * 2 * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t PoolOffset() const { return BucketMapOffset() + buckets * static_cast<std::uint32_t>(sizeof(std::uint32_t)); }
		std::uint32_t PlainMapOffset() const { return (PoolOffset() + 4 * static_cast<std::uint32_t>(sizeof(std::uint32_t)) + 15u) & ~15u; }
		std::uint32_t PreviousCameraOffset() const
		{
			return (PlainMapOffset() + (kPlainMapHeaderWords + plainMapWords) * static_cast<std::uint32_t>(sizeof(std::uint32_t)) + 15u) & ~15u;
		}
		std::uint32_t Bytes() const { return PreviousCameraOffset() + static_cast<std::uint32_t>(sizeof(GpuPyramidCamera)); }
		bool operator==(const MainLatchLayout&) const = default;
	};
}
