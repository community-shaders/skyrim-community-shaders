#pragma once

// The main epochs' graph resources, bindings, bucket plans and shape inputs. Render thread. Self-contained, since features include it.

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Render/Main/FrameLayout.h"
#include "SceneRenderer/Render/Resources/FrameTextureTables.h"

#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/Payload/Latched.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/FrameAnchors.h"
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <rhi.h>

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer
{
	struct SceneTables;
}

namespace SceneRenderer::Draws
{
	struct ViewResources;
	struct DepthPyramid;
	class CountReadback;
	class FrameBlockViews;
	struct ShadowResources;

	/** @brief The sequences' and Z-prepass buckets' layout. It grows in powers of two past the scene's draw bound, so calls are rarely re-recorded. */
	struct MainLayout
	{
		// Z-prepass plain draws: each pipeline slot's bucket capacity per phase, and the count words the buckets take.
		std::vector<std::uint32_t> zBucketCapacity;
		std::uint64_t zBucketsLayout = 0;
		std::uint32_t buckets = 0;
		// Draws per draw range, draws per decal sub-range, and the number of decal sub-ranges.
		std::uint32_t sequenceDraws = kInitialSequenceDraws, sequenceDecals = kInitialDecalDraws;
		std::uint32_t decalRanges = kDecalGroups;
		// The draws each pipeline slot's objects can produce, rounded up to a power of two when they grow.
		std::vector<std::uint32_t> slotCapacity;
		std::uint64_t slotsLayout = 0;
		// Phase 2's ranges in order. Each is the sum of its slots' capacities.
		std::array<std::uint32_t, kTerrainGroups> terrainCapacity{};
		std::array<std::uint32_t, kDeferredRanges> deferredCapacity{};
		// The CPU pipeline draws these, so they take no room in the sequences. 0: the scene has none and the forward epoch is empty.
		std::uint32_t forwardCapacity = 0;
		std::uint32_t refractionCapacity = 0;
		bool operator==(const MainLayout&) const = default;
	};

	/** @brief The main epochs' resources that the display does not size. */
	struct SizelessResources
	{
		std::vector<FrameBuffer> frameBuffers;
		std::shared_ptr<SceneBuffers> scene;
		Versioned sequences;
		std::shared_ptr<org::Buffer> count;
		std::shared_ptr<CountReadback> countReadback;
		// A count word per plain bucket of the colour segment, zeroed by the colour commit.
		Versioned plainCounts;
		std::array<Versioned, 2> zBucketCounts;
		std::shared_ptr<IndexPool> pool;
		std::shared_ptr<const ComputeProgram> buildDraws, clearPortalQueries, preparePortalQueries;
		// The per-frame constant blocks, at fixed slots so a build can name them before their contents exist.
		std::shared_ptr<org::Buffer> frameConstants;
		std::uint64_t frameConstantsAddress = 0;
		RenderGraph::BufferRef frameConstantsRef;
		std::shared_ptr<const FrameBlockViews> frameBlocks;
		// The zeroed light data every bindless draw's b3 reads, staged once by the first commit.
		bool sharedLightZeroed = false;
		std::uint32_t targetCount = 0;
		// An engine target's slot when ORG owns it, else DCLF's own import.
		std::array<FrameAnchors::Texture, kColorTargets> native;
		FrameAnchors::Texture nativeDepth;
		// Terrain Blending's terrain depth, for the Z-prepass's near terrain. Null without that feature.
		FrameAnchors::Texture terrainDepth;
		// The forward passes' second target.
		FrameAnchors::Texture taaMask;
		// Null without the engine's target.
		FrameAnchors::Texture refractionNormals;
		DXGI_FORMAT refractionFormat = DXGI_FORMAT_UNKNOWN;
		// The engine's screen-space shadow mask, or null.
		FrameAnchors::Texture shadowMask;
		// Set once both main and shadow resources exist.
		std::shared_ptr<ShadowResources> shadow;
		Versioned visibility;
		// Per object, the last frame depth phase 1 found it in the frustum, ignoring occlusion. Never cleared: a stale stamp is not this frame's.
		Versioned frustum;
		// Inputs depth phase 1 left OccludedRetest, for phase 2. An object has one input, so it needs no more entries than visibility words.
		Versioned retests;
		// Phase 2's dispatch arguments, reset by the depth commit.
		std::shared_ptr<org::Buffer> retestDispatch;
		std::shared_ptr<const ComputeProgram> decalSort;
		// Views drawing this frame's depth commit, such as the reflection faces, need the same frame and adopted set.
		struct Committed
		{
			std::uint32_t frame = ~0u, inputs = 0;
			std::uint64_t adoptedSerial = 0;
		};
		Committed depthCommitted;
		// By view slot. A main epoch that hosts view epochs makes their passes from these. Weak because a view holds its main resources.
		std::array<std::weak_ptr<ViewResources>, Api::kMaxViewSets> views;
	};

	/**
	 * @brief The main epochs' resources. A new display size makes a second one with a copy of the sizeless ones, so a new field goes there
	 * unless the display sizes it.
	 */
	struct Resources : SizelessResources
	{
		// The main view's hzbPyramid with its texture and counter. Null without the depth pyramid's producer.
		std::shared_ptr<DepthPyramid> hzbPyramid;
		std::shared_ptr<org::PixelBuffer> hzb;
		std::shared_ptr<const void> hzbState;
		// The downsample's finished-group count. Zeroed by the first depth commit, then by the producer.
		std::shared_ptr<org::Buffer> hzbScratch;
		bool hzbScratchZeroed = false;
		std::uint32_t hzbWidth = 0, hzbHeight = 0, hzbMips = 0;
		std::uint32_t width = 0, height = 0;
		// Targets of the latched copies. Anything else is staged. A new size copies these too.
		std::atomic<std::shared_ptr<const std::vector<const void*>>> latchedTargets;
	};

	struct PassBindings
	{
		std::array<org::DeclaredViewToken, kColorTargets> targets{};
		org::DeclaredViewToken depth;
		org::DeclaredViewToken terrainDepth;
		org::ResourceBindingToken sequences;
		org::ResourceBindingToken plainCounts;
		org::ResourceBindingToken pool, bucketCounts;
		std::array<org::ResourceBindingToken, Extensions::kDrawFamilies> familyArguments;
		std::array<org::ResourceBindingToken, Extensions::kDrawFamilies> familyIndices;  // a family's own index buffer, if it declares one
		std::array<RenderGraph::BufferRef, Extensions::kDrawFamilies> familyRows{};
		org::DeclaredViewToken ids;  // the ID target (main depth, exteriors)
	};

	// A segment's shape depends only on what a scene revision names and on engine setup. A frame's values go into the latch.

	/** @brief The Z-prepass's buckets, one per group of pipeline slots sharing a depth pipeline. A slot without one maps to kNoBucket and draws nothing. */
	struct ZBucketPlan
	{
		std::vector<std::uint32_t> map;
		std::vector<std::uint32_t> table;  // phase 1's (first, capacity) per bucket, then phase 2's
		std::vector<PassFrame::ZCall> calls;
		std::uint32_t Buckets() const { return static_cast<std::uint32_t>(calls.size()); }
		bool operator==(const ZBucketPlan&) const = default;
	};
	void PlanZBuckets(const MainLayout& a_layout, const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, ZBucketPlan& a_out);

	/** @brief Whether compute passes light a set index's foliage from its IDs (Gpu/Pipelines/FoliageVisibility.h). */
	inline bool LightsFoliage(const IndirectState& a_indirect, std::uint32_t a_set)
	{
		return a_set < a_indirect.foliagePose.size() && a_set < a_indirect.foliageLight.size() && a_indirect.foliagePose[a_set].valid() &&
		       a_indirect.foliageLight[a_set].valid();
	}

	/** @brief The colour segment's plain buckets, one per set index and range, sized from the slots with that set index. The map goes into the latch. */
	struct PlainBucketPlan
	{
		// Header [set indices, main, terrain, decal, Range0 and Range1 bucket counts, 0, 0]. Then for each kind with buckets, in that
		// order, each set index's bucket (kNoBucket for none) and each bucket's (first, capacity).
		std::vector<std::uint32_t> map;
		std::uint32_t decalRanges = 0;  // the decal sub-ranges the decal buckets take
		struct PlainBucket
		{
			std::uint32_t set = 0, first = 0, capacity = 0;
			std::uint32_t group = 0;  // a terrain bucket's group (1 or 2), 0 otherwise
			bool operator==(const PlainBucket&) const = default;
		};
		// Drawn in any order, since they test EQUAL against the Z-prepass. A set index without a plain colour pipeline has no bucket, here
		// and in the ranges below.
		std::vector<PlainBucket> main;
		// Group 1 first, drawn in any order.
		std::vector<PlainBucket> terrain;
		// The sorted half ranks decals by engine ordinal, so the order is stable.
		std::vector<PlainBucket> decals;
		// Each deferred range's buckets in draw order: by stencil reference, then set index. A later epoch draws them. Their map sections
		// follow the decals' (DeferredMapHeaderWord), their count words the decal buckets'.
		std::array<std::vector<DeferredCall>, kDeferredRanges> deferred;
		bool operator==(const PlainBucketPlan&) const = default;
		std::uint32_t DeferredBuckets() const
		{
			std::size_t buckets = 0;
			for (const auto& range : deferred)
				buckets += range.size();
			return static_cast<std::uint32_t>(buckets);
		}
		// Words of plainCounts, in this order.
		std::uint32_t Words() const { return static_cast<std::uint32_t>(main.size() + terrain.size() + decals.size()) + DeferredBuckets(); }
		std::uint32_t DecalCountWord(std::size_t a_bucket) const { return static_cast<std::uint32_t>(main.size() + terrain.size() + a_bucket); }
		std::uint32_t TerrainCountWord(std::size_t a_bucket) const { return static_cast<std::uint32_t>(main.size() + a_bucket); }
		std::uint32_t MainCountWord(std::size_t a_bucket) const { return static_cast<std::uint32_t>(a_bucket); }
	};
	void PlanPlainBuckets(const MainLayout& a_layout, const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, PlainBucketPlan& a_out);
	inline bool DeferredRangeDrawn(const PassFrame& a_frame, std::uint32_t a_range)
	{
		return a_range < kDeferredRanges && a_frame.plainPlan && !a_frame.plainPlan->deferred[a_range].empty();
	}
	/** @brief The map header word with range a_range's bucket count. Must match BuildDrawsCS.hlsl. */
	inline constexpr std::uint32_t DeferredMapHeaderWord(std::uint32_t a_range) { return 4 + a_range; }
	static_assert(DeferredMapHeaderWord(kDeferredRanges - 1) < kPlainMapHeaderWords);

	/** @brief A main epoch's frame block sizes per stage and register. */
	struct FrameBlockSizes
	{
		std::array<std::uint32_t, kConstantBufferRegisters> vs{}, ps{};
		bool operator==(const FrameBlockSizes&) const = default;
	};

	/** @brief A main commit's latched copies, in write order and packed as LatchedUploads packs them. */
	std::vector<LatchedCopy> MainLatchedLayout(const Resources& a_resources, bool a_depthOnly, const FrameBlockSizes& a_blocks, std::uint32_t a_buckets,
		std::uint32_t a_plainWords);
	std::size_t LatchedBytes(const std::vector<LatchedCopy>& a_copies);

	/** @brief From the segment's last capture. */
	struct MainViewport
	{
		std::uint32_t width = 0, height = 0;
		float minDepth = 0.0f, maxDepth = 1.0f;
		bool operator==(const MainViewport&) const = default;
	};

	/** @brief The pipelines a main pass draws a draw family with, null for nothing, and its row's ref. */
	struct FamilyPrepared
	{
		std::shared_ptr<const void> drawn;
		RenderGraph::BufferRef row;
	};

	struct PreparedDraws
	{
		std::array<std::uint32_t, kFramePushWords> framePushWords{};
		std::shared_ptr<FrameTextureTables> frameTextures;  // PushFrameWords
		std::shared_ptr<const PassFrame> frame;
		bool terrainDepth = false;
		bool ids = false;  // the depth draws write IDs (HasIdTarget)
		std::uint32_t targetCount = 0;
		bool phaseTwo = false;
		bool zPrepass = false;
		std::array<FamilyPrepared, Extensions::kDrawFamilies> families{};
	};
}
