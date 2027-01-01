#pragma once

#include "RenderGraph/BufferRef.h"

// The CPU-driven pipeline, the default in interiors (Pipeline::Auto). Each snapshot makes per-view lists as SoA batches, which
// are culled on the CPU every frame and drawn with direct draws. The GPU-driven graph sends its forward family through it too. This
// header is the contract between the batches, the cull, the recorder and the sites.

#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Api/Views.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace rhi
{
	class CommandList;
}

namespace org::services
{
	struct IndirectRun;
	struct PublishedBufferVersion;
}

namespace SceneRenderer
{
	struct DrawSequence;  // SceneRenderer/Scene/Model/Records.h
}

namespace SceneRenderer::Draws
{
	struct GpuCascade;
	struct GpuShadowVolume;
	struct SunEntryProcess;
}

namespace SceneRenderer::Direct
{
	struct StrictGates;  // Cull.h

	/** @brief Lanes per batch, a multiple of 8 for the SIMD tests. With larger batches there are too few jobs and the recording waits. */
	inline constexpr std::uint32_t kBatchLanes = 4096;

	/** @brief View types with their own list. Without an HZB colour draws exactly depth's set, so Main serves both. */
	enum class ViewType : std::uint8_t
	{
		Main,
		Decal,
		Forward,
		Refraction,
		Sun,
		Spot,
		Point,
		SkyOccluder,
		PrecipOccluder,
		// One list per view set the CPU pipeline draws (Api::ViewContribution::cpuPipeline), in set order.
		ViewSetFirst,
		// The deferred ranges' members (water): culled once by the colour commit, drawn by the water mask and surface sites.
		Water = ViewSetFirst + Api::kMaxViewSets,
		kCount
	};
	inline constexpr std::size_t kViewTypes = static_cast<std::size_t>(ViewType::kCount);

	constexpr ViewType ViewTypeOfSet(Api::ViewSetId a_view)
	{
		return static_cast<ViewType>(static_cast<std::uint32_t>(ViewType::ViewSetFirst) + a_view.index);
	}
	/** @brief a_map: Api::OcclusionMap's order. */
	constexpr ViewType OccluderViewType(std::uint32_t a_map)
	{
		return static_cast<ViewType>(static_cast<std::uint32_t>(ViewType::SkyOccluder) + a_map);
	}
	constexpr bool IsViewSetType(ViewType a_type)
	{
		return a_type >= ViewType::ViewSetFirst && a_type < ViewType::Water;
	}
	/** @brief Only for a view set's list. */
	constexpr Api::ViewSetId SetOfViewType(ViewType a_type)
	{
		return Api::ViewSetAt(static_cast<std::uint32_t>(a_type) - static_cast<std::uint32_t>(ViewType::ViewSetFirst));
	}
	/** @brief Whether a_type is a view set's list, drawn face by face into the set's own target. Any thread, after InstallFeatures. */
	bool DrawsOwnTarget(ViewType a_type);

	enum LaneFlags : std::uint32_t
	{
		kLaneFadeTest = 1u << 0,    // the fade distance test (kObjectFadeTest)
		kLaneHeightTest = 1u << 1,  // the tree height test (kObjectHeightTest)
		kLaneSunTest = 1u << 2,     // sun-miss bit computed per draw (kObjectSunTest)
		kLaneForward = 1u << 4,
		kLaneLandscapeLights = 1u << 7,
		// Terrain Blending's groups. In depth they draw with the rest, in colour by their own range after the decals.
		kLaneTerrainGroup1 = 1u << 9,
		kLaneTerrainGroup2 = 1u << 10,
		// Culled only for their kAccumulated verdicts. No sequences, and after every drawn lane.
		kLaneCullOnly = 1u << 11,
		// Only a focus view takes it.
		kLaneFocusOnly = 1u << 12,
		// A particle shader key (ProgramFamily::ParticleShader): the engine's grouped alphas, drawn after the other forward draws.
		kLaneForwardLast = 1u << 13,
		// A refraction key: drawn into the refraction normals, never with the forward draws.
		kLaneRefraction = 1u << 14,
		// A block-out host's key (RasterBlockOutHost): opaque, drawn before the other forward draws.
		kLaneBlockOutHost = 1u << 15,
		// A Sun lane's sun caster exclusion (DrawInput::sunCasterExclusion), shifted. Feature object bits stay below 1 << 8.
		kLaneSunCasterExclusionShift = 16,
		kLaneSunCasterExclusionMask = 0xFFu << kLaneSunCasterExclusionShift,
		// With kLaneRefraction: a line list (kRasterRefractionLines).
		kLaneRefractionLines = 1u << 24,
		// Skipped while the world map hides the world (kObjectMapHidden, kCullMapHides).
		kLaneMapHidden = 1u << 25,
	};

	/** @brief A LOD skin's sequences: LOD levels 1, 2 and 3, then what the cross-fade copy adds at levels 1 and 2. At level 0 it is all of level 1. */
	inline constexpr std::uint16_t kLodSequences = 5;

	/**
	 * @brief One SoA batch of a view type's list. Immutable once made, except the live spheres. Lanes are sorted by pipeline bucket, then
	 * object, so the recorder binds only on change.
	 */
	struct ViewBatch
	{
		std::uint32_t count = 0;
		std::uint32_t index = 0;  // in its list
		// Per lane, all set:
		std::uint32_t* object = nullptr;  // bits 0-25 of the object word
		std::uint32_t* sequence = nullptr;
		std::uint16_t* sequenceCount = nullptr;   // its drawn ranges' sequences, consecutive from sequence
		std::uint32_t* pipelineBucket = nullptr;  // the view's pipeline bucket (BucketsOf)
		std::uint32_t* flags = nullptr;           // LaneFlags
		std::uint32_t* fadeRoot = nullptr;        // 0 without one, else root + 1
		float* fadeDistance = nullptr;
		// DrawInput::ranges. The cull picks a LOD skin's sequences (kLodSequences). Other lanes draw all of theirs.
		std::uint32_t* ranges = nullptr;
		// Spheres per frame parity. A static lane has the snapshot's in both, and FrameValues' producer writes a mover's every frame.
		struct Spheres
		{
			float *cx = nullptr, *cy = nullptr, *cz = nullptr, *r = nullptr;
		};
		std::array<Spheres, 2> liveSpheres{};
		// Lanes this set has lost of a base batch shared by several sets, a bit each. Null when all are live.
		const std::uint64_t* dead = nullptr;
	};

	/** @brief Where a mover's lanes are, for FrameValues' producer. */
	struct LaneRef
	{
		std::uint16_t view;   // ViewType
		std::uint32_t batch;  // in the view's list
		std::uint16_t lane;
	};

	/**
	 * @brief A view type's pipeline buckets: main set indices for main-family views, shadow key slots for shadow views, and for Refraction
	 * 0 for triangles and 1 for line lists.
	 */
	struct ViewBuckets
	{
		std::vector<std::uint32_t> pipeline;  // index in the frame's pipeline catalog
		// Per bucket, the slot for views that use the slot's own pipeline. ~0u for shadow views.
		std::vector<std::uint32_t> pipelineSlot;
	};

	/** @brief A sequence's draw arguments. The recorder adds the pool's first index, which can change after the set was made. kNoRange draws nothing. */
	struct DrawArgs
	{
		std::uint32_t indexCount = 0;
		std::uint32_t firstIndex = 0;
		std::uint32_t geometrySlot = 0;
		// A main input's packed rows (RowsOf). Meaningless in a shadow set.
		std::uint32_t rows = 0;
	};

	/** @brief Sequence arguments shared by a base's sets. Chunks are appended and never moved, so a set can read while the builder appends. */
	struct ArgsChunks
	{
		static constexpr std::uint32_t kShift = 12, kChunk = 1u << kShift, kChunks = 4096;  // 16M sequences
		std::unique_ptr<std::unique_ptr<DrawArgs[]>[]> chunks = std::make_unique<std::unique_ptr<DrawArgs[]>[]>(kChunks);
		const DrawArgs& At(std::uint32_t a_sequence) const { return chunks[a_sequence >> kShift][a_sequence & (kChunk - 1)]; }
	};

	/** @brief One snapshot's per-view lists. Immutable once posted. */
	struct ViewBatchSet
	{
		std::uint64_t serial = 0;
		bool forwardOnly = false;  // fills only the forward lanes and the focus marks' candidates (actors' main lanes)
		std::array<std::vector<ViewBatch>, kViewTypes> lists;
		std::array<ViewBuckets, kViewTypes> buckets;
		// One resolved 136 B DrawSequence per drawn (object, range, view class). The recorder pushes the object word per draw.
		RenderGraph::BufferRef sequencesRef;
		std::uint32_t sequenceCount = 0;
		// Rows in the sequences are offsets from these bases (kDirectFlagRelativeRows), pushed once per list.
		std::uint64_t pipelineRowsBase = 0, materialRowsBase = 0;
		RenderGraph::BufferRef pipelineRowsRef, materialRowsRef, shadowRowsRef;
		// The first persistentSequences are in persistentArgs, the rest in sequenceArgs. Read through Args.
		std::shared_ptr<const ArgsChunks> persistentArgs;
		std::uint32_t persistentSequences = 0;
		std::vector<DrawArgs> sequenceArgs;
		// CPU copies for the pushed colour draws, split like the arguments. Read through Sequence.
		std::shared_ptr<const std::vector<DrawSequence>> ownSequences;
		/** @brief Null past the set's sequences. */
		const DrawSequence* Sequence(std::uint32_t a_sequence) const;
		/** @brief Null past the set's sequences. */
		const DrawArgs* Args(std::uint32_t a_sequence) const
		{
			if (a_sequence < persistentSequences)
				return &persistentArgs->At(a_sequence);
			a_sequence -= persistentSequences;
			return a_sequence < sequenceArgs.size() ? &sequenceArgs[a_sequence] : nullptr;
		}
		// Decal group g covers lanes [decalGroupFirst[g], decalGroupFirst[g + 1]), counted as batch * lanes + lane. Empty without decals.
		std::vector<std::uint32_t> decalGroupFirst;
		// Per geometry slot, the index buffer its sequences were resolved against (IndexContentsOf).
		std::vector<std::uint64_t> indexContents;
		std::uint64_t geometrySerial = 0;      // the same for sets with the same indexContents (IndexContentsSerial)
		std::vector<LaneRef> moverLanes;       // the lanes FrameValues writes the live spheres of
		std::shared_ptr<std::byte[]> storage;  // recycled block, returned when the set goes
		// Bound to the retirement point of every frame that draws the set, so its backing is not reused while read.
		std::shared_ptr<const org::services::PublishedBufferVersion> sequencesVersion;
		// Holds what the sequences' addresses point into.
		std::shared_ptr<const void> keep;
		std::shared_ptr<const void> shared;
		std::vector<std::uint64_t> deadBits;

		const std::vector<ViewBatch>& List(ViewType a_view) const { return lists[static_cast<std::size_t>(a_view)]; }
	};

	/** @brief The same serial for the same contents as the last call's, so the render thread can keep what it derived. Not for the render thread. */
	std::uint64_t IndexContentsSerial(const std::vector<std::uint64_t>& a_contents);

	/** @brief The live sphere column of a frame. */
	inline std::size_t LiveParity(std::uint64_t a_frameValuesSeq) { return static_cast<std::size_t>(a_frameValuesSeq & 1u); }

	/** @brief The camera a frame is drawn with, as a distance estimate needs it. */
	struct SphereCamera
	{
		bool valid = false;
		bool worldHidden = false;  // the world map hides the world
		std::array<float, 3> eye{}, forward{ 1.0f, 0.0f, 0.0f };
		float cosine = -1.0f;  // of its corner's angle from the axis
		float pixelsPerRadian = 0.0f;
	};

	/** @brief Placement spheres as a FrameValues producer left them. A slot that moves or changed owner has none, and its lanes become movers with radius -1. */
	struct SnapshotSpheres
	{
		std::uint64_t seq = 0;  // the producer's
		std::vector<std::array<float, 4>> sphere;
		std::vector<const void*> owner;
		std::vector<std::uint8_t> moving;
		SphereCamera camera;  // of the same frame, for the Streaming reader
	};

	/** @brief One view's culling inputs, the CPU equivalent of BuildDrawsLatch. */
	struct CullView
	{
		ViewType type = ViewType::Main;
		std::uint32_t viewIndex = 0;                   // a shadow slot or a reflection face
		std::array<float, 16> viewProj{};              // eye folded in, so absolute positions project directly
		std::array<std::array<float, 4>, 6> planes{};  // world space, inward, pushed out by planeMargin
		std::uint32_t planeMask = 0;
		std::uint32_t cullFlags = 0;
		std::uint32_t focusRoot = 0;  // 0 none, else root + 1
		bool frustumCull = true;      // false lets first person draw every member
		// Normalised world-space clip planes, inward, tested as spheres and pushed out by planeMargin.
		std::array<std::array<float, 4>, 6> clipPlanes{};
		// Added to a bound's radius, so rounding on absolute positions cannot cull it.
		float planeMargin = 0.0f;
		std::uint32_t excludedFeatureBits = 0;  // BuildDrawsLatch::viewExcludedFeatureBits
		std::uint32_t strictContext = 0;        // portal-strict light's place in the gate words + 1, 0 when not gated
		bool sunTest = false;                   // the colour pass's sun test (kSunTestOn)
		// The water surface's view: the mask's culls the same lanes and stamps them.
		bool noStamp = false;
		// The main list for a focus mark, culled by the frustum alone, with no portal test, fade verdicts or stamps.
		bool focusMark = false;
		// Latch-block spans the caller holds during the cull.
		const Draws::GpuCascade* cascades = nullptr;
		std::uint32_t cascadeCount = 0;
		const Draws::GpuShadowVolume* shadowVolumes = nullptr;
		std::uint32_t shadowVolumeCount = 0;
		const Draws::SunEntryProcess* sunEntry = nullptr;
		std::uint32_t sunEntryCount = 0;
		const StrictGates* strict = nullptr;
	};

	using IndirectRun = org::services::IndirectRun;  // ORGModuleServices/Passes/IndirectRuns.h

	/** @brief A draw mask's low half when every sequence of the lane is drawn. */
	inline constexpr std::uint32_t kDrawAllSequences = 0xFFFFu;

	/** @brief A batch's culled draws for one view, in the culling job's arena until the frame slot retires. */
	struct CulledBatch
	{
		const ViewBatch* batch = nullptr;
		std::uint32_t count = 0;
		const std::uint16_t* lanes = nullptr;
		const std::uint32_t* objectWords = nullptr;  // index, local shadow mask, cross-fade copy, sun miss
		// Per kept lane: bits 0-15 the sequences drawn, bits 16-31 those drawn as the LOD cross-fade copy.
		const std::uint32_t* drawMasks = nullptr;
		// The indirect runs by part: 0 the pass's draws, 1 and 2 main colour's terrain groups. Null draws the lanes directly.
		const IndirectRun* runs = nullptr;
		std::array<std::uint32_t, 4> runStart{};
	};

	/** @brief Cull jobs push and the site's late pass drains. */
	using CulledQueue = RenderGraph::Frame::EventQueue<const CulledBatch*, 1024>;

	/** @brief One per draw epoch it replaces, at the same trigger. */
	enum class Site : std::uint8_t
	{
		Shadow,        // shadow-maps.after: every shadow view and the occlusion maps
		Depth,         // depth.committed: main depth, the reflection's faces, first person's depth
		Colour,        // opaque.after: main colour and decals
		Forward,       // blended.draw: forward and refraction
		FirstPerson,   // fp.colour-render
		WaterMask,     // the water mask batch: deferred range 0
		WaterSurface,  // the water batch: deferred range 1
		kCount
	};

	/** @brief One frame's counters for the report. Pool jobs and recordings add to it at the same time (detail::Add). */
	struct FrameCounters
	{
		std::array<std::uint32_t, kViewTypes> batches{}, drawn{};
		std::array<std::uint32_t, static_cast<std::size_t>(Site::kCount)> siteRuns{}, siteEmpty{};  // siteEmpty: recorded sites that drew nothing
		std::array<double, kViewTypes> cullUs{};
		std::array<double, static_cast<std::size_t>(Site::kCount)> recordUs{};  // on the recording thread
		std::uint32_t waits = 0;                                                // recordings waiting for a batch not yet published
		std::uint32_t unsortedForward = 0;                                      // forward sorts whose upload job failed
		// Slots whose pool range moved to another buffer this frame, so their draws are skipped.
		std::uint32_t staleGeometry = 0;
		std::uint32_t binds = 0, sameBinds = 0, pushes = 0;
		std::uint32_t indirects = 0;
		// Indices per site. Every draw is one instance, so triangles are a third.
		std::array<std::uint64_t, static_cast<std::size_t>(Site::kCount)> indices{};
		// Per view type, to compare with the engine's own passes.
		std::array<std::uint64_t, kViewTypes> viewIndices{};
	};
}
