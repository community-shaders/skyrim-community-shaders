#pragma once

#include "RenderGraph/Frame/EpochRecordings.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Payload/KeptStores.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Revision.h"
#include "SceneRenderer/Render/Shadow/ShadowPayload.h"

#include <optional>
#include <string>

namespace SceneRenderer
{
	struct ImplProducer
	{
		/** @brief What a revision's main shapes need from the frame's captures, per segment. */
		struct MainEpochInputs
		{
			std::array<bool, 2> known{};
			std::array<MainViewport, 2> viewport{};
			std::array<FrameBlockSizes, 2> blockSizes{};
		} mainEpochInputs;
		/** @brief The snapshot builder's. Its only inputs are RevisionInputs and its request. */
		struct RevisionProducer
		{
			RevisionInputs inputs;
			std::uint32_t frame = 0;
			RevisionLatchLayouts latches;
			RevisionLatchHandles latchHandles;
			MadeShapes made;
			std::vector<ShadowViewLayout> occlusionLayouts;
			// Recent sets of shadow views in use, newest first. Each gets its own recording variant.
			std::vector<std::uint64_t> recentActiveViews;
			DrawBoundStore drawBound;
			IndexPool::Bound poolBound;
			RowBucketsCache rowBuckets;
			MainLayout mainLayout;
			// The builds a frame request was made at, until a newer one. Sealing before that would record without its declarations.
			std::optional<SegmentBuilds> buildWantedAfter;
		} producer;
		/** @brief Posted by the render thread, taken at each make's start. */
		org::async::LatestSlot<RevisionInputs> revisionInputsSlot;
		RevisionInputs postedInputs;        // the render thread's
		std::uint64_t postedVolatiles = 0;  // the render thread's: VolatileInputs at its last post
		/** @brief Served at the build point, before its build. */
		org::async::LatestSlot<ShadowSlotsRequest> shadowSlotsSlot;
		/**
		 * @brief The snapshot builder's scene revisions, one at a time. A recording needs exactly its shape and versions, so an unchanged
		 * epoch keeps the last recording and any other is recorded on ORG's host thread.
		 */
		struct SceneRevisions
		{
			SealedSet sealed;
			std::shared_ptr<const MainLayout> layout;
			std::shared_ptr<SceneRevision> made;  // the last one assembled
			// Why the last make sealed nothing (DescribeBuilderWait).
			const char* waitsFor = "";
			// Paces the log lines on makes that sealed nothing because the host no longer records on a build their inputs name (StaleInputBuild).
			std::uint64_t staleBuildWaits = 0;
			// By epoch: dropped recordings, which pace the log lines. Written by completions on ORG's host thread.
			std::array<std::atomic<std::uint64_t>, kMaxEpochs> dropped{};
			// The frame owns everything from here on.
			// Since the last report.
			std::array<std::uint64_t, kMaxEpochs> unrevised{}, latchClamped{};
			std::array<EpochVerdict, kMaxEpochs> verdicts{};  // DecideEpochCoverage's
			/** @brief What an epoch's recordings are for, besides the versions and builds, whose change empties the caches. */
			struct RecordingInputs
			{
				std::vector<EpochShape> shapes;  // its own, then each hosted epoch's
				std::uint32_t hosted = 0;        // which epochs those are
				org::RecordingTimestampMode timestampMode = org::RecordingTimestampMode::Off;
				friend bool operator==(const RecordingInputs&, const RecordingInputs&) = default;
			};
			struct RecordingInputsHash
			{
				std::uint64_t operator()(const RecordingInputs& a_inputs) const
				{
					Util::Fnv1a hash;
					hash.Mix(static_cast<std::uint64_t>(a_inputs.timestampMode));
					hash.Mix(a_inputs.hosted);
					for (const auto& shape : a_inputs.shapes)
						for (const void* part : { static_cast<const void*>(shape.main.get()), static_cast<const void*>(shape.shadow.get()), static_cast<const void*>(shape.view.get()) })
							hash.Mix(part);
					return hash.Value();
				}
			};
			// The current inputs and the last ones.
			static constexpr std::size_t kRecordingsKept = 2;
			// An entry's payload is its recordings as a revision holds them, made once they are in. The builder looks up and adds.
			using RecordingCache = ::RenderGraph::Frame::EpochRecordings::Cache<RecordingInputs, kRecordingsKept,
				::RenderGraph::Frame::EpochRecordings::AfterDrop::AskAgain, RecordingInputsHash, std::shared_ptr<const RevisionRecordings>>;
			std::array<RecordingCache, kMaxEpochs> recordingCaches;
			std::array<RecordingCache::EntryPtr, kMaxEpochs> waits;  // what made still lacks
		} revisions;
		/** @brief Requests not yet completed. The build point releases unsubmitted tickets for them. The last one to complete wakes the builder. */
		std::atomic<std::uint32_t> recordingsOutstanding{ 0 };
		std::uint64_t revisionShapesKey = 0;  // a hash of what the shapes are made from. They are remade only when it moves
		// Only outgrowing the casting bound remakes the shapes.
		std::uint64_t shadowBoundChecked = ~0ull, shadowBoundOutgrown = 0;
	};
}
