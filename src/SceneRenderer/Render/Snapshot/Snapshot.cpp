// The snapshot builder. One pass at a time on DCLF's preparation pool, it builds a publication's draws ahead, makes and seals the
// revision, and posts a snapshot as the frame revision's scene fragment. A Begin adopts it, without ever waiting for one.

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Gpu/FrameValueStaging.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/NamedRefs.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Observe/LeaseEvents.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/ScenePost.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"
#include <Render/Runtime/StagedUploadBatch.h>

#include <algorithm>
#include <thread>
#include <tuple>

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Tracy/TracyC.h>

namespace SceneRenderer
{
	void IndirectDraws::PostFrameInputs()
	{
		auto& s = *impl;
		if (s.shadowEngine->lastShadow.known)
			s.shadowEngine->PostTextureFlip();
		// The epochs post their own changes. What moved since is a shadow capability, or a shader or device state.
		s.UpdateAheadInputs();
		if (s.aheadInputs != s.postedInputs.ahead)
			s.PostRevisionInputs();
		if (const auto& main = s.AheadMain(); main && main->scene) {
			DCLF_ZONE("CS.DCLF.Ahead.PostFit");
			s.PostFit();
			if (const auto& scene = s.adoptedSnapshot; scene && scene->revision)
				Extensions::AdoptFrameRowSetRows(scene->revision->poolRows);
		}
		// Every frame, since the lookup inputs posted just before and the changes made while the snapshot was copied wake no pass themselves.
		WakeScenePass(SceneWake::FrameInput);
	}

	void IndirectDraws::Impl::UpdateAheadInputs()
	{
		// The main epochs' first run needs an installed publication's pipelines and makes both known. They stay when a load leaves the new
		// world without a publication.
		auto& in = aheadInputs;
		in.main = mainEpochInputs.known[kDepthShape] && mainEpochInputs.known[kColourShape] && EngineShaders::Lighting() && DrawPipelines::Get().Enabled();
		for (auto* participant : participants)
			participant->UpdateAheadInputs(in);
	}

	void IndirectDraws::TakeSceneFit()
	{
		if (impl)
			impl->fitSlot.TakeInto(impl->takenFit);
	}

	void IndirectDraws::Impl::PostFit()
	{
		// The buffer versions the adopted set names bound what a commit may claim.
		const auto& adopted = Adopted();
		const auto& shadow = shadowEngine->shadow;
		const auto same = [](const std::weak_ptr<const void>& a_kept, const std::shared_ptr<const void>& a_now) {
			return !a_kept.owner_before(a_now) && !a_now.owner_before(a_kept);
		};
		if (adopted.Serial() == fitSetSerial && same(fitMain, resources) && same(fitShadow, shadow))
			return;
		fitSetSerial = adopted.Serial();
		fitMain = resources;
		fitShadow = shadow;
		const auto units = [&](const Versioned& a_buffer) { return static_cast<std::uint32_t>(std::min<std::uint64_t>(NamedUnits(adopted, a_buffer), UINT32_MAX)); };
		const std::array<SceneFit, 2> fit{ SceneFitOf(adopted, *resources->scene, std::min(units(resources->visibility), units(resources->frustum))),
			shadow && shadow->scene ? SceneFitOf(adopted, *shadow->scene, units(shadow->casterFirsts)) : SceneFit{} };
		if (fit != postedFit.fit) {
			postedFit = { fit, postedFit.serial + 1 };
			fitSlot.Post(std::make_unique<PostedFit>(postedFit));
		}
	}

	bool IndirectDraws::FitsScene(const SceneTables& a_tables, std::uint32_t a_slot, bool a_shadow) const
	{
		if (!impl)
			return true;
		// The coordinator's copy, never the render thread's.
		// The payload parts grow with the rows, so rows never wait for capacity.
		return a_slot < a_tables.objects.size() && ObjectFits(a_tables, a_slot, impl->takenFit.fit[a_shadow ? 1 : 0]);
	}

	std::uint64_t IndirectDraws::SceneFitSerial() const
	{
		return impl ? impl->takenFit.serial : 0;
	}

	void IndirectDraws::PostSnapshotWork(std::shared_ptr<const void> a_publication, std::uint64_t a_world)
	{
		if (!impl || !a_publication)
			return;
		auto& s = *impl;
		auto publication = std::static_pointer_cast<const ScenePublication>(std::move(a_publication));
		auto& store = Scene::Coordinator::Get();
		// Copy what the coordinator or frame overwrites later.
		auto work = std::make_unique<Impl::SnapshotWork>();
		work->publication = std::move(publication);
		work->frame = store.SceneStep();
		work->world = a_world;
		// It carries what earlier passes held back.
		s.publicationDeferred.store(false, std::memory_order_seq_cst);
		// Publications made while the builder is busy coalesce here.
		s.snapshotWorkSlot.Post(std::move(work));
		(void)s.SnapshotPump();
		WakeSnapshotBuilder();
	}

	namespace
	{
		// Up to this many unread change-log entries, RunAhead's two stages run inline. The overlap would save less than the wait for a task.
		constexpr std::uint64_t kInlineStageChanges = 128;

		template <class Resources>
		void NamedAddressesOf(const NamedVersions& a_sealed, const Resources& a_resources, std::uint32_t a_frame, ResourceAddresses& a_out)
		{
			const auto& scene = *a_resources.scene;
			std::uint64_t objects = 0;
			if constexpr (requires { a_resources.frustum; })
				objects = std::min(a_sealed.Of(a_resources.visibility).units, a_sealed.Of(a_resources.frustum).units);
			else
				objects = a_sealed.Of(a_resources.casterFirsts).units;
			Extensions::FrameBindingValuesOf(a_sealed, scene, a_frame, a_out.frameBindings, false);
			a_out.streamBuffer = RefOf(a_sealed.Of(scene.vertexStream));
			a_out.fit = SceneFitOf(a_sealed, scene, objects);
			a_out.identity = &a_resources;
		}

		/**
		 * @brief Whether a_work would build the snapshot posted last, for a builder whose inputs did not move since. The coordinator
		 * republishes shared objects only when they change.
		 */
		bool PassesThrough(const ImplSnapshotBuilder::SnapshotBuilder::Posted& a_posted, const ImplSnapshotBuilder::SnapshotWork& a_work)
		{
			if (!a_posted.snapshot || !a_work.publication)
				return false;
			// The posted revision names the addresses from before a move, and frames refuse it (AddressesCurrent).
			if (Draws::SceneBufferSet::Get().AddressesMoved())
				return false;
			const auto& next = *a_work.publication;
			const auto& prior = *a_posted.snapshot->publication;
			if (next.tables != prior.tables || next.lookups != prior.lookups || next.catalog != prior.catalog || next.claims != prior.claims)
				return false;
			return next.tablesGeneration == prior.tablesGeneration && next.TransientWaiting() == prior.TransientWaiting() && next.built == prior.built &&
			       next.mapHidesWorld == prior.mapHidesWorld;
		}

		void ShareAheadRegion(ImplSnapshotBuilder::DrawPublication& a_out, const ResidentRegion& a_region)
		{
			KeptView<DrawInput> region;
			if (a_out.shadow)
				region = a_out.shadow->regionInputs;
			else if (a_region.begun)
				region = a_region.inputs.View();
			if (a_out.main)
				a_out.main->resident = region;
		}
	}

	void ImplSnapshotBuilder::NoteWorkTaken(std::uint64_t a_sequence)
	{
		snapshotWorkTaken.store(a_sequence, std::memory_order_seq_cst);
		if (publicationDeferred.exchange(false, std::memory_order_seq_cst))
			WakeScenePass(SceneWake::PublicationTaken);
	}

	bool ImplSnapshotBuilder::HeldBetweenWorlds() const
	{
		return !::Snapshot::Holders::Current(snapshotBuilder.held->world);
	}

	std::unique_ptr<ImplSnapshotBuilder::SnapshotWork> ImplSnapshotBuilder::WorkToBuild()
	{
		auto& b = snapshotBuilder;
		if (auto next = snapshotWorkSlot.Take())
			b.held = std::move(next);
		if (!b.held || HeldBetweenWorlds())
			return nullptr;
		bool closed = PublicationGateClosed();
		if (closed) {
			// The Begin that takes the snapshot wakes the builder only while it is flagged as waiting. Re-read the gate after setting the flag.
			publicationGated.store(true, std::memory_order_seq_cst);
			closed = PublicationGateClosed();
		}
		// A publication that moved only deltas passes through, with nothing built.
		if (!closed || (b.stage == SnapshotBuilder::Stage::Idle && !b.inputsUnposted && !snapshotInputsMoved.load(std::memory_order_acquire) && PassesThrough(b.posted, *b.held)))
			return std::move(b.held);
		return nullptr;
	}

	IndirectDraws::Impl::DrawPublication::Source IndirectDraws::Impl::DrawsSource(const NamedVersions* a_sealed) const
	{
		const auto& in = producer.inputs;
		return { a_sealed ? a_sealed->Serial() : 0, in.main.get(), in.shadow.get(), in.ahead };
	}

	void IndirectDraws::Impl::BuildSnapshotDraws(const NamedVersions* a_sealed, const MainLayout* a_layout)
	{
		auto& b = snapshotBuilder;
		const auto& publication = *b.work->publication;
		std::shared_ptr<const DrawPublication> built;
		if (publication.tables && publication.lookups)
			built = RunAhead(publication.tables, a_sealed, a_layout, *publication.lookups, publication.tablesGeneration, b.work->frame);
		b.draws = std::move(built);
		b.payload.reset();
		b.payloadFailed = false;
	}

	std::shared_ptr<const IndirectDraws::Impl::DrawPublication> IndirectDraws::Impl::RunAhead(std::shared_ptr<const SceneTables> a_tables,
		const NamedVersions* a_sealed, const MainLayout* a_layout, const Lookups& a_lookups, std::uint32_t a_generation, std::uint32_t a_frame)
	{
		DCLF_ZONE("CS.DCLF.BuildAhead");
		auto out = std::make_shared<DrawPublication>();
		out->tables = a_tables;
		out->source = DrawsSource(a_sealed);
		// Journals keep changes back to the oldest position any backing holds.
		const auto oldest = [](PayloadPart a_part) { return PayloadPools::OldestContentEpoch(a_part).value_or(~std::uint64_t{ 0 }); };
		const TablesContentEpochs oldestTables{ oldest(PayloadPart::Objects), oldest(PayloadPart::Extras), oldest(PayloadPart::Geometries) };
		const auto& from = producer.inputs;
		const bool buildMain = a_sealed && a_layout && from.ahead.main && from.main && from.main->scene;
		// The main and shadow builds share the region, and its journal begins once per publication.
		if (buildMain)
			mainRegion.begun = false;
		MainInputs in;
		if (buildMain) {
			// Every address comes from the sealed set, since a draw that reads a version released after a growth loses the device.
			NamedAddressesOf(*a_sealed, *from.main, a_frame, in.addresses);
			in.addresses.sequenceDecals = a_layout->sequenceDecals;
			in.tablesGeneration = a_generation;
			in.materialRowsOldestContentEpoch = oldest(PayloadPart::MaterialRows);
			in.pipelineRowsOldestContentEpoch = oldest(PayloadPart::PipelineRows);
			in.inputsOldestContentEpoch = oldest(PayloadPart::Inputs);
			out->main = std::make_shared<MainPayload>();
		}
		const bool buildShadow = buildMain && from.ahead.shadow && from.shadow && from.shadow->scene && a_tables->shadowTechnique.size() == a_tables->objects.size();
		ResourceAddresses shadowAddresses;
		if (buildShadow)
			NamedAddressesOf(*a_sealed, *from.shadow, a_frame, shadowAddresses);
		// Stage 0 makes the stream views and the participants' shared halves. The main build reads the stream views only in Finish, so the
		// two stages can overlap.
		std::optional<Draws::MainBuild> mainBuild;
		if (buildMain)
			mainBuild.emplace(in, *a_tables, a_lookups, *out->main, mainRows, mainRegion);
		const AheadBuild build{ *out, from.ahead, buildShadow ? &shadowAddresses : nullptr, *a_tables, a_lookups, a_generation, a_frame, mainRegion };
		const auto stage = [&](std::size_t a_stage) {
			if (a_stage == 0) {
				out->streams = MakeStreamViews(objectStore, extrasStore, geometryStore, oldestTables, a_tables, a_generation, a_frame);
				// Every shared half must be followed by BuildPayload.
				if (buildMain)
					for (auto* participant : participants)
						participant->BuildPayloadShared(build);
			} else {
				mainBuild->Run();
			}
		};
		const auto unread = [a_generation](const LogCursor& a_cursor, const auto& a_log) -> std::uint64_t {
			return a_cursor.Continues(a_log, a_generation) ? a_cursor.Unread(a_log).size() : kInlineStageChanges + 1;
		};
		const bool smallChange = unread(objectStore.cursor, a_tables->changeLog) + unread(geometryStore.cursor, a_tables->geometryLog) <= kInlineStageChanges;
		if (buildMain && !smallChange) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.BuildAhead.Stages", 2, 1, [&](std::size_t a_begin, std::size_t a_end) {
				DCLF_ZONE("CS.DCLF.BuildAhead.StagesShards");
				for (std::size_t s = a_begin; s < a_end; ++s)
					stage(s);
			});
		} else {
			stage(0);
			if (buildMain)
				stage(1);
		}
		if (!buildMain)
			return out;
		mainBuild->Finish(out->streams);
		for (auto* participant : participants)
			participant->BuildPayload(build);
		ShareAheadRegion(*out, mainRegion);
		return out;
	}

	namespace
	{
		std::atomic<org::async::SerializedTaskPump*> builderPump{ nullptr };
	}

	void Draws::WakeSnapshotBuilder()
	{
		if (auto* pump = builderPump.load(std::memory_order_acquire))
			(void)pump->Notify();
	}

	org::async::SerializedTaskPump& IndirectDraws::Impl::SnapshotPump()
	{
		// Never destroyed, since a revision's completion may still wake it during process teardown.
		static auto* pump = [this] {
			auto* created = &::RenderGraph::Frame::MakeLane(
				{ "DCLF snapshot builder", ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
				[this] { SnapshotPass(); });
			builderPump.store(created, std::memory_order_release);
			return created;
		}();
		return *pump;
	}

	/** @brief True once nothing is left to wait for. The view batches must be GPU ready before the snapshot is posted. */
	bool IndirectDraws::Impl::ViewBatchesReady()
	{
		auto& b = snapshotBuilder;
		if (!b.payload || !b.draws) {
			if (b.viewBatches)
				b.viewBatches->Reset();
			return true;
		}
		if (!b.viewBatches)
			b.viewBatches = std::make_shared<Draws::ViewBatchBuilder>();
		const auto& publication = *b.work->publication;
		Draws::ViewBatchInputs in;
		// The lists' background compaction reads the publication's lookups and catalog after newer ones replaced it.
		in.keep = std::make_shared<std::tuple<HeldPublication<"view batches' build">, HeldDraws<"view batches' build (draws)">, std::shared_ptr<const ScenePayload>>>(
			b.work->publication, b.draws, b.payload);
		in.tables = b.draws->tables.get();
		in.lookups = publication.lookups.get();
		in.catalog = publication.catalog.get();
		in.payload = b.payload.get();
		in.main = b.draws->main.get();
		in.shadow = b.draws->shadow.get();
		in.uploads = producer.inputs.uploads.lock();
		in.forwardOnly = !producer.inputs.cpuPipeline;
		return b.viewBatches->Ready(in);
	}

	bool IndirectDraws::Impl::PayloadSettled()
	{
		const auto& b = snapshotBuilder;
		return (b.payload || b.payloadFailed || !PayloadWanted()) && ViewBatchesReady();
	}

	void IndirectDraws::Impl::SnapshotPass()
	{
		DCLF_ZONE("CS.DCLF.SnapshotBuilder");
		// Never on the render thread.
		retiredSnapshots.Drop();
		// The world ended: let go of what was kept for its last scene, unless a make waits for its recordings (then a later pass does).
		// Work of a new world stays, since its publication may be the only one that names what changed.
		if (const std::uint64_t asked = builderLeavesAsked.load(std::memory_order_acquire);
			asked != builderLeavesApplied && snapshotBuilder.stage != SnapshotBuilder::Stage::Recordings) {
			builderLeavesApplied = asked;
			auto& b = snapshotBuilder;
			const auto ended = [](const std::unique_ptr<SnapshotWork>& a_work) { return a_work && !::Snapshot::Holders::Current(a_work->world); };
			if (auto next = snapshotWorkSlot.Take())
				b.held = std::move(next);
			if (ended(b.held))
				b.held.reset();
			if (ended(b.work))
				b.work.reset();
			b.draws.reset();
			b.payload.reset();
			b.payloadSource.reset();
			b.payloadFailed = false;
			if (b.viewBatches)
				b.viewBatches->Reset();
			b.posted = {};
			b.sealedInputs = {};
			b.inputsUnposted = false;
			b.stage = b.work ? SnapshotBuilder::Stage::Make : SnapshotBuilder::Stage::Idle;
			shadowEngine->aheadShadow = {};
			mainRows.products.clear();
			mainRows.productDirty.MarkEvery();
			sourceKeepsLeft = true;
		}
		// The payload chains keep their last versions' sources, and those the world's draws. They let go once no build is in flight, unless
		// a new world's work came first.
		if (sourceKeepsLeft && (snapshotBuilder.work || snapshotBuilder.held))
			sourceKeepsLeft = false;
		else if (sourceKeepsLeft && PayloadPools::ReleaseKeeps())
			sourceKeepsLeft = false;
		shadowEngine->ResetIdleShadowPayloads();
		auto& b = snapshotBuilder;
		auto& rv = revisions;
		using Stage = SnapshotBuilder::Stage;
		const auto takeWork = [&](std::unique_ptr<SnapshotWork> a_next) {
			NoteWorkTaken(a_next->publication ? a_next->publication->sequence : 0);
			b.work = std::move(a_next);
			b.stamp = b.work->world;
			b.draws.reset();
			b.stage = Stage::Make;
			b.fresh = true;
			publicationGated.store(false, std::memory_order_relaxed);
		};
		const auto waitsFor = [&](const char* a_what) { builderWaitsFor.store(a_what, std::memory_order_relaxed); };
		const auto waitsForWork = [&](const char* a_none) {
			waitsFor(!b.held ? a_none : HeldBetweenWorlds() ? "the next world's first publication" :
															  "its publication gate, to take a held publication");
		};
		try {
			for (;;) {
				if (b.stage == Stage::Recordings) {
					// The recordings' completion wakes the builder.
					// Only once the frame will adopt it. A failed payload posts the snapshot without one.
					if (!b.payload && PayloadWanted())
						PublishPayload();
					const auto recordings = TakeRecordings();
					if (recordings == Recordings::Ready && PayloadSettled()) {
						PostSnapshot(rv.made);
						b.inputsUnposted = false;
						b.stage = Stage::Idle;
					} else if (recordings == Recordings::Dropped) {
						revisionReuse.valid = false;
						b.stage = Stage::Make;
					} else {
						waitsFor(recordings == Recordings::Pending                ? "the sealed revision's recordings" :
								 b.payload || b.payloadFailed || !PayloadWanted() ? "the view batches' upload" :
								 PublicationGateClosed()                          ? "its publication gate, to publish a payload" :
																					"the payload's upload");
						return;
					}
					continue;
				}
				// One build per adoption: new work is taken while the publication gate is open, or by a make for moved inputs.
				if (auto next = WorkToBuild())
					takeWork(std::move(next));
				if (!b.work || !b.work->publication) {
					waitsForWork("a publication");
					return;
				}
				// Only deltas moved, so the last snapshot serves this publication too. Not while the inputs name a build state whose builds are
				// pending: the frame would run that state's conditions with recordings of the old builds. Nor while a make that took newer inputs has
				// not posted, since the posted snapshot is of the older ones.
				const bool inputsBuilt = !producer.inputs.build || producer.inputs.build->serial <= Draws::BuiltBuildSerial();
				if (b.stage == Stage::Make && std::exchange(b.fresh, false) && !b.inputsUnposted && !snapshotInputsMoved.load(std::memory_order_acquire) && inputsBuilt &&
					PassesThrough(b.posted, *b.work)) {
					b.draws = b.posted.snapshot->draws;
					b.payload = b.posted.snapshot->payload;
					b.payloadFailed = false;
					PostSnapshot(b.posted.snapshot->revision);
					b.stage = Stage::Idle;
					continue;
				}
				if (b.stage == Stage::Idle) {
					// The move listener only wakes the builder.
					if (!snapshotInputsMoved.exchange(false, std::memory_order_acq_rel) && !Draws::SceneBufferSet::Get().AddressesMoved()) {
						waitsForWork("a publication or new inputs");
						return;
					}
					// This make's snapshot closes the gate again, so with inputs that move every frame a held publication would never find it open.
					if (b.held && !HeldBetweenWorlds()) {
						takeWork(std::move(b.held));
						b.fresh = false;
					}
				}
				snapshotInputsMoved.store(false, std::memory_order_release);
				b.inputsUnposted = true;
				const auto& publication = *b.work->publication;
				if (MakeRevision(publication, publication.commitFrame)) {
					const auto& sealed = producer.inputs;
					b.sealedInputs = { sealed.epochBuilds, sealed.build };
					// A snapshot must never pair draws and a revision of different versions.
					const auto* versions = rv.made->versions.get();
					if (!b.draws || b.draws->source != DrawsSource(versions))
						BuildSnapshotDraws(versions, rv.made->layout.get());
					b.payloadFailed = false;
					PublishPayload();
					b.stage = Stage::Recordings;
					continue;
				}
				// Without main resources, post the publication alone so the frame still gets its tables. Otherwise a pending growth or build wakes the
				// builder.
				if (!producer.inputs.main) {
					if (!b.draws)
						BuildSnapshotDraws(nullptr, nullptr);
					PostSnapshot(nullptr);
					b.inputsUnposted = false;
					b.stage = Stage::Idle;
					waitsFor("main resources");
					return;
				}
				b.stage = Stage::Waiting;
				waitsFor(rv.waitsFor);
				return;
			}
		} catch (const std::exception& e) {
			::RenderGraph::Fatal("DCLF snapshot builder", fmt::format("its pass threw: {}", e.what()));
		}
	}

	bool IndirectDraws::Impl::PayloadWanted() const
	{
		const auto& b = snapshotBuilder;
		return b.draws && b.draws->streams && (b.draws->main || b.draws->shadow);
	}

	void IndirectDraws::Impl::PublishPayload()
	{
		auto& b = snapshotBuilder;
		if (b.payload || b.payloadFailed || !PayloadWanted())
			return;
		// Each part has one source in flight at a time.
		if (!PayloadPools::Settle())
			return;
		if (auto source = std::move(b.payloadSource); source && source->keep == b.draws) {
			b.payload = PayloadPools::Finish(*source);
			b.payloadFailed = !b.payload;
			return;
		}
		// Publish only a payload the frame will adopt: after a Begin took the last snapshot.
		if (PublicationGateClosed()) {
			// That Begin wakes the builder only while flagged. Re-read the gate after setting the flag.
			publicationGated.store(true, std::memory_order_seq_cst);
			if (PublicationGateClosed())
				return;
		}
		publicationGated.store(false, std::memory_order_relaxed);
		auto source = PayloadPools::MakeSource(b.draws, *b.draws->streams, b.draws->main.get(), b.draws->shadow.get());
		if (!source || !PayloadPools::Post(source, producer.inputs.uploads.lock())) {
			b.payloadFailed = true;
			return;
		}
		if (PayloadPools::Settle()) {
			b.payload = PayloadPools::Finish(*source);
			b.payloadFailed = !b.payload;
			return;
		}
		b.payloadSource = std::move(source);
	}

	void IndirectDraws::Impl::PostSnapshot(std::shared_ptr<const SceneRevision> a_revision)
	{
		auto& b = snapshotBuilder;
		const auto& inputs = producer.inputs;
		auto snapshot = std::make_shared<SceneSnapshot>();
		snapshot->serial = ++b.serial;
		snapshot->publication = b.work->publication;
		snapshot->draws = b.draws;
		if (b.draws && b.draws->streams)
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::GeometryPosted{ *b.draws->streams });
		snapshot->payload = b.payload;
		snapshot->revision = std::move(a_revision);
		snapshot->versions = snapshot->revision ? snapshot->revision->versions : nullptr;
		if (snapshot->versions && inputs.scene && snapshot->versions->Names(inputs.scene->frameStaging)) {
			// Mapped here, since mapping a new version can take the driver a while.
			const auto& entry = snapshot->versions->Of(inputs.scene->frameStaging);
			if (!b.frameStaging || b.frameStaging->Serial() != entry.serial)
				b.frameStaging = std::make_shared<const FrameValueStaging>(entry);
			snapshot->frameStaging = b.frameStaging;
		}
		// With a revision, what it was sealed from, since its recordings are of those builds.
		const SnapshotBuilder::SealedInputs of = snapshot->revision ? b.sealedInputs :
		                                                              SnapshotBuilder::SealedInputs{ inputs.epochBuilds, inputs.build };
		// Without a main payload for the current main resources, frames make no claims.
		const bool complete = b.draws && inputs.main && b.draws->main && b.draws->main->inputs.addresses.identity == inputs.main.get();
		snapshot->drawsComplete = complete && snapshot->revision != nullptr;
		if (!snapshot->drawsComplete) {
			// Builder lane.
			static std::uint64_t s_loggedWorld = ~std::uint64_t{ 0 };
			if (std::exchange(s_loggedWorld, b.stamp) != b.stamp) {
				const char* const payloadState = !b.draws || !b.draws->main                                    ? "none" :
				                                 b.draws->main->inputs.addresses.identity == inputs.main.get() ? "built" :
				                                                                                                 "built for other main resources";
				logger::warn(
					"[DCLF] snapshot {} has no complete draws: draws {}, main resources {}, revision {}, main payload {}; world {}, "
					"publication {}, its build inputs: main {}, shadow {}",
					snapshot->serial, b.draws != nullptr, inputs.main != nullptr, snapshot->revision != nullptr, payloadState, b.stamp,
					snapshot->publication ? snapshot->publication->sequence : 0, inputs.ahead.main, inputs.ahead.shadow);
			}
		}
		snapshot->epochBuilds = of.epochBuilds;
		snapshot->build = of.build;
		// The CPU pipeline draws every list, so a forward-only set serves the GPU-driven graph alone.
		if (b.payload) {
			if (const auto& set = b.viewBatches ? b.viewBatches->Set() : nullptr; set && b.viewBatches->For() == b.payload.get()) {
				if (!set->serial)
					set->serial = snapshot->serial;
				snapshot->viewBatches = set;
			} else if (const auto& last = b.posted.snapshot; last && last->payload == b.payload && last->viewBatches && last->viewBatches->forwardOnly == !inputs.cpuPipeline) {
				snapshot->viewBatches = last->viewBatches;
			}
		}
		// For PassesThrough.
		auto& posted = b.posted;
		if (snapshot->revision && snapshot->drawsComplete && snapshot->payload) {
			posted.snapshot = snapshot;
		} else {
			posted = {};
		}
		// A replaced one is dropped here on the builder.
		RenderGraph::Frame::Revision::Fragment posting;
		posting.serial = snapshot->serial;
		if (snapshot->revision) {
			// The frame versions its recordings named. The frame drops a revision made for others and a new one is made.
			posting.frameVersions = snapshot->revision->frameVersions;
			for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment)
				if (const auto kind = static_cast<RenderGraphRuntime::Segment>(segment); SceneRenderer::IsDclfSegment(kind))
					posting.builds.emplace_back(RenderGraphRuntime::EpochOf(kind), snapshot->epochBuilds[segment]);
		}
		// The post takes back a scene of a world that ended meanwhile, so it doesn't live on through the menu.
		snapshot->world = snapshotBuilder.stamp;
		posting.value = std::move(snapshot);
		snapshotPosted.store(posting.serial, std::memory_order_relaxed);
		ScenePost::Post(std::move(posting));
	}

	std::shared_ptr<const void> IndirectDraws::AdoptedPublication() const
	{
		return impl && impl->adoptedSnapshot ? impl->adoptedSnapshot->publication : nullptr;
	}

	std::shared_ptr<const FrameValueStaging> IndirectDraws::AdoptedFrameValues(std::span<FrameValueTarget> a_out) const
	{
		if (!impl || !impl->scene)
			return nullptr;
		const auto& adopted = impl->Adopted();
		const auto& scene = *impl->scene;
		// FrameValues' buffer order: the built-in row sets, then the registered ones.
		for (std::size_t b = 0; b < a_out.size(); ++b) {
			const std::size_t pool = b - scene.frameValues.size();
			const Versioned* buffer = b < scene.frameValues.size() ? &scene.frameValues[b] : (pool < scene.framePools.size() ? &scene.framePools[pool] : nullptr);
			if (!buffer || !*buffer || !adopted.UnitsOf(*buffer))
				continue;
			const auto& entry = adopted.Of(*buffer);
			a_out[b] = { RefOf(entry), entry.srvIndex, entry.units, entry.serial, entry.deviceAddress, entry.bytes };
		}
		return impl->adoptedSnapshot ? impl->adoptedSnapshot->frameStaging : nullptr;
	}

	std::shared_ptr<const void> IndirectDraws::PublicationOf(const std::shared_ptr<const void>& a_scene)
	{
		const auto* snapshot = static_cast<const Impl::SceneSnapshot*>(a_scene.get());
		return snapshot ? snapshot->publication : nullptr;
	}

	std::uint64_t IndirectDraws::WorldOf(const std::shared_ptr<const void>& a_scene)
	{
		const auto* snapshot = static_cast<const Impl::SceneSnapshot*>(a_scene.get());
		return snapshot ? snapshot->world : 0;
	}

	void IndirectDraws::SceneTaken(const std::shared_ptr<const void>& a_scene)
	{
		if (!impl)
			return;
		auto& s = *impl;
		const auto* snapshot = static_cast<const Impl::SceneSnapshot*>(a_scene.get());
		// A failed feature's posts have no serial.
		if (!snapshot || !snapshot->serial)
			return;
		// The builder may make the next one. Its own wake, since an adoption may come later or not at all (a held or dropped fragment).
		ScenePost::NoteTaken(snapshot->serial);
		if (s.publicationGated.load(std::memory_order_seq_cst))
			WakeSnapshotBuilder();
	}

	void IndirectDraws::ScenePassedOver(const std::shared_ptr<const void>& a_scene)
	{
		const auto* snapshot = static_cast<const Impl::SceneSnapshot*>(a_scene.get());
		if (!impl || !snapshot || !snapshot->serial)
			return;
		ScenePost::NoteTaken(snapshot->serial);
		WakeSnapshotBuilder();
	}

	void IndirectDraws::InstallScene(const std::shared_ptr<const void>& a_scene)
	{
		if (!impl || !a_scene)
			return;
		auto& s = *impl;
		DCLF_ZONE("CS.DCLF.Snapshot.Install");
		auto snapshot = std::static_pointer_cast<const Impl::SceneSnapshot>(a_scene);
		// Its staged builds attached just before.
		s.restageWatch.NoteInput();
		if (snapshot->build && snapshot->build->serial > Draws::AttachedBuildSerial())
			Draws::PublishAttachedBuildState(snapshot->build);
		// Made for a new display size's main resources, which the frame runs from now on.
		if (s.pendingResources && snapshot->draws && snapshot->draws->main &&
			snapshot->draws->main->inputs.addresses.identity == s.pendingResources.get())
			s.AdoptPendingMain();
		TracyCZoneN(adoptVersions, "CS.DCLF.Snapshot.AdoptVersions", true);
		if (snapshot->versions)
			(void)snapshot->versions->AdoptAll();
		TracyCZoneEnd(adoptVersions);
		if (const auto& payload = snapshot->payload; s.InstalledScenePayload() != payload.get()) {
			DCLF_ZONE("CS.DCLF.Snapshot.InstallPayload");
			// The replaced versions stay until submitted work retires, since a frame without EndFrame may have read them.
			PayloadPools::BindInstalled(::RenderGraph::Frame::Retirement::SubmittedPoint());
			PayloadPools::Install(payload);
			Extensions::InstallPayloadProducts(payload ? &payload->products : nullptr);
		}
		// Released on the builder.
		{
			DCLF_ZONE("CS.DCLF.Snapshot.RetireReplaced");
			if (auto replaced = std::exchange(s.adoptedSnapshot, std::move(snapshot)))
				s.retiredSnapshots.Push(replaced.Take());
		}
		WakeSnapshotBuilder();
	}

	void IndirectDraws::LeaveWorld()
	{
		if (!impl)
			return;
		auto& s = *impl;
		// As at an adoption.
		PayloadPools::BindInstalled(::RenderGraph::Frame::Retirement::SubmittedPoint());
		PayloadPools::Install(nullptr);
		Extensions::InstallPayloadProducts(nullptr);
		if (auto replaced = std::exchange(s.adoptedSnapshot, nullptr))
			s.retiredSnapshots.Push(replaced.Take());
		s.builderLeavesAsked.fetch_add(1, std::memory_order_acq_rel);
		WakeSnapshotBuilder();
	}

	void IndirectDraws::DropScene(const std::shared_ptr<const void>& a_scene, RenderGraph::Frame::Revision::FragmentDrop a_why, std::string_view a_text,
		std::span<const std::uint32_t> a_epochs)
	{
		if (!impl || !a_scene)
			return;
		using Drop = RenderGraph::Frame::Revision::FragmentDrop;
		auto& s = *impl;
		auto snapshot = std::static_pointer_cast<const Impl::SceneSnapshot>(a_scene);
		// Fatal: DCLF's builds are made for the host's configuration, so a refusal is a schedule bug, not a reason to build again.
		if (a_why == Drop::Refused) {
			std::string epochs;
			for (const auto epoch : a_epochs)
				epochs += fmt::format("{}{}", epochs.empty() ? "" : ", ", epoch);
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("scene {}'s staged builds of epochs [{}] were refused at its adoption: {}", snapshot->serial, epochs, a_text));
		}
		const auto kind = static_cast<std::size_t>(a_why);
		static constexpr std::array<const char*, 4> kWhy{ "recorded against other frame versions", "recorded on a replaced build", "its staged builds were refused",
			"superseded" };
		if (++s.scenesDroppedLogged <= 16 || s.scenesDroppedLogged % 100 == 0)
			logger::info("[DCLF] scene {} not adopted ({}): {} ({} not adopted)", snapshot->serial, kWhy[kind], a_text, s.scenesDroppedLogged);
		// A replacing build still to come (a_epochs) is a new input, as is a new build state. Without one, scenes dropped for their builds this
		// often are a schedule bug.
		if (a_why == Drop::BuildReplaced && !a_epochs.empty()) {
			s.restageWatch.NoteInput();
		} else if (a_why == Drop::BuildReplaced) {
			const std::uint64_t stateSerial = s.buildState ? s.buildState->serial : 0;
			if (stateSerial != s.restageInputSerial) {
				s.restageInputSerial = stateSerial;
				s.restageWatch.NoteInput();
			}
			s.restageWatch.NoteMiss(fmt::format("scene {} was dropped for its builds with build state {}: {}", snapshot->serial, stateSerial, a_text));
		}
		s.retiredSnapshots.Push(std::move(snapshot));
		s.snapshotInputsMoved.store(true, std::memory_order_release);
		WakeSnapshotBuilder();
	}

	std::uint64_t IndirectDraws::SceneRecordedFrames() const
	{
		return impl ? impl->sceneRecordedFrames.load(std::memory_order_acquire) : 0;
	}

	void IndirectDraws::Impl::CheckSceneVersions(const SceneSnapshot& a_snapshot)
	{
		// Each epoch's recordings must bind the versions the frame now reads, of DCLF's buffers and the frame's textures.
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !a_snapshot.revision) {
			sceneVersionsStale = false;
			return;
		}
		const std::uint64_t revision = ::RenderGraph::Frame::Revision::Mark().revision;
		if (versionsCheckedScene == a_snapshot.serial && versionsCheckedRevision == revision)
			return;
		versionsCheckedScene = a_snapshot.serial;
		versionsCheckedRevision = revision;
		std::string stale;
		for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs && stale.empty(); ++e) {
			const auto& recordings = a_snapshot.revision->recordings[e];
			if (!recordings || recordings->recordings.empty() || !recordings->recordings.front())
				continue;
			const auto& recording = *recordings->recordings.front();
			if (recording.copies.empty() || host->EpochRecordingVersionsCurrent(recording, 0))
				continue;
			stale = fmt::format("the {} epoch's recording binds a version the frame does not read: {}", EpochTraitsOf(e).name, host->EpochRecordingStaleVersion(recording, 0));
		}
		sceneVersionsStale = !stale.empty();
		if (!sceneVersionsStale)
			return;
		++staleSceneVersions;
		// While DCLF draws, a revision that changes what its scene binds waits for that scene, so a stale one is a schedule bug. While it
		// does not draw, the scene covers nothing.
		if (!Scene::FrameView::Get().NotDrawingYet())
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::StaleRecording, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("DCLF: scene {} at frame revision {}: {}", a_snapshot.serial, revision, stale));
		else if (staleSceneVersions <= 8 || staleSceneVersions % 100 == 0)
			logger::info("[DCLF] scene {} at frame revision {} covers nothing until DCLF's next scene: {} ({} in all)", a_snapshot.serial, revision, stale,
				staleSceneVersions);
	}

	void IndirectDraws::AfterSceneStep()
	{
		if (!impl)
			return;
		auto& s = *impl;
		s.UpdateConditionsAtAdoption();
		// After every adoption of this Begin, so a revision that left the scene stopped DCLF first.
		if (s.adoptedSnapshot)
			s.CheckSceneVersions(*s.adoptedSnapshot);
	}

	void IndirectDraws::Impl::UpdateConditionsAtAdoption()
	{
		// The conditions follow the variables this revision adopted, so their builds are asked for here and never in the frame.
		if (auto* host = RenderGraphRuntime::Get().Host(); host && RenderGraphRuntime::Get().IsActive()) {
			RegisterGraphBuilds();
			FollowDisplaySize();
			Draws::UpdateGraphConditions();
		}
	}

	void IndirectDraws::NoteScenePassDone(std::uint32_t a_frame)
	{
		if (impl)
			impl->scenePassDoneFrame.store(a_frame, std::memory_order_release);
	}

	std::uint32_t IndirectDraws::ScenePassDoneFrame() const
	{
		return impl ? impl->scenePassDoneFrame.load(std::memory_order_acquire) : 0;
	}

	bool IndirectDraws::SnapshotWorkTaken(std::uint64_t a_publication)
	{
		if (!impl || impl->snapshotWorkTaken.load(std::memory_order_seq_cst) >= a_publication)
			return true;
		// Read again after the flag: the builder may have taken it in between.
		impl->publicationDeferred.store(true, std::memory_order_seq_cst);
		return impl->snapshotWorkTaken.load(std::memory_order_seq_cst) >= a_publication;
	}

	std::string IndirectDraws::DescribeBuilderWait() const
	{
		if (!impl)
			return "none";
		const auto& s = *impl;
		return fmt::format("{} (scene {} posted, {} taken, scene pass done for frame {}, publication {} taken)", s.builderWaitsFor.load(std::memory_order_relaxed),
			s.snapshotPosted.load(std::memory_order_relaxed), ScenePost::NewestTaken(),
			s.scenePassDoneFrame.load(std::memory_order_acquire), s.snapshotWorkTaken.load(std::memory_order_acquire));
	}

	void IndirectDraws::BindAdopted()
	{
		// After the frame's last submission, so the point covers its own GPU work. Bind even when stale.
		if (!impl)
			return;
		const std::uint64_t point = ::RenderGraph::Frame::Retirement::SubmittedPoint();
		impl->Adopted().Bind(point);
		PayloadPools::BindInstalled(point);
		impl->framePayloadMade = false;
	}

	bool IndirectDraws::MakeFramePayload()
	{
		if (!impl)
			return false;
		impl->framePayloadMade = PayloadPools::MakeFramePayload(impl->framePayload);
		return impl->framePayloadMade;
	}

	bool IndirectDraws::RegisterHolders()
	{
		::Snapshot::Holders::Register({ .name = "DCLF.SceneSnapshots", .bound = ::Snapshot::Holders::Bound::World, .side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = ::Snapshot::Holders::Live<Impl::SceneSnapshot>::Alive() }; }, .holds = "a built scene snapshot: its publication, draws and view batches", .end = [] { Get().LeaveWorldWrites(); }, .order = ::Snapshot::Holders::EndOrder::IndirectDrawsWrites });
		::Snapshot::Holders::Register({ .name = "DCLF.IndirectDraws.Adopted", .bound = ::Snapshot::Holders::Bound::World, .side = ::Snapshot::Holders::Side::Render, .count = [] {
				const auto* s = Get().impl.get();
				if (!s)
					return ::Snapshot::Holders::Count{};
				return ::Snapshot::Holders::Count{ .items = s->adoptedSnapshot ? 1u : 0u }; }, .holds = "the render side's adopted scene snapshot", .end = [] {
					Get().LeaveWorld();
					Get().LeaveWorldVisibility(); }, .endSide = ::Snapshot::Holders::Side::Render, .order = ::Snapshot::Holders::EndOrder::IndirectDraws });
		::Snapshot::Holders::Register({ .name = "DCLF.Visibility.Armed", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Render, .count = [] {
										   const auto* s = Get().impl.get();
										   ::Snapshot::Holders::Count count;
										   if (!s || !s->scene || !s->scene->visibilityReadback)
											   return count;
										   s->scene->visibilityReadback->armed.ForEach([&](const Draws::VisibilityReadback::Armed& a_armed) {
											   count.oldest = count.items++ ? std::min<std::uint64_t>(count.oldest, a_armed.frame) : a_armed.frame;
										   });
										   return count; }, .watch = true, .holds = "a visibility region's frame, until its GPU work is done: its scene tables and their retirement (oldest: its scene frame)" });
		::Snapshot::Holders::Register({ .name = "DCLF.CommitStagedPool", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Render, .count = [] {
										   const auto* s = Get().impl.get();
										   if (!s)
											   return ::Snapshot::Holders::Count{};
										   ::Snapshot::Holders::Count count{ .items = s->commitStagedPool.size() };
										   for (const auto& batch : s->commitStagedPool)
											   count.bytes += batch ? batch->PageBytes() : 0;
										   return count;
									   },
			.limit = "the batches in flight, and at most three free after the next commit's acquire (AcquireStagedBatch); free pages are trimmed once idle",
			.varies = "the batches in flight now",
			.holds = "a staged upload batch for the commits, and its kept mapped pages" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_indirectDrawsHolders = IndirectDraws::RegisterHolders();
	}
}
