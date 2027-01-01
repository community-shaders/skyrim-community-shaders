// The render thread's side of the scene revisions: the build point, the revision inputs, and which epochs the adopted snapshot covers.

#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/DeferredRanges.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/Frame/Variables.h"
#include "Snapshot/FrameCamera.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/Runtime/IDescriptorService.h>
#include <Render/Runtime/IUploadService.h>

namespace SceneRenderer
{
	void IndirectDraws::BuildPoint()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		// DCLF's builds are only staged here. A Begin attaches one with the snapshot recorded on it, so a frame keeps its graph.
		impl->RegisterGraphBuilds();
		// Only the first build point makes the graph conditions here. Later they change at a Begin, with the revision that carried their
		// variables.
		Draws::FirstGraphConditions();
		impl->BuildIfAsked();
		// A failed build stops the graph.
		if (!RenderGraphRuntime::Get().IsActive())
			return;
		impl->SettleBuildState();
		impl->ReleaseTicketsForRecordings(*host, RenderGraphRuntime::Get().TakeSubmittedSegments());
	}

	void IndirectDraws::Impl::BuildIfAsked()
	{
		ServeRevisionRequests();
		// Through the runtime, so a lost device stops the graph instead of throwing into the frame.
		(void)RenderGraphRuntime::Get().BuildIfRequested("Drawcall Limit Fix's build point");
		PostRevisionInputs();
	}

	void IndirectDraws::Impl::ReleaseTicketsForRecordings(org::GraphHost& a_host, std::uint64_t a_submitted)
	{
		// A recording waits for the slot of its epoch's unsubmitted ticket, so epochs the last frame skipped give theirs back. Hosted epochs
		// have none of their own.
		if (!recordingsOutstanding.load(std::memory_order_acquire))
			return;
		for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs; ++e)
			if (const auto segment = EpochTraitsOf(e).segment;
				EpochTraitsOf(e).hostedBy == kNoEpoch && !(a_submitted & (std::uint64_t{ 1 } << static_cast<std::uint32_t>(segment))))
				(void)a_host.ReleaseEpochTicket(RenderGraphRuntime::EpochOf(segment));
	}

	void IndirectDraws::NoteRevisionInputs()
	{
		if (impl)
			impl->PostRevisionInputs();
	}

	namespace
	{
		/** @brief kMAIN's shape in the revision a_versions names, all of it addressed. Zero before the first adoption. */
		void NativeMainSize(const RenderGraph::Frame::Revision::FragmentVersions& a_versions, bool a_depth, MainViewport& a_out)
		{
			namespace Vars = RenderGraph::Frame::Vars;
			a_out.width = a_out.height = 0;
			if (!a_versions.variables)
				return;
			const auto shapes = a_versions.variables->Get(Vars::EngineTargetShapes());
			const auto& target = a_depth ? shapes.depths[static_cast<std::size_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)] :
			                               shapes.colours[static_cast<std::size_t>(RE::RENDER_TARGETS::kMAIN)];
			a_out.width = target.width;
			a_out.height = target.height;
		}
	}

	void IndirectDraws::Impl::PostRevisionInputs()
	{
		// Inputs can be posted before the first build point.
		RegisterGraphBuilds();
		RevisionInputs next;
		next.main = AheadMain();
		for (auto* participant : participants)
			participant->PostInputs(next);
		next.scene = scene;
		UpdateAheadInputs();
		next.ahead = aheadInputs;
		if (auto* host = RenderGraphRuntime::Get().Host()) {
			// Each segment records on its staged build when there is one. A staging in any segment makes every recording again.
			for (std::size_t segment = 0; segment < next.epochBuilds.size(); ++segment) {
				const auto kind = static_cast<RenderGraphRuntime::Segment>(segment);
				const auto epoch = RenderGraphRuntime::EpochOf(kind);
				const std::uint64_t staged = host->StagedGeneration(epoch);
				next.epochBuilds[segment] = staged ? staged : host->BuildGeneration(epoch);
				if (SceneRenderer::IsDclfSegment(kind))
					next.dclfBuilds[segment] = next.epochBuilds[segment];
			}
			if (auto* descriptors = host->Descriptors()) {
				next.resourceHeap = descriptors->GetSRVDescriptorHeap().GetHandle();
				next.samplerHeap = descriptors->GetSamplerDescriptorHeap().GetHandle();
			}
			next.asyncEpochs = host->AsyncEpochs();
			next.timestampMode = host->CurrentRecordingTimestampMode();
			next.uploads = host->RetainUploads();
		}
		next.build = CurrentBuildState();
		// Of the build the recordings are of, not the attached ones: the frame runs these conditions once it adopts the scene.
		next.cpuPipeline = next.build->conditions.cpuPipeline;
		next.shadowCandidates = shadowEngine->wantedViews;
		next.mainKnown = mainEpochInputs.known;
		next.viewport = mainEpochInputs.viewport;
		next.blockSizes = mainEpochInputs.blockSizes;
		// A frame revision's pending versions while its closure has DCLF epochs.
		auto frameVersions = RenderGraph::Frame::Revision::NextFragmentVersions();
		// kMAIN's shape in that revision, since the engine's live viewport takes a new window size before the frame's targets do.
		for (const std::size_t shape : { kDepthShape, kColourShape })
			if (next.mainKnown[shape])
				NativeMainSize(frameVersions, shape == kDepthShape, next.viewport[shape]);
		for (const auto& slot : ViewSlots()) {
			const auto& view = View(slot.view);
			const bool target = !Extensions::ViewEntryOf(slot.view).shape.OverMainView();
			next.views[ViewIndex(slot.view)] = { view.resources, view.targets,
				target ? (view.resources ? view.resources->width : 0u) : next.viewport[kColourShape].width,
				target ? (view.resources ? view.resources->height : 0u) : next.viewport[kColourShape].height, DepthRangeOf(slot.view),
				view.techniquesLeftOut.load(std::memory_order_relaxed) };
		}
		Extensions::PostSceneResourceInputs(next.resourceInputs);
		Extensions::PostFrameRowSetRows(next.poolRows);
		next.frameVersions = std::move(frameVersions.versions);
		next.frameVersionsSerial = frameVersions.serial;
		const auto& previous = postedInputs;
		const bool same = !DifferingField(next, previous);
		// What the producer reads by itself, such as the index pool's fragmentation. Nothing else would wake the builder in a still scene.
		const std::uint64_t volatiles = VolatileInputs(next);
		const bool volatilesMoved = std::exchange(postedVolatiles, volatiles) != volatiles;
		if (same && previous.generation) {
			if (volatilesMoved) {
				snapshotInputsMoved.store(true, std::memory_order_release);
				WakeSnapshotBuilder();
			}
			return;
		}
		next.generation = previous.generation + 1;
		postedInputs = next;
		revisionInputsSlot.Post(std::make_unique<RevisionInputs>(std::move(next)));
		(void)SnapshotPump();
		snapshotInputsMoved.store(true, std::memory_order_release);
		WakeSnapshotBuilder();
	}

	bool IndirectDraws::DecideCoverage()
	{
		// Before anything covers or draws. The view batches are null in GPU mode.
		Direct::FrameStart(impl->InstalledViewBatches());
		impl->DecideEpochCoverage();
		// All claims epochs or none.
		bool main = true;
		for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs && main; ++e)
			main = !EpochTraitsOf(e).claims || impl->EpochCovered(e);
		// A deferred range that a CS stage's pass draws has no epoch, so that pass must be in the frame's graphs.
		main = main && Draws::GpuRangeHostsReady();
		const std::uint32_t frame = Scene::FrameView::Get().SceneStep();
		// The frame driver checks the claims epochs, and tells a lost device or a stopped graph apart.
		if (main)
			for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs; ++e)
				if (const auto& traits = EpochTraitsOf(e);
					impl->revisions.verdicts[e] == EpochVerdict::Defect && RenderGraph::Frame::Recipes::Table::CoveredSegment(traits.segment))
					RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::Uncovered, RenderGraph::Frame::SegmentId::Count,
						fmt::format("DCLF: the {} epoch of frame {} is not covered: {}", traits.name, frame, CoverageState()));
		for (const auto& slot : ViewSlots())
			impl->DecideViewCoverage(slot.view, main, frame);
		return main;
	}

	std::string IndirectDraws::CoverageState() const
	{
		const auto& s = *impl;
		const auto& adopted = s.adoptedSnapshot;
		auto* host = RenderGraphRuntime::Get().Host();
		const auto* active = s.AdoptedRevision();
		const char* refusal = s.SceneRefusal();
		std::string epochs;
		for (std::uint32_t e = 0, count = EpochCount(); e < count; ++e) {
			// What DecideEpochCoverage read for it: its shape and its owner's recording.
			std::string inputs;
			if (!s.EpochCovered(e) && active) {
				const auto owner = EpochTraitsOf(e).hostedBy != kNoEpoch ? EpochTraitsOf(e).hostedBy : e;
				const auto& recordings = active->recordings[owner];
				const bool recorded = recordings && !recordings->recordings.empty() && recordings->recordings.front();
				const char* recording = !recorded ? "none" : host && host->EpochRecordingCurrent(*recordings->recordings.front()) ? "current" :
				                                                                                                                    "stale";
				inputs = fmt::format(" [shape {}, recording {}]", static_cast<bool>(active->shapes[e]), recording);
			}
			epochs += fmt::format("{}{} {}{}{}", e ? ", " : "", EpochTraitsOf(e).name, EpochVerdictName(s.revisions.verdicts[e]), EpochTraitsOf(e).claims ? " (claims)" : "", inputs);
		}
		std::string builds;
		for (std::size_t segment = 0; segment < static_cast<std::size_t>(RenderGraphRuntime::Segment::Count); ++segment)
			if (const auto kind = static_cast<RenderGraphRuntime::Segment>(segment); SceneRenderer::IsDclfSegment(kind))
				builds += fmt::format("{}{} {}/{}", builds.empty() ? "" : ", ", RenderGraphRuntime::SegmentName(kind), adopted ? adopted->epochBuilds[segment] : 0,
					host ? host->BuildGeneration(RenderGraphRuntime::EpochOf(kind)) : 0);
		return fmt::format(
			"adopted snapshot serial {}: {} (builds {} (recorded on/attached)), CPU pipeline {} (view batches {}, forward batches {}); epochs: {}",
			adopted ? adopted->serial : 0, refusal ? refusal : "can be drawn", builds, Draws::CpuFrame(), Direct::FrameBatches() != nullptr, Direct::ForwardBatches() != nullptr, epochs);
	}

	const char* IndirectDraws::Impl::SceneRefusal() const
	{
		const auto& adopted = adoptedSnapshot;
		if (!adopted || !adopted->revision)
			return "no scene";
		if (!adopted->drawsComplete || !adopted->draws)
			return "its draws are not complete";
		if (!adopted->payload)
			return "no payload";
		// The main resources change only before DCLF first draws.
		if (!adopted->draws->main || adopted->draws->main->inputs.addresses.identity != resources.get())
			return "its payload is for other main resources";
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return "no graph host";
		// The scene's staged builds attached with it.
		for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment) {
			const auto kind = static_cast<RenderGraphRuntime::Segment>(segment);
			if (SceneRenderer::IsDclfSegment(kind) && adopted->epochBuilds[segment] != host->BuildGeneration(RenderGraphRuntime::EpochOf(kind)))
				return "recorded on another graph build";
		}
		if (sceneVersionsStale)
			return "it binds a version the frame does not read";
		if (!PayloadPools::Available())
			return "no payload pools";
		if (!FrameValues::Get().Available())
			return "no frame values";
		// A scene sealed before an idle buffer move may name old addresses. The move wakes the producer to seal a new one.
		if (!adopted->versions || !SceneBufferSet::Get().AddressesCurrent(*adopted->versions))
			return "its buffers' addresses moved";
		return nullptr;
	}

	void IndirectDraws::Impl::DecideEpochCoverage()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		const auto* active = AdoptedRevision();
		const bool drawable = !SceneRefusal();
		const bool cpu = Draws::CpuFrame(), viewBatches = Direct::FrameBatches(), forwardBatches = Direct::ForwardBatches();
		// Whether what the CPU culled for the epoch is there and has a site that draws it.
		const auto batchesReady = [&](const EpochTraits& a_traits) {
			const bool view = a_traits.shape == ShapeKind::View;
			if (cpu)
				return viewBatches && (!view || Direct::ViewSiteLive(a_traits.index));
			// The GPU-driven graph's forward objects and first person's come from the CPU. The adopted scene always has their batches.
			const bool fromCpu = view ? Extensions::ViewInCpuPipeline(Api::ViewSetAt(a_traits.index)) && Extensions::ViewEntryOf(Api::ViewSetAt(a_traits.index)).shape.OverMainView() :
			                            a_traits.segment == RenderGraphRuntime::Segment::Forward;
			return forwardBatches || !fromCpu;
		};
		// Whether the epoch, or its host for it, has a recording for the graph as built now. An epoch without passes on the CPU pipeline needs none.
		const auto recorded = [&](std::uint32_t a_epoch, std::uint32_t a_host) {
			const auto owner = a_host != kNoEpoch ? a_host : a_epoch;
			if (cpu && !Draws::CpuPipelineRecords(owner))
				return true;
			const auto& recordings = active->recordings[owner];
			return recordings && !recordings->recordings.empty() && recordings->recordings.front() && host->EpochRecordingCurrent(*recordings->recordings.front()) &&
			       (a_host == kNoEpoch || recordings->Carries(a_epoch));
		};
		// Nothing below looks past what this Begin adopted. A host comes before the epochs it runs.
		const bool notDrawing = Scene::FrameView::Get().NotDrawingYet();
		const bool loading = FrameGlobals::Current().loading;
		bool ran = false;
		for (std::uint32_t e = 0, epochs = EpochCount(); e < epochs; ++e) {
			const auto& traits = EpochTraitsOf(e);
			const auto hostVerdict = traits.hostedBy != kNoEpoch ? revisions.verdicts[traits.hostedBy] : EpochVerdict::Drawn;
			const bool shape = active && active->shapes[e];
			const bool drawn = drawable && shape && hostVerdict == EpochVerdict::Drawn && batchesReady(traits) && recorded(e, traits.hostedBy);
			ran |= drawn;
			revisions.verdicts[e] = drawn                                ? EpochVerdict::Drawn :
			                        notDrawing                           ? EpochVerdict::NotDrawing :
			                        loading                              ? EpochVerdict::LoadScreen :
			                        !shape                               ? EpochVerdict::NoShape :
			                        hostVerdict == EpochVerdict::NoShape ? EpochVerdict::HostNotDrawn :
			                                                               EpochVerdict::Defect;
		}
		// A frame revision with DCLF epochs waits for DCLF's scene only while they run.
		if (ran)
			sceneRecordedFrames.fetch_add(1, std::memory_order_release);
	}

	std::shared_ptr<const FamilyPipelines> IndirectDraws::AdoptedFamilyPipelines(Api::DrawFamily a_family) const
	{
		const auto* active = impl ? impl->AdoptedRevision() : nullptr;
		if (!active)
			return nullptr;
		const auto& frame = active->shapes[EpochOfShape(ShapeKind::Main, static_cast<std::uint32_t>(kDepthShape))].main;
		return frame ? frame->families[static_cast<std::size_t>(a_family)] : nullptr;
	}

	void IndirectDraws::Impl::DecideViewCoverage(ViewKind a_kind, bool a_main, std::uint32_t a_frame)
	{
		// The view's feature decides from these, so all are filled.
		const auto& epochs = ViewEpochsOf(a_kind).epochs;
		auto& view = View(a_kind);
		const auto& r = view.resources;
		Api::ViewCoverage coverage;
		coverage.main = a_main;
		coverage.on = Extensions::ViewRegistered(a_kind);
		coverage.epochsCovered = EpochCovered(epochs[0]) && (epochs[1] == kNoEpoch || EpochCovered(epochs[1]));
		coverage.targetImported = r && r->target;
		coverage.rebuildPending = r && r->rebuildPending;
		coverage.mainResourcesCurrent = r && r->main && r->main == resources && r->main->native[1];
		coverage.frame = a_frame;
		// A set without its own rule draws whenever its epochs and target are there.
		const auto& entry = Extensions::ViewEntryOf(a_kind);
		view.covered = entry.covered ? entry.covered(coverage) : coverage.on && coverage.epochsCovered && coverage.targetImported;
	}

	bool IndirectDraws::Impl::EpochCovered(std::uint32_t a_epoch) const
	{
		return a_epoch < revisions.verdicts.size() && revisions.verdicts[a_epoch] == EpochVerdict::Drawn;
	}
}
