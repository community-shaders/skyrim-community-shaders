#include "Spread.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsState.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/ExclusionBuild.h"

// Report lines for scene revisions and snapshots. The frame's lines, and the snapshot builder's, composed in its pass and posted
// for the frame's report.

namespace DCLF
{
	std::string IndirectDraws::Impl::SnapshotReport()
	{
		// The builder's times since the last report. Its queue is drained only here.
		std::vector<double> ahead, shapes, recordings;
		snapshotTimings.Drain([&](SnapshotTiming&& a_timing) {
			if (a_timing.ahead)
				ahead.push_back(a_timing.aheadMs);
			shapes.push_back(a_timing.shapesMs);
			recordings.push_back(a_timing.recordingsMs);
		});
		const std::size_t aheadBuilt = ahead.size();
		std::sort(adoptionLatency.begin(), adoptionLatency.end());
		const auto percentile = [this](std::size_t a_percent) {
			return adoptionLatency.empty() ? 0u : adoptionLatency[(std::min)(adoptionLatency.size() - 1, adoptionLatency.size() * a_percent / 100)];
		};
		std::string text = fmt::format("[DCLF] scene snapshots (T6b3b): {} built, {} publications coalesced by the builder, {} adopted ({} on new builds), "
									   "{} Begins taking nothing new; not adopted by the frame revision: stale frame versions {}, "
									   "replaced build {}, refused {}, superseded {}; built without draws for the main resources {}\n",
			snapshotsBuilt.exchange(0, std::memory_order_relaxed), snapshotsCoalesced.exchange(0, std::memory_order_relaxed), snapshotsAdopted,
			std::exchange(stagedAdoptions, 0), snapshotFramesKept, scenesDropped[0], scenesDropped[1], scenesDropped[2],
			scenesDropped[3], snapshotsWithoutDraws.exchange(0, std::memory_order_relaxed));
		text += fmt::format("[DCLF] snapshot builds (ms, avg/p95/max): draws ahead {} ({} built), shapes {}, recordings wait {}; commit to adoption (frames): p50 {}, p95 {}, "
							"max {}\n",
			Reports::Spread(ahead, 2), aheadBuilt, Reports::Spread(shapes, 2), Reports::Spread(recordings, 2), percentile(50), percentile(95), adoptionLatency.empty() ? 0u : adoptionLatency.back());
		// From the oldest event a publication carried to the frame that installed it, skipped publications included.
		if (!eventAdoptionMs.empty()) {
			std::sort(eventAdoptionFrames.begin(), eventAdoptionFrames.end());
			const auto framesAt = [this](std::size_t a_percent) {
				return eventAdoptionFrames[(std::min)(eventAdoptionFrames.size() - 1, eventAdoptionFrames.size() * a_percent / 100)];
			};
			std::vector<double> sorted = eventAdoptionMs;
			std::sort(sorted.begin(), sorted.end());
			const auto msAt = [&sorted](std::size_t a_percent) { return sorted[(std::min)(sorted.size() - 1, sorted.size() * a_percent / 100)]; };
			text += fmt::format("[DCLF] event to adoption (T6b3d: the oldest event a publication carried, to the frame installing it): {} adoptions; ms p50 {:.2f}, "
								"p95 {:.2f}, max {:.2f}; frames p50 {}, p95 {}, max {}\n",
				eventAdoptionMs.size(), msAt(50), msAt(95), sorted.back(), framesAt(50), framesAt(95), eventAdoptionFrames.back());
			eventAdoptionMs.clear();
			eventAdoptionFrames.clear();
		}
		// From a growth's adoption to the first draws embedding its versions.
		std::sort(growthToDraws.begin(), growthToDraws.end());
		text += fmt::format("[DCLF] snapshot draws: growth adoption to draws embedding it (frames): {} growths, p50 {}, max {}\n", growthToDraws.size(),
			growthToDraws.empty() ? 0u : growthToDraws[growthToDraws.size() / 2], growthToDraws.empty() ? 0u : growthToDraws.back());
		growthToDraws.clear();
		snapshotsAdopted = snapshotFramesKept = 0;
		scenesDropped = {};
		adoptionLatency.clear();
		// The builder's own lines are a report behind.
		producerReportSlot.TakeInto(producerReport);
		text += producerReport;
		producerReportWanted.store(true, std::memory_order_release);
		WakeSnapshotBuilder();
		return text;
	}

	std::string IndirectDraws::Impl::ProducerReport()
	{
		// Composed in the snapshot builder's pass. Nothing here is the frame's.
		auto& rv = revisions;
		std::string epochs;
		for (std::uint32_t e = 0, count = EpochCount(); e < count; ++e) {
			auto& s = rv.epochs[e];
			const auto recorded = s.recorded.exchange(0), failedCount = s.failed.exchange(0), dropped = s.dropped.exchange(0), shapes = s.shapes.exchange(0);
			// A hosted epoch reports only its shape's changes. Its host's recordings carry its passes.
			if (const auto hostedBy = EpochTraitsOf(e).hostedBy; hostedBy != kNoEpoch) {
				epochs += fmt::format("{}{} {} changed (recorded in the {} epoch's)", epochs.empty() ? "" : "; ", EpochTraitsOf(e).name, s.changed, EpochTraitsOf(hostedBy).name);
				s.changed = s.requested = s.refused = 0;
				continue;
			}
			epochs += fmt::format("{}{} {} changed, {} requested, {} recorded ({} shapes), {} failed{}{}", epochs.empty() ? "" : "; ", EpochTraitsOf(e).name, s.changed,
				s.requested, recorded, shapes, failedCount, dropped ? fmt::format(", {} dropped by a graph build", dropped) : std::string(),
				s.refused ? fmt::format(", {} refused", s.refused) : std::string());
			s.changed = s.requested = s.refused = 0;
		}
		const auto& assembled = rv.assembler.GetStats();
		const auto growths = SceneBufferSet::Get().Report();
		std::string madeBy;
		for (std::size_t g = 0; g < kKeyGroups; ++g)
			if (const auto made = std::exchange(shapesMadeBy[g], 0))
				madeBy += fmt::format("{}{} {}", madeBy.empty() ? " (moved: " : ", ", kKeyGroupNames[g], made);
		if (!madeBy.empty())
			madeBy += ")";
		std::string text = fmt::format("[DCLF] revision shapes: made at {} makes{}, kept at {}\n", std::exchange(shapesMade, 0), madeBy, std::exchange(shapesKept, 0));
		// Builder wakes, passes that found nothing, publications passed through with only deltas, and scene pass ends that woke nobody.
		text += fmt::format("[DCLF] snapshot builder: {} passes, {} found nothing to do, {} publications passed through (deltas only); scene pass ends not waking it: {}\n",
			std::exchange(snapshotBuilder.passes, 0), std::exchange(snapshotBuilder.idlePasses, 0), std::exchange(snapshotBuilder.passedThrough, 0),
			passDoneWakesSkipped.exchange(0, std::memory_order_relaxed));
		// One build per adoption. Draws built, draws replaced before posting, and builds ahead run on the builder or on the pool.
		{
			auto& b = snapshotBuilder;
			text += fmt::format("[DCLF] snapshot builder pacing: {} builds started, {} discarded unposted; {} passes held work for the frame's take; build stages on "
								"the builder {} (a small change), on the pool {}; {} work contexts replaced by the frame's for new main resources\n",
				std::exchange(b.buildsStarted, 0), std::exchange(b.buildsDiscarded, 0), std::exchange(b.heldPasses, 0), std::exchange(b.stagesInline, 0),
				std::exchange(b.stagesPooled, 0), std::exchange(b.contextsReplaced, 0));
		}
		// Revision makes that kept the last revision, and those that ran and why.
		if (auto& reuse = revisionReuse; reuse.kept || reuse.ran) {
			std::string moved;
			for (std::size_t part = 0; part < reuse.movedBy.size(); ++part)
				if (reuse.movedBy[part])
					moved += fmt::format("{}{} {}", moved.empty() ? "" : ", ", reuse.kMovedNames[part], reuse.movedBy[part]);
			text += fmt::format("[DCLF] revision reuse: {} makes kept the last revision (requirement pass unchanged), {} ran it ({} with none to keep; moved: {})\n",
				reuse.kept, reuse.ran, reuse.ranUnkept, moved.empty() ? std::string("nothing") : moved);
			reuse.kept = reuse.ran = reuse.ranUnkept = 0;
			reuse.movedBy = {};
		}
		text += fmt::format("[DCLF] scene revisions (R3c, the snapshot builder's): {} sealed ({} version sets), {} pending; assembler {} published, {} failed, {} superseded, "
							"{} abandoned; {}{}\n",
			rv.seals, rv.versionSets, rv.assembler.Pending(), assembled.published, assembled.failed, assembled.superseded, assembled.abandoned, epochs,
			rv.sealFailures ? fmt::format(" <- {} NOT SEALED", rv.sealFailures) : std::string());
		rv.seals = rv.versionSets = 0;
		if (!growths.empty() || rv.growthWaits || rv.buildWaits || rv.staleBuildWaits)
			text += fmt::format("[DCLF] scene buffers: {}; {} makes sealed no revision for a pending growth, {} for a graph build asked of the frame, {} for "
								"inputs that name a build older than a staged one\n",
				growths.empty() ? std::string("no seal") : growths, std::exchange(rv.growthWaits, 0), std::exchange(rv.buildWaits, 0),
				std::exchange(rv.staleBuildWaits, 0));
		if (auto& bound = producer.drawBound; bound.updates) {
			auto& parity = Diagnostics::DrawsState::Get().kept.drawBound;
			text += fmt::format("[DCLF] scene draw bound: {} updates, {:.1f} slots changed an update, {} draws over {} slots, {} resyncs; parity {} checked, {} differ{}\n",
				bound.updates, static_cast<double>(bound.changes) / bound.updates, bound.draws, bound.produced.size(), bound.resyncs, parity.checks,
				parity.mismatches, parity.Verdict(true));
			bound.updates = bound.changes = bound.resyncs = 0;
			parity.Reset();
		}
		// The stores the builds write, the builder's alone.
		text += StoresReport();
		return text;
	}

	std::string IndirectDraws::Impl::RevisionReport()
	{
		auto& rv = revisions;
		std::string covered;
		for (std::uint32_t e = 0, count = EpochCount(); e < count; ++e) {
			// A hosted epoch's work is in its host's submissions.
			const auto unrevised = std::exchange(rv.unrevised[e], 0), clamped = std::exchange(rv.latchClamped[e], 0), variants = std::exchange(rv.variants[e], 0);
			const auto hostedBy = EpochTraitsOf(e).hostedBy;
			covered += fmt::format("{}{} {}{}{}{}{}", covered.empty() ? "" : "; ", EpochTraitsOf(e).name, std::exchange(rv.submitted[e], 0),
				hostedBy != kNoEpoch ? fmt::format(" (in the {} epoch)", EpochTraitsOf(hostedBy).name) : std::string(),
				variants ? fmt::format(" ({} of a later recording)", variants) : std::string(),
				unrevised ? fmt::format(", {} without the revision's shape <- UNREVISED", unrevised) : std::string(),
				clamped ? fmt::format(", {} with values past its latch <- LATCH", clamped) : std::string());
		}
		// The occlusion maps are drawn in the shadow epoch.
		if (const auto shadow = EpochOfShape(ShapeKind::Shadow, kShadowShape); shadow != kNoEpoch)
			covered += fmt::format("{}occlusion {} (in the {} epoch)", covered.empty() ? "" : "; ", std::exchange(rv.occlusionSubmitted, 0), EpochTraitsOf(shadow).name);
		std::string text;
		if (!covered.empty())
			text += fmt::format("[DCLF] epochs submitted by the revision: {}; {} values staged that a revision's latched copies lacked\n", covered,
				std::exchange(rv.latchedMisses, 0));
		{
			std::string uncovered;
			for (std::uint32_t e = 0, count = EpochCount(); e < count; ++e)
				uncovered += fmt::format("{}{} {}", e ? ", " : "", EpochTraitsOf(e).name, std::exchange(rv.uncovered[e], 0));
			const std::uint64_t unbuiltTotal = unbuilt[kAsyncZPrepass] + unbuilt[kAsyncColour] + shadowUnbuilt;
			text += fmt::format("[DCLF] strict epochs: {} frames without the adopted snapshot's main recordings (DCLF not drawing yet, or a load screen up); "
								"{} graph builds at the "
								"build point, {} tickets of epochs not submitted given back for recordings; frames whose revision lacked an epoch's current recordings: {}; "
								"shadow views left to the engine: {} frames without the revision's shadow recording or the installed shadow payload; occlusion maps "
								"left to the engine for want of the revision's shape: {}; covered epochs without the installed publication's payload: Z-prepass {}, "
								"colour {}, shadow {}{}\n",
				std::exchange(rv.uncoveredFrames, 0), std::exchange(rv.builds, 0), std::exchange(rv.ticketsReleased, 0), uncovered, std::exchange(shadowUnrecorded, 0), std::exchange(occlusionUnrecorded, 0),
				unbuilt[kAsyncZPrepass], unbuilt[kAsyncColour], shadowUnbuilt, unbuiltTotal ? " <- UNBUILT" : "");
			// Why the first of those frames had no main recordings.
			if (!rv.firstUncovered.empty())
				text += fmt::format("[DCLF] the first frame without the main recordings since the last report, {}\n", std::exchange(rv.firstUncovered, {}));
			unbuilt = {};
			shadowUnbuilt = 0;
		}
		return text;
	}

	std::string IndirectDraws::Impl::StoresReport()
	{
		// The stores RunAhead writes, read and reset only here in the builder's pass. The render thread's report never touches them.
		std::string text;
		if (auto& rows = mainRows; rows.builds) {
			text += fmt::format("[DCLF] main rows: {} builds; a build: {:.1f} material and {:.1f} pipeline rows written; {} material and {} pipeline rows held, "
								"{} resyncs; material rows written again by what moved: record {}, frame values {}, lookup {}, shared {}, "
								"technique bindings {}, projected {}, constant tables {}\n",
				rows.builds, double(rows.materialsWritten) / rows.builds, double(rows.pipelinesWritten) / rows.builds, rows.material.Size(), rows.pipeline.Size(), rows.resyncs,
				rows.keyMoved[0], rows.keyMoved[1], rows.keyMoved[2], rows.keyMoved[3], rows.keyMoved[4], rows.keyMoved[5], rows.keyMoved[6] + rows.keyMoved[7]);
			rows.builds = rows.materialsWritten = rows.pipelinesWritten = rows.resyncs = 0;
			rows.keyMoved = {};
			// Material row copies since the last report. KeptArray copies only the chunks a held view shares.
			static KeptCopyStats lastCopies;
			const KeptCopyStats copies = rows.material.CopyStats();
			text += fmt::format("[DCLF] material rows copied: {} tables, {} chunks ({:.1f} KB), {} chunks reused, {} allocated\n", copies.tableCopies - lastCopies.tableCopies,
				copies.chunkCopies - lastCopies.chunkCopies, double(copies.bytesCopied - lastCopies.bytesCopied) / 1024.0, copies.chunkReuses - lastCopies.chunkReuses,
				copies.chunkAllocations - lastCopies.chunkAllocations);
			lastCopies = copies;
		}
		text += Draws::MainPairsReport(mainRows);
		{
			// Payloads installed, sealed draws that waited or were replaced, then per part its versions, uploads, copies, suspensions and failures,
			// its pool and its journals' floor.
			auto& b = snapshotBuilder;
			text += fmt::format("[DCLF] scene payload (D5): {} installed; {} draws waited for the frame to publish, {} replaced unpublished\n",
				payloadsInstalled.exchange(0, std::memory_order_relaxed), std::exchange(b.publicationsWaited, 0), std::exchange(b.replacedUnpublished, 0));
			const auto parts = Draws::PayloadPools::TakeReport();
			for (std::size_t p = 0; p < Draws::kPayloadParts; ++p) {
				const auto& r = parts[p];
				text += fmt::format("[DCLF] payload {} versions: {} built, {:.1f} KB uploaded, {:.1f} KB copied ({} whole), {} suspensions, {} failed{}; {} backings "
									"{:.2f} MB; floor {}\n",
					Draws::PayloadPools::kPartNames[p], r.built, double(r.uploadedBytes) / 1024.0, double(r.copiedBytes) / 1024.0, r.wholeCopies, r.suspensions,
					r.failures, r.failures ? " <- PAYLOAD VERSIONS FAILED" : "", r.liveBackings, double(r.liveBytes) / (1024.0 * 1024.0),
					r.floor ? fmt::format("{}", *r.floor) : std::string("none"));
			}
		}
		auto& kept = Diagnostics::DrawsState::Get().kept;
		if (auto* store = &objectStore; store->updates) {
			auto& parity = kept.objects;
			text += fmt::format("[DCLF] persistent object records: {} updates, {:.1f} records rewritten an update, {} records held, {} resyncs, {} collisions; parity {} checked, {} differ{}\n",
				store->updates, static_cast<double>(store->rewritten) / store->updates, store->records.Size(), store->resyncs, store->collisions, parity.checks,
				parity.mismatches, store->collisions && parity.checks ? std::string(" <- DIFFER") : parity.Verdict(true));
			std::string causes;
			for (std::uint32_t c = 0; c < kChangeCauseCount; ++c)
				if (store->byCause[c])
					causes += fmt::format("{}{} {}", causes.empty() ? "" : ", ", kChangeCauseNames[c], store->byCause[c]);
			text += fmt::format("[DCLF] object record updates by what changed: {} only placements and palettes, {} structural{}{}\n", store->streamOnly,
				store->structural, causes.empty() ? "" : " (by cause: ", causes.empty() ? "" : causes + ")");
			store->streamOnly = store->structural = 0;
			store->byCause = {};
			store->updates = store->rewritten = store->resyncs = store->collisions = 0;
			parity.Reset();
		}
		if (auto& k = shadowEngine->shadowKept; k.builds) {
			// The objects it holds. Its own region exists only under CS_DCLF_BUILD_PARITY.
			const std::size_t entries = static_cast<std::size_t>(std::count_if(k.heldModes.begin(), k.heldModes.end(), [](std::uint8_t a_modes) { return a_modes != 0; }));
			text += fmt::format(
				"[DCLF] persistent shadow state: {} builds, {:.1f} entries and {:.1f} material rows written a build, {:.1f} list entries recounted a build, {} entries "
				"and {} material rows held, {} resyncs; parity {} inputs checked, {} differ{}\n",
				k.builds, static_cast<double>(k.entriesWritten) / k.builds, static_cast<double>(k.rowsWritten) / k.builds, static_cast<double>(k.entriesCounted) / k.builds,
				entries, k.rows.Size(), k.resyncs, kept.shadow.checks, kept.shadow.mismatches, kept.shadow.Verdict(true));
			if (!kept.shadowMissingBy.empty()) {
				std::string why;
				for (const auto& [reason, count] : kept.shadowMissingBy)
					why += fmt::format("{}{} {} (first {})", why.empty() ? "" : ", ", reason, count, kept.shadowMissingFirst[reason]);
				text += fmt::format("[DCLF] persistent shadow state: inputs of the per-frame build only, by why: {}\n", why);
				kept.shadowMissingBy.clear();
				kept.shadowMissingFirst.clear();
			}
			k.builds = k.entriesWritten = k.rowsWritten = k.resyncs = k.entriesCounted = 0;
			kept.shadow.Reset();
		}
		if (auto* store = &extrasStore; store->updates || kept.extras.checks) {
			// Each extras version against its own mirror.
			text += fmt::format("[DCLF] persistent extras rows: {} updates, {} resyncs; payload versions parity {} versions checked ({} mirrored), {} differ "
								"({} rows of freed blocks not compared){}\n",
				store->updates, store->resyncs, kept.extras.checks, kept.extrasMirrors.size(), kept.extras.mismatches,
				std::exchange(kept.extrasFreedRows, 0), kept.extras.Verdict(true));
			store->updates = store->resyncs = 0;
			kept.extras.Reset();
		}
		if (auto* store = &geometryStore; store->updates) {
			text += fmt::format("[DCLF] persistent geometry table: {} updates, {:.2f} slots repacked an update, {} slots held, {} resyncs; parity {} checked, {} differ{}\n",
				store->updates, static_cast<double>(store->rewritten) / store->updates, store->packed.Size(), store->resyncs, kept.geometry.checks, kept.geometry.mismatches,
				kept.geometry.Verdict(true));
			store->updates = store->rewritten = store->resyncs = 0;
			kept.geometry.Reset();
		}
		// The exclusion caches belong to the local shadow contribution, on this thread.
		auto& sunExclusionCache = Features::Shadows::Local::ExclusionCacheOf(Api::ShadowSource::Sun);
		for (auto* cache : { &sunExclusionCache, &Features::Shadows::Local::ExclusionCacheOf(Api::ShadowSource::Point) }) {
			if (auto& c = *cache; c.builds) {
				text += fmt::format("[DCLF] {} exclusion: {} builds: {} the same exclusion again (nothing moved), {} updated by what moved ({} for newer candidates), {} judged whole; "
									"{:.4f} ms a build (max {:.3f})\n",
					cache == &sunExclusionCache ? "sun" : "paraboloid", c.builds, c.same, c.reused - c.same, c.translated, c.builds - c.reused, c.buildMs / c.builds,
					c.buildMaxMs);
				c.builds = c.reused = c.translated = c.same = 0;
				c.buildMs = c.buildMaxMs = 0.0;
			}
		}
		return text;
	}
}
