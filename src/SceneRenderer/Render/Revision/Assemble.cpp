// Assembles a scene revision on the snapshot builder, and submits the selected one on the render thread.

#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/Zones.h"

#include "RenderGraph/Frame/EpochRecordings.h"

#include <ORGModuleServices/ComposedVersions.h>

#include <OpenRenderGraph/Host/EpochBuilds.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <optional>

namespace SceneRenderer
{
	namespace
	{
		/** @brief a_old when the shape is the same, so its recording stays valid. */
		template <class Frame>
		std::shared_ptr<const Frame> Kept(const std::shared_ptr<const Frame>& a_old, const std::shared_ptr<const Frame>& a_made)
		{
			if (a_old && a_made && a_old->SameShape(*a_made)) {
				if (DCLF::Diagnostics::Observe().parity)
					if (const char* field = DifferingField(*a_old, *a_made, true)) {
						static std::uint32_t s_logged = 0;  // the builder's
						if (s_logged++ < 8)
							logger::error("[DCLF] a kept shape has another \"{}\" than the one made now, though the fields that imply it are equal <- DIFFER", field);
					}
				return a_old;
			}
			// A copy, since live recordings are prepared against the identity of the live shape.
			return std::make_shared<const Frame>(*a_made);
		}

		using Revisions = ImplProducer::SceneRevisions;
		using RecordingCache = Revisions::RecordingCache;

		/** @brief Brings a_shapes, the last revision's, up to date with the shapes made now. */
		void AssembleShapes(std::array<EpochShape, kMaxEpochs>& a_shapes, const MadeShapes& a_made)
		{
			for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs; ++e) {
				const auto& traits = EpochTraitsOf(e);
				auto& shape = a_shapes[e];
				if (traits.sharesWith != kNoEpoch) {
					shape = a_shapes[traits.sharesWith];
				} else if (traits.shape == ShapeKind::Main) {
					if (const auto& made = a_made.main[traits.index])
						shape.main = Kept<PassFrame>(shape.main, made);
				} else if (traits.shape == ShapeKind::Shadow) {
					const auto& made = a_made.shadow;
					if (made.empty())
						continue;
					const auto& old = shape.shadow;
					auto variants = std::make_shared<ShadowVariants>();
					for (std::size_t v = 0; v < made.size(); ++v)
						variants->shapes.push_back(Kept<ShadowFrame>(old && v < old->shapes.size() ? old->shapes[v] : nullptr, made[v]));
					if (!old || old->shapes != variants->shapes)
						shape.shadow = std::move(variants);
				} else if (const auto& made = a_made.views[traits.index]) {
					shape.view = Kept<ViewFrame>(shape.view, made);
				} else if (Extensions::Views().views[traits.index].shape.OverMainView()) {
					// Without a new shape, a view over the main targets loses its last one and any other keeps it.
					shape.view = nullptr;
				}
			}
		}

		/** @brief A segment whose build in the inputs is not the one its epoch records on now. */
		struct StaleBuild
		{
			RenderGraphRuntime::Segment segment{};
			std::uint64_t named = 0;  // the build the inputs name
			org::EpochBuilds builds;  // the host's attached and staged builds
		};

		/**
		 * @brief The first DCLF segment whose build in a_inputs is not the one the host records on now: the staged one, else the attached one.
		 * Staging freezes the attached graph, so the host drops recordings asked on it.
		 */
		std::optional<StaleBuild> StaleInputBuild(const org::GraphHost& a_host, const RevisionInputs& a_inputs)
		{
			for (std::size_t segment = 0; segment < a_inputs.epochBuilds.size(); ++segment) {
				const auto kind = static_cast<RenderGraphRuntime::Segment>(segment);
				if (!SceneRenderer::IsDclfSegment(kind))
					continue;
				const auto builds = a_host.BuildsOf(RenderGraphRuntime::EpochOf(kind));
				const std::uint64_t recordsOn = builds.staged ? builds.staged : builds.attached;
				if (a_inputs.epochBuilds[segment] != recordsOn)
					return StaleBuild{ kind, a_inputs.epochBuilds[segment], builds };
			}
			return std::nullopt;
		}

		/** @brief The first few of something, then every 100th. */
		constexpr bool LoggedAtPace(std::uint64_t a_count, std::uint64_t a_first = 4)
		{
			return a_count <= a_first || a_count % 100 == 0;
		}

		/** @brief Asks for an epoch's recordings. The last one of a revision to settle wakes the builder. Null when async epochs were stopped. */
		RecordingCache::EntryPtr RequestRecordings(org::GraphHost& a_host, Revisions& a_rv, std::atomic<std::uint32_t>& a_outstanding, std::uint32_t a_epoch,
			const std::shared_ptr<const NamedVersions>& a_versions, const RevisionInputs& a_frame, Revisions::RecordingInputs a_key, std::uint64_t a_use)
		{
			const auto& shape = a_key.shapes.front();
			// DCLF's buffers first, then the frame's versions: a frame revision's pending textures while one with DCLF epochs is in preparation.
			// New ones make every epoch record again.
			std::shared_ptr<const org::IResourceVersions> composed;
			if (a_frame.frameVersions)
				composed = std::make_shared<const org::services::ComposedVersions>(
					std::initializer_list<std::shared_ptr<const org::IResourceVersions>>{ a_versions, a_frame.frameVersions });
			std::vector<std::shared_ptr<const org::IHostExecutionData>> requests;
			std::vector<std::shared_ptr<const EpochRevisionData>> recordedFor;
			auto request = [&](auto&& a_fill) {
				auto data = std::make_shared<EpochRevisionData>();
				data->versions = a_versions;
				data->composed = composed;
				a_fill(data->shapes);
				recordedFor.push_back(data);
				requests.push_back(std::move(data));
			};
			const auto& traits = EpochTraitsOf(a_epoch);
			if (traits.shape == ShapeKind::Main) {
				// A set of variants per subset of absent hosted views, so a frame records nothing for an absent view. The layout must match
				// RevisionRecordings::IndexOf.
				std::array<std::pair<std::size_t, std::shared_ptr<const ViewFrame>>, kMaxEpochs> hosted{};
				std::uint32_t dimensions = 0;
				for (std::uint32_t h = 0; h < kMaxEpochs; ++h)
					if ((a_key.hosted >> h) & 1) {
						hosted[dimensions] = { EpochTraitsOf(h).index, a_key.shapes[1 + dimensions].view };
						++dimensions;
					}
				for (std::uint32_t absent = 0; absent < (1u << dimensions); ++absent) {
					auto fill = [&](RevisionShapes& a_shapes, bool a_withoutIndexPool) {
						a_shapes.main[traits.index] = shape.main;
						a_shapes.depthWithoutIndexPool = a_withoutIndexPool;
						for (std::uint32_t d = 0; d < dimensions; ++d)
							if (!((absent >> d) & 1))
								a_shapes.views[hosted[d].first] = hosted[d].second;
					};
					request([&](RevisionShapes& a_shapes) { fill(a_shapes, false); });
					// Without the index pool dispatch, so a frame with no range to upload records no zero-group copy.
					if (traits.index == kDepthShape && traits.sharesWith == kNoEpoch)
						request([&](RevisionShapes& a_shapes) { fill(a_shapes, true); });
				}
			} else if (traits.shape == ShapeKind::View)
				request([&](RevisionShapes& a_shapes) { a_shapes.views[traits.index] = shape.view; });
			else
				for (const auto& variant : shape.shadow->shapes)
					request([&](RevisionShapes& a_shapes) { a_shapes.shadow = variant; });
			// The build the inputs name, the staged one while one is staged. It attaches with the snapshot.
			const std::uint64_t buildGeneration = a_frame.epochBuilds[static_cast<std::size_t>(traits.segment)];
			const auto epoch = RenderGraphRuntime::EpochOf(traits.segment);
			auto& cache = a_rv.recordingCaches[a_epoch];
			// The cache keeps the recordings of the host's attached and staged builds, read here on the builder thread.
			auto entry = cache.Add(a_host, epoch, std::move(a_key), a_use, requests.size());
			auto& drops = a_rv.dropped[a_epoch];
			a_outstanding.fetch_add(1, std::memory_order_acq_rel);
			// On ORG's host thread. After a drop or a recording on another graph build the next make asks again. A real error has already
			// stopped the game in the service.
			auto what = fmt::format("DCLF's {} epoch", traits.name);
			auto settled = [&drops, &a_outstanding, what, buildGeneration, a_use, recordedFor = std::move(recordedFor)](const RecordingCache::Status& a_status) {
				for (const auto& data : recordedFor)
					data->Recorded();
				if (!a_status.Ready() && a_status.dropped)
					if (const auto count = drops.fetch_add(1, std::memory_order_relaxed) + 1; LoggedAtPace(count))
						logger::info("[DCLF] {}: the recording asked on graph build {} for the revision of frame {} was dropped: {} ({} drops in all)", what,
							buildGeneration, a_use, a_status.error, count);
				if (a_outstanding.fetch_sub(1, std::memory_order_acq_rel) == 1)
					WakeSnapshotBuilder();
			};
			if (cache.Post(a_host, entry, epoch, std::move(requests), buildGeneration, org::RunRef::kNoCopy, std::move(what), std::move(settled)) == ::RenderGraph::Frame::EpochRecordings::Posting::Refused) {
				// Async epochs stopped. What was posted still settles, and nothing waits for it.
				cache.EraseIf([&](const RecordingCache::Entry& a_kept) { return &a_kept == entry.get(); });
				return nullptr;
			}
			return entry;
		}
	}

	bool IndirectDraws::Impl::AssembleRevision(std::uint32_t a_frame)
	{
		DCLF_ZONE("CS.DCLF.AssembleRevision");
		auto& rv = revisions;
		// Recording now would use the graph that the build we asked for is about to replace.
		if (producer.buildWantedAfter && !AnyNewerBuild(producer.inputs.dclfBuilds, *producer.buildWantedAfter)) {
			rv.waitsFor = "a graph build it asked for";
			return false;
		}
		// The host no longer records on a build the inputs name. The render thread posts inputs with the staged builds right after staging
		// them, which wakes the builder. The frame keeps its last scene meanwhile.
		auto* host = RenderGraphRuntime::Get().Host();
		if (host)
			if (const auto stale = StaleInputBuild(*host, producer.inputs)) {
				rv.waitsFor = "inputs that name the staged builds";
				if (LoggedAtPace(++rv.staleBuildWaits, 8))
					logger::info(
						"[DCLF] the revision of frame {} waits for new inputs: they name the {} segment's build {}, and the host records it on "
						"build {} now (attached {}, staged {}); the inputs posted after the staging wake the builder ({} such waits in all)",
						a_frame, RenderGraphRuntime::SegmentName(stale->segment), stale->named, stale->builds.staged ? stale->builds.staged : stale->builds.attached,
						stale->builds.attached, stale->builds.staged, rv.staleBuildWaits);
				return false;
			}
		producer.buildWantedAfter.reset();
		auto next = std::make_shared<SceneRevision>();
		next->versions = rv.sealed.named;
		next->layout = rv.layout;
		next->builds = producer.inputs.dclfBuilds;
		next->frameVersions = producer.inputs.frameVersionsSerial;
		next->poolRows = producer.inputs.poolRows;
		if (rv.made)
			next->shapes = rv.made->shapes;
		// A recording belongs to its versions and its graph build, so with new ones every epoch records again. No older recording is looked
		// up any more, and each holds its set's buffer versions. The revisions the frame still runs keep their own references.
		if (const auto& last = rv.made; !last || last->versions != next->versions || last->builds != next->builds || last->frameVersions != next->frameVersions)
			for (auto& cache : rv.recordingCaches)
				(void)cache.EraseIf([](const RecordingCache::Entry&) { return true; });
		AssembleShapes(next->shapes, producer.made);
		rv.waits = {};

		// Keep a recording while its inputs are exactly this revision's. A dropped one is asked for again: the host can record on the same
		// build again once the graph staged over it is given up, and nothing in the key tells the two apart.
		const bool recordable = host && producer.inputs.asyncEpochs;
		for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs; ++e) {
			const auto& traits = EpochTraitsOf(e);
			const auto& shape = next->shapes[e];
			// Nothing to record for an epoch that has no CPU pipeline passes on the CPU pipeline. Without a graph the host drops
			// requests until the first build, which posts new inputs.
			const bool hasGraph = producer.inputs.epochBuilds[static_cast<std::size_t>(traits.segment)] != 0;
			if (!recordable || !shape || traits.hostedBy != kNoEpoch || !hasGraph || (producer.inputs.cpuPipeline && !CpuPipelineRecords(e)))
				continue;
			SceneRevisions::RecordingInputs key{ { shape }, 0, producer.inputs.timestampMode };
			if (traits.shape == ShapeKind::Main)
				for (std::uint32_t h = 0; h < epochs; ++h)
					if (((traits.hostsMask >> h) & 1) && next->shapes[h]) {
						key.shapes.push_back(next->shapes[h]);
						key.hosted |= 1u << h;
					}
			auto& wait = rv.waits[e];
			wait = rv.recordingCaches[e].Find(
				key, a_frame, [](const RecordingCache::Status&) { return false; }, [&] { return fmt::format("DCLF's {} epoch", traits.name); });
			if (wait)
				continue;
			wait = RequestRecordings(*host, rv, recordingsOutstanding, e, next->versions, producer.inputs, std::move(key), a_frame);
		}
		rv.made = std::move(next);
		return true;
	}

	IndirectDraws::Impl::Recordings IndirectDraws::Impl::TakeRecordings()
	{
		auto& rv = revisions;
		for (std::size_t e = 0; e < rv.waits.size(); ++e)
			if (rv.waits[e] && !rv.recordingCaches[e].IsSettled(*rv.waits[e]))
				return Recordings::Pending;
		bool dropped = false;
		for (std::size_t e = 0; e < rv.waits.size(); ++e) {
			const auto entry = std::exchange(rv.waits[e], nullptr);
			if (!entry)
				continue;
			if (!entry->payload) {
				auto status = rv.recordingCaches[e].Read(*entry);
				if (!status.Ready()) {
					dropped = true;
					continue;
				}
				auto recordings = std::make_shared<RevisionRecordings>();
				recordings->recordings = std::move(status.recordings);
				recordings->hosted = entry->key.hosted;
				entry->payload = std::move(recordings);
			}
			rv.made->recordings[e] = entry->payload;
		}
		return dropped ? Recordings::Dropped : Recordings::Ready;
	}

	Draws::EpochRevision IndirectDraws::Impl::RevisionOf(std::uint32_t a_epoch)
	{
		EpochRevision out;
		if (const auto* active = AdoptedRevision())
			out = { active->shapes[a_epoch], active->recordings[a_epoch] };
		if (!out) {
			if (revisions.unrevised[a_epoch]++ == 0)
				logger::warn("[DCLF] the {} epoch of frame {} has no shape or recording in the selected revision: not submitted <- UNREVISED", EpochTraitsOf(a_epoch).name,
					Scene::FrameView::Get().SceneStep());
			return {};
		}
		return out;
	}

	void IndirectDraws::Impl::SubmitRevisionRecording(std::uint32_t a_epoch, const RevisionRecordings& a_recordings, std::size_t a_index)
	{
		if (auto* host = RenderGraphRuntime::Get().Host(); host && a_index < a_recordings.recordings.size()) {
			host->UseEpochRecording(a_recordings.recordings[a_index]);
			// The recording binds the run's own table of the main record's textures. A commit that wrote the record filled it.
			if (resources && resources->frameBlocks && resources->frameBlocks->textures && EpochTraitsOf(a_epoch).shape != ShapeKind::Shadow)
				resources->frameBlocks->textures->Carry(org::host::CurrentRun(*host));
		}
	}
}
