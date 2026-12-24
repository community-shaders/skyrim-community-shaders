#pragma once

#include "SceneRenderer/Gpu/ShapeFields.h"
#include "Utils/Hash.h"

// What a scene revision is made from and what it holds. Included by Internal.h, in its order.

namespace org
{
	struct EpochRecording;
}

namespace SceneRenderer::Draws
{
	/** @brief The shadow view slot sizes the revision code asks the frame to make buffers for. The latest request wins. */
	struct ShadowSlotsRequest
	{
		std::uint32_t slots = 0, sequenceDraws = 0, bucketCountWords = 0;
	};

	/** @brief A graph build number per segment. Compared whole: a sum can stay the same while two segments' builds change. */
	using SegmentBuilds = std::array<std::uint64_t, static_cast<std::size_t>(RenderGraphRuntime::Segment::Count)>;

	/** @brief Whether any segment's build in a_now is newer than in a_then. */
	inline bool AnyNewerBuild(const SegmentBuilds& a_now, const SegmentBuilds& a_then)
	{
		for (std::size_t segment = 0; segment < a_now.size(); ++segment)
			if (a_now[segment] > a_then[segment])
				return true;
		return false;
	}

	/**
	 * @brief The frame state a scene revision reads, as the render thread last posted it. Immutable once posted, and the latest wins.
	 * The revision reads only this copy, never the live frame state.
	 */
	struct RevisionInputs
	{
		std::uint64_t generation = 0;
		// Setup can replace the main resources mid-frame. mainGeneration moves when it does.
		std::shared_ptr<Resources> main;
		std::uint64_t mainGeneration = 0;
		std::shared_ptr<ShadowResources> shadow;
		std::shared_ptr<SceneBuffers> scene;
		// Each segment's own build, which is what its recordings are of: its staged build while one is staged, else its attached one.
		SegmentBuilds epochBuilds{};
		// The same for DCLF's segments only, 0 for the others, whose builds do not invalidate DCLF's recordings.
		SegmentBuilds dclfBuilds{};
		rhi::DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		bool claims = false;       // !IndirectDraws::Failed
		std::uint32_t shadowRasterStates = 0;  // DrawPipelines::ShadowRasterStateCount
		std::uint32_t shadowCandidates = 0;
		std::vector<ShadowViewLayout> occlusionLayouts;
		std::vector<ShadowViewLayout> shadowPlacements;
		// The placements the last shadow epoch drew.
		std::uint64_t shadowActiveViews = 0;
		// The placements a frame may leave undrawn because their maps keep an earlier draw.
		std::uint64_t shadowHoldableViews = 0;
		std::array<bool, 2> mainKnown{};
		std::array<MainViewport, 2> viewport{};
		std::array<FrameBlockSizes, 2> blockSizes{};
		std::array<ViewInputs, kViews> views;
		// Feature scene resource sizes, such as TreeLod and Portals, that the scene tables also size by.
		Extensions::SceneResourceInputs resourceInputs{};
		// The frame row sets' posted rows, by registration (Extensions::PostFrameRowSetRows).
		std::vector<std::uint32_t> poolRows;
		std::shared_ptr<const ShadowSlotBuffers> shadowSlots;
		bool asyncEpochs = false;
		// Weak so that no posted input keeps a graph's uploader alive.
		std::weak_ptr<org::runtime::IUploadService> uploads;
		// With the CPU pipeline only some epochs have passes, so the revision records only those.
		bool cpuPipeline = false;
		// A revision is made only once every build of this state is staged or attached. Before that, a recording would be of the old graphs.
		std::shared_ptr<const BuildState> build;
		// The frame's versions the recordings name besides DCLF's buffers (Frame::Revision::FrameVersionsFor): a frame revision's
		// pending ones while it has DCLF epochs in its closure, else null for the adopted ones. The serial tags the snapshot.
		std::shared_ptr<const org::IResourceVersions> frameVersions;
		std::uint64_t frameVersionsSerial = 0;

		/** @brief What makes a post new (ShapeFields.h). A member added above must be added here. The generations only number the posts. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [generation_, main_, mainGeneration_, shadow_, scene_, epochBuilds_, dclfBuilds_, resourceHeap_, samplerHeap_, claims_, shadowRasterStates_,
				shadowCandidates_, occlusionLayouts_, shadowPlacements_, shadowActiveViews_, shadowHoldableViews_, mainKnown_, viewport_, blockSizes_, views_, resourceInputs_, poolRows_,
				shadowSlots_, asyncEpochs_, uploads_, cpuPipeline_, build_, frameVersions_, frameVersionsSerial_] = *this;
			return std::make_tuple(FieldOf("main", main_), FieldOf("shadow", shadow_), FieldOf("scene", scene_), FieldOf("dclfBuilds", dclfBuilds_),
				FieldOf("resourceHeap", resourceHeap_), FieldOf("samplerHeap", samplerHeap_), FieldOf("claims", claims_), FieldOf("shadowRasterStates", shadowRasterStates_),
				FieldOf("shadowCandidates", shadowCandidates_), FieldOf("occlusionLayouts", occlusionLayouts_), FieldOf("shadowPlacements", shadowPlacements_),
				FieldOf("shadowActiveViews", shadowActiveViews_), FieldOf("shadowHoldableViews", shadowHoldableViews_), FieldOf("mainKnown", mainKnown_), FieldOf("viewport", viewport_), FieldOf("blockSizes", blockSizes_),
				FieldOf("views", views_), FieldOf("resourceInputs", resourceInputs_), FieldOf("poolRows", poolRows_), FieldOf("shadowSlots", shadowSlots_),
				FieldOf("asyncEpochs", asyncEpochs_), FieldOf("uploads", uploads_), FieldOf("cpuPipeline", cpuPipeline_), FieldOf("build", build_),
				FieldOf("frameVersionsSerial", frameVersionsSerial_),
				// The set goes once its revision is adopted, under the same serial. Kept here, it would hold every texture the revision made.
				FieldOf("frameVersions", frameVersions_), FieldOf<Ignored>("epochBuilds", epochBuilds_), FieldOf<Ignored>("generation", generation_),
				FieldOf<Ignored>("mainGeneration", mainGeneration_));
		}
	};

	/**
	 * @brief A hash of the frame-moved values the requirement pass reads besides the inputs and the publication. The render thread
	 * wakes the builder when it moves.
	 */
	std::uint64_t VolatileInputs(const RevisionInputs& a_inputs);

	/** @brief A latch layout's key in the scene's set. A different layout gets a different block. */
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

	/**
	 * @brief The revision producer's latch blocks in the scene's set. A layout change gets a new block at the next seal, so a frame
	 * in flight keeps the block it adopted.
	 */
	struct RevisionLatchHandles
	{
		// mainLatched is per segment, depth then colour.
		LatchHandle main;
		std::array<LatchHandle, 2> mainLatched;
		LatchHandle shadow, shadowZeros, shadowLatched;
		std::array<LatchHandle, kViews> views, viewZeros;
		[[nodiscard]] explicit operator bool() const { return static_cast<bool>(main); }
	};

	/** @brief The revision producer's latch layouts. They only grow, and the blocks themselves belong to the sealed set. */
	struct RevisionLatchLayouts
	{
		MainLatchLayout main;
		bool mainLaidOut = false;
		ShadowLatchLayout shadow;
		bool shadowLaidOut = false;
		std::array<ViewLatchLayout, kViews> views;
		std::array<bool, kViews> viewsLaidOut{};
	};

	/** @brief The shapes the revision producer made last. */
	struct MadeShapes
	{
		std::array<std::shared_ptr<const PassFrame>, 2> main;  // per segment
		// The shadow epoch's base shape first, then one variant per set of active views.
		std::vector<std::shared_ptr<const ShadowFrame>> shadow;
		std::array<std::shared_ptr<const ViewFrame>, kViews> views;
	};

	/**
	 * @brief Cached buckets per shadow map row and rasterizer state. Valid while the lookups and the shadow pipeline set are
	 * unchanged.
	 */
	struct RowBucketsCache
	{
		std::uint64_t lookups = 0;
		std::uint32_t generation = 0;
		std::shared_ptr<const void> version;
		std::array<std::vector<std::optional<RowBuckets>>, kShadowModeCount> rows;  // by mode, then state
	};

	/**
	 * @brief Host data for one epoch's recording: the revision's versions and the epoch's shape. composed names DCLF's buffers and
	 * the frame's versions (RevisionInputs::frameVersions) when there are frame versions to name, so a CS texture's new version is
	 * recorded against before the frame revision adopts it.
	 */
	struct EpochRevisionData final : org::IHostExecutionData
	{
		std::shared_ptr<const NamedVersions> versions;
		mutable std::shared_ptr<const org::IResourceVersions> composed;
		RevisionShapes shapes;

		/**
		 * @brief Once everything asked for with it is recorded: lets go of the frame's versions. A recording keeps its data for as long as it
		 * is used, and the frame's set names every texture its revision made, also those this epoch never binds. The recording itself
		 * holds the versions it bound.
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
	 * @brief An epoch's recordings for a revision, one per own variant times one per subset of absent hosted epochs.
	 * Index 0 has every hosted epoch present. The depth epoch hosting two views has 2 x 4 = 8 recordings.
	 */
	struct RevisionRecordings
	{
		std::vector<std::shared_ptr<const org::EpochRecording>> recordings;
		std::uint32_t hosted = 0;
		/** @brief The number of the host's own variants. */
		std::size_t Variants() const { return recordings.size() >> std::popcount(hosted); }
		/** @brief Whether the recordings include hosted epoch a_epoch's passes. */
		bool Carries(std::uint32_t a_epoch) const { return a_epoch < 32 && ((hosted >> a_epoch) & 1); }
		/** @brief The recording of own variant a_variant where only the hosted epochs in a_drawn record work. */
		std::size_t IndexOf(std::size_t a_variant, std::uint32_t a_drawn) const
		{
			std::size_t absent = 0, dimension = 0;
			for (std::uint32_t rest = hosted; rest; rest &= rest - 1, ++dimension)
				if (!(a_drawn & rest & (0u - rest)))
					absent |= std::size_t(1) << dimension;
			return a_variant + Variants() * absent;
		}
	};
	/**
	 * @brief An epoch's part of the selected revision. A commit trusts the shape and recording, because coverage was decided before
	 * the engine drew.
	 */
	struct EpochRevision
	{
		std::shared_ptr<const org::async::RevisionFragment> shape;
		std::shared_ptr<const RevisionRecordings> recordings;
		// With the CPU pipeline nothing is recorded and the direct sites draw from the shape.
		// Without it the direct sites still draw the forward families.
		bool direct = false;
		explicit operator bool() const { return shape && (direct || (recordings && !recordings->recordings.empty())); }
	};
}
