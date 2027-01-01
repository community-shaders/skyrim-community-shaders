#pragma once

// The versions a scene snapshot was recorded with. Included by Internal.h, in its order. A frame adopts the frame revision
// (RenderGraph/Frame/Revision.h).

#include "SceneRenderer/Gpu/ShapeFields.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Revision/Epochs.h"
#include "SceneRenderer/Render/Revision/RecordingIndex.h"
#include "SceneRenderer/Render/Shadow/ShadowPayload.h"
#include "Snapshot/Holders.h"
#include "Utils/Hash.h"

#include <Render/RenderGraph/RenderGraphTypes.h>

namespace org
{
	struct EpochRecording;
}

namespace SceneRenderer::Draws
{
	/** @brief The shadow view slot sizes the revision code asks the frame to make buffers for. */
	struct ShadowSlotsRequest
	{
		std::uint32_t slots = 0, sequenceDraws = 0, bucketCountWords = 0;
	};

	/** @brief A graph build number per segment. Compared whole, since a sum can stay the same while two builds change. */
	using SegmentBuilds = std::array<std::uint64_t, static_cast<std::size_t>(RenderGraphRuntime::Segment::Count)>;

	inline bool AnyNewerBuild(const SegmentBuilds& a_now, const SegmentBuilds& a_then)
	{
		for (std::size_t segment = 0; segment < a_now.size(); ++segment)
			if (a_now[segment] > a_then[segment])
				return true;
		return false;
	}

	/** @brief What a publication's draws are built from besides its tables, the main and shadow resources and the sealed set. */
	struct AheadInputs
	{
		bool main = false;  // both main epochs can be built
		bool shadow = false;
		std::array<bool, kShadowModeCount> shadowModes{};
		std::array<ModeRasterStates, kShadowModeCount> shadowRasterStates{};
		bool operator==(const AheadInputs&) const = default;
	};

	/** @brief The frame state a scene revision reads, as the render thread last posted it. Immutable once posted. */
	struct RevisionInputs
	{
		std::uint64_t generation = 0;
		// Setup can replace them mid-frame.
		std::shared_ptr<Resources> main;
		std::shared_ptr<ShadowResources> shadow;
		std::shared_ptr<SceneBuffers> scene;
		// The build each segment's recordings are of: its staged one if any, else its attached one.
		SegmentBuilds epochBuilds{};
		// The same for DCLF's segments, and 0 for the others, whose builds do not invalidate DCLF's recordings.
		SegmentBuilds dclfBuilds{};
		rhi::DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		std::uint32_t shadowRasterStates = 0;  // DrawPipelines::ShadowRasterStateCount
		std::uint32_t shadowCandidates = 0;
		std::vector<ShadowViewLayout> occlusionLayouts;
		std::vector<ShadowViewLayout> shadowPlacements;
		// The placements the last shadow epoch drew.
		std::uint64_t shadowActiveViews = 0;
		std::array<bool, 2> mainKnown{};
		std::array<MainViewport, 2> viewport{};
		std::array<FrameBlockSizes, 2> blockSizes{};
		std::array<ViewInputs, kViews> views;
		// Feature resource sizes, such as TreeLod's and Portals', that the scene tables also size by.
		Extensions::SceneResourceInputs resourceInputs{};
		// The frame row sets' posted rows, by registration.
		std::vector<std::uint32_t> poolRows;
		std::shared_ptr<const ShadowSlotBuffers> shadowSlots;
		bool asyncEpochs = false;
		// A switch makes every recording again, and the adopted revision runs its own until then.
		org::RecordingTimestampMode timestampMode = org::RecordingTimestampMode::Off;
		// Weak, so a posted input keeps no graph's uploader alive.
		std::weak_ptr<org::runtime::IUploadService> uploads;
		// Only some epochs have passes then, so the revision records only those.
		bool cpuPipeline = false;
		// A revision is made only once every build of this state is staged or attached. Before that it would record the old graphs.
		std::shared_ptr<const BuildState> build;
		// The frame's versions the recordings name (Frame::Revision::NextFragmentVersions): a frame revision's pending ones while it has DCLF
		// epochs in its closure, else null for the adopted ones. The serial tags the snapshot.
		std::shared_ptr<const org::IResourceVersions> frameVersions;
		std::uint64_t frameVersionsSerial = 0;
		AheadInputs ahead;

		/** @brief What makes a post new (ShapeFields.h). The structured binding doesn't compile until a new member is added here. The generations only number the posts. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [generation_, main_, shadow_, scene_, epochBuilds_, dclfBuilds_, resourceHeap_, samplerHeap_, shadowRasterStates_,
				shadowCandidates_, occlusionLayouts_, shadowPlacements_, shadowActiveViews_, mainKnown_, viewport_, blockSizes_, views_, resourceInputs_, poolRows_,
				shadowSlots_, asyncEpochs_, timestampMode_, uploads_, cpuPipeline_, build_, frameVersions_, frameVersionsSerial_, ahead_] = *this;
			return std::make_tuple(FieldOf("main", main_), FieldOf("shadow", shadow_), FieldOf("scene", scene_), FieldOf("dclfBuilds", dclfBuilds_),
				FieldOf("resourceHeap", resourceHeap_), FieldOf("samplerHeap", samplerHeap_), FieldOf("shadowRasterStates", shadowRasterStates_),
				FieldOf("shadowCandidates", shadowCandidates_), FieldOf("occlusionLayouts", occlusionLayouts_), FieldOf("shadowPlacements", shadowPlacements_),
				FieldOf("shadowActiveViews", shadowActiveViews_), FieldOf("mainKnown", mainKnown_), FieldOf("viewport", viewport_), FieldOf("blockSizes", blockSizes_),
				FieldOf("views", views_), FieldOf("resourceInputs", resourceInputs_), FieldOf("poolRows", poolRows_), FieldOf("shadowSlots", shadowSlots_),
				FieldOf("asyncEpochs", asyncEpochs_), FieldOf("timestampMode", timestampMode_), FieldOf("uploads", uploads_), FieldOf("cpuPipeline", cpuPipeline_), FieldOf("build", build_),
				FieldOf("frameVersionsSerial", frameVersionsSerial_), FieldOf("ahead", ahead_),
				// It goes once its revision is adopted, under the same serial. Otherwise it would hold every texture the revision made.
				FieldOf("frameVersions", frameVersions_), FieldOf<Ignored>("epochBuilds", epochBuilds_), FieldOf<Ignored>("generation", generation_));
		}
	};

	/** @brief A hash of the other frame-moved values the requirement pass reads. The render thread wakes the builder when it moves. */
	std::uint64_t VolatileInputs(const RevisionInputs& a_inputs);

	/** @brief A latch layout's key in the scene's set. */
	template <class Layout>
	std::uint64_t LatchLayoutKey(const Layout& a_layout)
	{
		static_assert(std::is_trivially_copyable_v<Layout> && sizeof(Layout) % sizeof(std::uint32_t) == 0);
		std::array<std::uint32_t, sizeof(Layout) / sizeof(std::uint32_t)> words;
		std::memcpy(words.data(), &a_layout, sizeof(Layout));
		Util::Fnv1a key;
		for (const std::uint32_t word : words)
			key.Mix(word);
		return key.Value();
	}

	/** @brief The producer's latch blocks in the scene's set. A new layout gets a new block, so a frame in flight keeps the one it adopted. */
	struct RevisionLatchHandles
	{
		// mainLatched: depth, then colour.
		LatchHandle main;
		std::array<LatchHandle, 2> mainLatched;
		LatchHandle shadow, shadowZeros, shadowLatched;
		std::array<LatchHandle, kViews> views, viewZeros;
		[[nodiscard]] explicit operator bool() const { return static_cast<bool>(main); }
	};

	/** @brief The producer's latch layouts, which only grow. The sealed set owns the blocks. */
	struct RevisionLatchLayouts
	{
		// Outlives any one set of main resources.
		MainLatchLayout main{ .cascades = kInitialSunCascades, .shadowVolumes = kInitialShadowVolumes };
		ShadowLatchLayout shadow;
		bool shadowLaidOut = false;
		std::array<ViewLatchLayout, kViews> views;
		std::array<bool, kViews> viewsLaidOut{};
	};

	/** @brief The shapes the producer made last. */
	struct MadeShapes
	{
		std::array<std::shared_ptr<const PassFrame>, 2> main;  // per segment
		// The base shape, then one variant per set of active views.
		std::vector<std::shared_ptr<const ShadowFrame>> shadow;
		std::array<std::shared_ptr<const ViewFrame>, kViews> views;
	};

	/** @brief Buckets per shadow map row and rasterizer state. Valid while the lookups and the shadow pipeline set are unchanged. */
	struct RowBucketsCache
	{
		std::uint64_t lookups = 0;
		std::uint32_t generation = 0;
		std::shared_ptr<const void> version;
		std::array<std::vector<std::optional<RowBuckets>>, kShadowModeCount> rows;  // by mode, then state
	};

	/**
	 * @brief Host data for one epoch's recording. composed names DCLF's buffers and the frame versions of the inputs, if any, so CS
	 * textures' new versions are recorded against before the frame revision adopts them.
	 */
	struct EpochRevisionData final : org::IHostExecutionData
	{
		std::shared_ptr<const NamedVersions> versions;
		mutable std::shared_ptr<const org::IResourceVersions> composed;
		RevisionShapes shapes;

		/**
		 * @brief Once everything asked for with it is recorded: drops the frame's set, which names every texture its revision made. The
		 * recording itself holds the versions it bound.
		 */
		void Recorded() const { composed.reset(); }

		const void* TryGet(std::type_index a_type) const noexcept override
		{
			if (a_type == typeid(RevisionShapes))
				return &shapes;
			if (a_type == typeid(NamedVersions))
				return versions.get();
			if (a_type == typeid(org::IResourceVersions))
				return composed ? composed.get() : static_cast<const org::IResourceVersions*>(versions.get());
			return nullptr;
		}
	};

	/** @brief The shadow epoch's shapes in a revision, one recording each. */
	struct ShadowVariants
	{
		std::vector<std::shared_ptr<const ShadowFrame>> shapes;
	};
	/**
	 * @brief An epoch's recordings for a revision: its own variants times the subsets of absent hosted epochs. Index 0 has every hosted
	 * epoch present. The depth epoch hosting two views has 2 x 4 = 8.
	 */
	struct RevisionRecordings
	{
		std::vector<std::shared_ptr<const org::EpochRecording>> recordings;
		std::uint32_t hosted = 0;
		std::size_t Variants() const { return recordings.size() >> std::popcount(hosted); }
		bool Carries(std::uint32_t a_epoch) const { return a_epoch < 32 && ((hosted >> a_epoch) & 1); }
		/** @brief Own variant a_variant where only the hosted epochs in a_drawn record work. */
		std::size_t IndexOf(std::size_t a_variant, std::uint32_t a_drawn) const
		{
			return RecordingIndex(hosted, Variants(), a_variant, a_drawn);
		}
	};
	/** @brief An epoch's shape, in the member its ShapeKind names. */
	struct EpochShape
	{
		std::shared_ptr<const PassFrame> main;
		std::shared_ptr<const ShadowVariants> shadow;
		std::shared_ptr<const ViewFrame> view;
		explicit operator bool() const { return main || shadow || view; }
		bool operator==(const EpochShape&) const = default;
	};
	/**
	 * @brief What a scene's frames draw with. The snapshot builder writes it until its recordings are in, and a snapshot carries it
	 * unchanged from then on.
	 */
	struct SceneRevision
	{
		std::shared_ptr<const NamedVersions> versions;
		std::shared_ptr<const MainLayout> layout;
		SegmentBuilds builds{};               // RevisionInputs::dclfBuilds
		std::uint64_t frameVersions = 0;      // RevisionInputs::frameVersionsSerial
		std::vector<std::uint32_t> poolRows;  // RevisionInputs::poolRows, which its versions were sized from
		// By epoch. One that shares a shape holds its source's.
		std::array<EpochShape, kMaxEpochs> shapes;
		std::array<std::shared_ptr<const RevisionRecordings>, kMaxEpochs> recordings;  // null for an epoch that records nothing
	};
	/** @brief An epoch's part of the selected revision. Coverage was decided before the engine drew, so a commit trusts it. */
	struct EpochRevision
	{
		EpochShape shape;
		std::shared_ptr<const RevisionRecordings> recordings;
		// In a CPU frame the direct sites draw from the shape, so it may have no recordings.
		explicit operator bool() const { return shape && (CpuFrame() || (recordings && !recordings->recordings.empty())); }
	};
}
