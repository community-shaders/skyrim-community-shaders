// RenderGraphRuntime's epoch execution: ExecuteEpoch and TryExecuteEpoch, external epochs, the epoch hooks, epoch failures
// and the build points.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"

const char* RenderGraphRuntime::Impl::SegmentLabel(Segment a_segment)
{
	// A fragment source's segment is named by its source.
	if (const char* label = RenderGraph::Frame::Revision::FragmentSegmentLabel(static_cast<std::uint32_t>(a_segment), false))
		return label;
	if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment)))
		return anchor->label;
	return "CS render graph";
}

const char* RenderGraphRuntime::Impl::InputsLabel(Segment a_segment)
{
	if (const char* label = RenderGraph::Frame::Revision::FragmentSegmentLabel(static_cast<std::uint32_t>(a_segment), true))
		return label;
	if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment)))
		return anchor->inputs;
	return "CS render graph: feature inputs";
}

std::uint64_t RenderGraphRuntime::TakeSubmittedSegments()
{
	return impl ? std::exchange(impl->submittedSegments, std::uint64_t{ 0 }) : 0;
}

void RenderGraphRuntime::PollEpochFailures()
{
	if (!IsActive())
		return;
	try {
		(void)impl->host->PollEpochFailures();
	} catch (const std::exception& e) {
		logger::error("[ORG] an epoch failure's handler failed: {}", e.what());
	}
}

bool RenderGraphRuntime::GuardedBuild(const std::function<bool()>& a_build)
{
	FrameAnchors::BeforeGpuWork("a build point");
	try {
		return a_build();
	} catch (const std::exception& e) {
		// The host's thread failed or a build threw. Nothing of the graph runs from here.
		logger::error("[ORG] Render graph build failed, disabling the graph: {}", e.what());
		impl->faulted = true;
		disabledReason = e.what();
		FaultIsFatal(fmt::format("a build failed ({})", e.what()));
		return false;
	}
}

bool RenderGraphRuntime::BuildIfRequested(std::string_view a_caller)
{
	if (!IsActive())
		return false;
	++buildPoints;
	return GuardedBuild([&] { return impl->builds->Poll(a_caller); });
}

bool RenderGraphRuntime::BuildsSettled() const
{
	return !impl || impl->builds->Settled();
}

bool RenderGraphRuntime::RebuildRequestedUnstaged() const
{
	return impl && impl->builds->UnstagedRebuildRequested();
}

bool RenderGraphRuntime::BuildSetupGraphs(std::string_view a_caller)
{
	if (!IsActive())
		return false;
	++buildPoints;
	return GuardedBuild([&] { return impl->builds->BuildSetupGraphs(a_caller); });
}

void RenderGraphRuntime::OnEpochFailed(std::uint32_t a_epoch, bool a_keptGraph, const std::string& a_error)
{
	// Epochs are segment values, so a failure outside them is the whole graph's.
	if (a_epoch >= static_cast<std::uint32_t>(Segment::Count)) {
		logger::error("[ORG] Render graph failed, disabling the graph: {}", a_error);
		impl->faulted = true;
		disabledReason = a_error;
		FaultIsFatal(a_error);
		return;
	}
	const auto epochSegment = static_cast<Segment>(a_epoch);
	// Graph mode does not drop a failed epoch's clients or hand its work back to the engine.
	FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(epochSegment), a_error));
	logger::error("[ORG] {} failed ({}); the other epochs run on: {}", Impl::SegmentLabel(epochSegment),
		a_keptGraph ? "its previous graph still runs" : "it runs nothing until it is built again", a_error);
	// The frame anchors drop the clients of the stage's failed build and build the stage again without them.
	if (FrameAnchors::NamesOf(a_epoch)) {
		FrameAnchors::OnEpochFailed(a_epoch, a_error, a_keptGraph);
		return;
	}
	// A fragment source's epoch goes to its source.
	if (RenderGraph::Frame::Revision::FragmentEpochFailed(a_epoch, Impl::SegmentLabel(epochSegment), a_error))
		return;
	// Outside graph mode any other epoch now fails ExecuteEpoch, and its feature falls back to D3D11.
}

std::uint32_t RenderGraphRuntime::EpochOf(Segment a_segment)
{
	return static_cast<std::uint32_t>(a_segment);
}

namespace
{
	// SetEpochHooks. Work hosted in another module's epoch, for every submission path.
	std::atomic<void (*)(RenderGraphRuntime::Segment)> epochStartingHook{ nullptr };
	std::atomic<void (*)(RenderGraphRuntime::Segment)> epochCommitHook{ nullptr };
}

std::shared_ptr<org::ExternalEpochExecution> RenderGraphRuntime::ExecuteExternalEpoch(Segment a_segment,
	const std::function<void(org::RenderGraph&)>& a_beforePrepare, std::shared_ptr<const void> a_resourceOwner)
{
	ZoneScopedN("CS.ORG.ExecuteExternalEpoch");
	if (!IsActive())
		return nullptr;
	// As in ExecuteEpoch, the hosted work sees the submission first and its commit writes the run's data first.
	if (const auto starting = epochStartingHook.load(std::memory_order_acquire))
		starting(a_segment);
	FrameAnchors::BeforeGpuWork("another epoch", static_cast<std::uint32_t>(a_segment));
	impl->CloseLeftOpenExternal();
	impl->TakeCompletedEpochs();
	std::function<void(org::RenderGraph&)> beforePrepare;
	if (a_beforePrepare) {
		beforePrepare = [&](org::RenderGraph& a_graph) {
			ScopedPerfEvent inputsEvent(Impl::InputsLabel(a_segment));
			if (const auto commit = epochCommitHook.load(std::memory_order_acquire))
				commit(a_segment);
			a_beforePrepare(a_graph);
		};
	}
	const char* label = Impl::SegmentLabel(a_segment);
	RenderGraph::UndeclaredAccess::EpochScope undeclaredScope(label);
	auto outer = impl->OpenEpochStream();
	try {
		impl->host->SubmitEpoch(EpochOf(a_segment), beforePrepare, std::move(a_resourceOwner));
	} catch (...) {
		// The ticket may have submitted its compute work before the throw. Its execution, if the host made one, is signalled
		// unexecuted in the epoch's place, with the stream's exit wait.
		if (!impl->EmitEpoch(impl->host->TakeExternalExecution(), impl->CloseEpochStream(std::move(outer)), false, label))
			logger::error("[ORG] {}: DXVK rejected a failed epoch's commands", label);
		throw;
	}
	impl->MarkEpoch(impl->host->LastHostFrame(), a_segment);
	auto execution = impl->host->TakeExternalExecution();
	// Open until the caller emits it (EmitExternalEpoch) or closes it (CloseExternalEpoch).
	impl->externalOpen = true;
	impl->externalExecution = execution;
	impl->externalOuter = std::move(outer);
	impl->externalLabel = label;
	impl->RecordStreamEvent(execution ? "external epoch" : "external epoch without an execution", label);
	return execution;
}

bool RenderGraphRuntime::EmitExternalEpoch(const SegmentRecorder& a_recorder)
{
	if (!IsActive())
		return false;
	// No epoch is open (its submission failed, or it had nothing to submit): the caller's recording alone.
	if (!impl->externalOpen)
		return impl->EmitEpoch(nullptr, nullptr, true, a_recorder.label, &a_recorder);
	return impl->CloseExternal(true, &a_recorder);
}

void RenderGraphRuntime::CloseExternalEpoch()
{
	if (!IsActive() || !impl->externalOpen)
		return;
	if (!impl->CloseExternal(false, nullptr))
		logger::error("[ORG] {}: DXVK rejected the epoch's commands", impl->externalLabel);
}

bool RenderGraphRuntime::ExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare,
	std::shared_ptr<const void> a_resourceOwner)
{
	return TryExecuteEpoch(a_segment, a_beforePrepare, std::move(a_resourceOwner)) == EpochResult::Submitted;
}

void RenderGraphRuntime::AfterEmission(std::function<void()> a_work)
{
	if (impl && impl->joinOpen) {
		impl->afterEmission.push_back(std::move(a_work));
		return;
	}
	a_work();
}

void RenderGraphRuntime::SetEpochHooks(EpochHooks a_hooks)
{
	epochStartingHook.store(a_hooks.starting, std::memory_order_release);
	epochCommitHook.store(a_hooks.commit, std::memory_order_release);
}

RenderGraphRuntime::EpochResult RenderGraphRuntime::TryExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare,
	std::shared_ptr<const void> a_resourceOwner)
{
	ZoneScopedN("CS.ORG.ExecuteEpoch");
	if (!IsActive())
		return EpochResult::Stopped;
	if (const auto starting = epochStartingHook.load(std::memory_order_acquire))
		starting(a_segment);
	// Native mode: the stages that commit first and this epoch reach the submission thread together, as one group: their queue
	// submissions can share a vkQueueSubmit. A drain or a submitted point inside hands them over first. Guest mode hands each
	// ticket over at once: DXVK's CS thread may already wait for it.
	std::optional<org::GraphHost::SubmissionGroup> submissionGroup;
	if (impl->native && QueuesSubmissions())
		submissionGroup.emplace(*impl->host);
	// An epoch submitted while another epoch's stages commit (below) is joined to that epoch. Its ticket is submitted here as
	// before, but its execution is left in the host, and the outer epoch's ticket appends its own (GraphHost::TakeExternalExecution).
	// The outer epoch emits both as one execution, with one compute exit and one flush of the pending submits.
	const bool joined = impl->joinOpen;
	// Guest mode: the epoch's place in DXVK's stream, which its tickets and those of the stages joined to it carry.
	std::shared_ptr<Impl::EpochStream> outerStream;
	bool streamOpen = false;
	if (!joined) {
		impl->batching = !impl->native;
		impl->pendingCount = 0;
		impl->joinOpen = true;
		if (!impl->native) {
			outerStream = impl->OpenEpochStream();
			streamOpen = true;
		}
	}
	// The outer epoch's emission: its execution (the joined epochs' too) in its place in DXVK's stream, with its compute entry
	// and exit. a_execute false signals the segments unexecuted.
	const auto emit = [&](bool a_execute) {
		auto execution = impl->host->TakeExternalExecution();
		auto stream = streamOpen ? impl->CloseEpochStream(std::move(outerStream)) : nullptr;
		streamOpen = false;
		return impl->EmitEpoch(std::move(execution), std::move(stream), a_execute, Impl::SegmentLabel(a_segment));
	};
	{
		struct CloseJoin
		{
			bool& open;
			bool outer;
			~CloseJoin()
			{
				if (outer)
					open = false;
			}
		} closeJoin{ impl->joinOpen, !joined };
		// Stages whose commit point this epoch is commit first, joined to this epoch.
		FrameAnchors::BeforeGpuWork("another epoch", static_cast<std::uint32_t>(a_segment));
	}
	impl->CloseLeftOpenExternal();
	// Read by passes while the frame prepares and records, all before ExecuteFrame returns.
	segment = a_segment;
	ZoneText(Impl::SegmentLabel(a_segment), std::strlen(Impl::SegmentLabel(a_segment)));
	// Undeclared accesses made meanwhile on this thread (the commits, the inputs) name this epoch.
	RenderGraph::UndeclaredAccess::EpochScope undeclaredScope(Impl::SegmentLabel(a_segment));
	// The epoch's CPU side in capture tools. Its submissions carry a queue label of the same name.
	ScopedPerfEvent epochEvent(Impl::SegmentLabel(a_segment));
	const auto start = std::chrono::steady_clock::now();
	if (!impl->native) {
		// The graph's batches land in DXVK's stream between the D3D11 work issued before and after. Entry and exit barriers order the memory.
		impl->streamThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
	}
	impl->TakeCompletedEpochs();
	const auto completed = std::chrono::steady_clock::now();
	// The outer epoch's end after a failure: the joined epochs' execution still goes into the stream.
	const auto closeAfterFailure = [&] {
		if (joined)
			return;
		(void)emit(true);
		if (impl->batching)
			(void)impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment));
	};
	// AfterEmission's work for the epochs that joined this one, once this epoch is emitted or failed.
	struct RunAfterEmission
	{
		Impl& impl;
		bool outer;
		~RunAfterEmission()
		{
			if (!outer)
				return;
			for (auto& work : std::exchange(impl.afterEmission, {}))
				work();
		}
	} runAfterEmission{ *impl, !joined };
	try {
		// An epoch with no graph builds at its submission on this thread. That is logged after the first world frame.
		if (!impl->host->Graph(EpochOf(a_segment)) && !impl->host->EpochFailed(EpochOf(a_segment)))
			impl->builds->WarnSynchronous(fmt::format("{} has no graph and is built at its submission", Impl::SegmentLabel(a_segment)), "ExecuteEpoch");
		std::function<void(org::RenderGraph&)> beforePrepare;
		if (a_beforePrepare) {
			beforePrepare = [&](org::RenderGraph& a_graph) {
				ScopedPerfEvent inputsEvent(Impl::InputsLabel(a_segment));
				// Work other modules keep in this epoch's graph writes its run's data first (SetEpochHooks).
				if (const auto commit = epochCommitHook.load(std::memory_order_acquire))
					commit(a_segment);
				a_beforePrepare(a_graph);
			};
		}
		impl->host->SubmitEpoch(EpochOf(a_segment), beforePrepare, a_resourceOwner);
		impl->MarkEpoch(impl->host->LastHostFrame(), a_segment);
		if (joined) {
			// Emitted with the outer epoch's execution.
			impl->submittedSegments |= std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment);
			impl->failedEpochsLogged &= ~(std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment));
			return EpochResult::Submitted;
		}
		// An in-stream epoch: its graphics work into DXVK's own command stream, here.
		if (!emit(true))
			throw std::runtime_error("DXVK took no external commands for an in-stream epoch");
		if (impl->batching && !impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment)))
			throw std::runtime_error("DXVK rejected the epoch's submissions");
		const auto elapsed = std::chrono::steady_clock::now() - start;
		{
			// Since ExecuteEpoch's last lap (the completions): the host's call and the stream's close.
			const double totalUs = std::chrono::duration<double, std::micro>(elapsed).count();
			const auto& t = impl->host->LastFrameTimings();
			const double sinceCompletions = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - completed).count();
			const double hostUs = t.buildUs + t.ticketWaitUs + t.releaseUs + t.beforePrepareUs + t.checkUs + t.uploadsUs + t.submitUs + t.postUs;
			const double closeUs = (std::max)(0.0, sinceCompletions - hostUs);
			const double inputsUs = t.beforePrepareUs;
			const double submitUs = t.ticketWaitUs + t.submitUs + closeUs;
			epochTotals.inputsUs += inputsUs;
			epochTotals.submitUs += submitUs;
			epochTotals.overheadUs += (std::max)(0.0, totalUs - inputsUs - submitUs);
			++epochTotals.epochs;
		}
		impl->submittedSegments |= std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment);
		impl->failedEpochsLogged &= ~(std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment));
		return EpochResult::Submitted;
	} catch (const org::GraphHost::EpochCopiesBusyError& e) {
		// A revision-driven epoch ran more often since Present than it has published copies.
		// Nothing was submitted or failed, so the caller falls back for this run.
		closeAfterFailure();
		if (const std::uint64_t bit = std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment); !(impl->copiesBusyLogged & bit)) {
			impl->copiesBusyLogged |= bit;
			logger::info("[ORG] {} ran more than its {} published copies in one frame; runs past them fall back until the next Present", Impl::SegmentLabel(a_segment),
				e.copies);
		}
		return EpochResult::Skipped;
	} catch (const org::GraphHost::EpochFailedError& e) {
		// Only this epoch's graph failed and nothing was submitted. Fatal in graph mode. Otherwise its owner hears at the next
		// PollEpochFailures, and the caller falls back until then.
		FaultIsFatal(fmt::format("{} did not run, its graph failed ({})", Impl::SegmentLabel(a_segment), e.what()));
		closeAfterFailure();
		if (const std::uint64_t bit = std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment); !(impl->failedEpochsLogged & bit)) {
			impl->failedEpochsLogged |= bit;
			logger::error("[ORG] {} did not run, its graph failed (the other epochs run on): {}", Impl::SegmentLabel(a_segment), e.what());
		}
		return EpochResult::EpochFailed;
	} catch (const std::exception& e) {
		// What the graph committed still goes to DXVK in order, then the graph stops. The outer epoch's execution is signalled
		// unexecuted in its place, since compute work may wait for its segments. A joined epoch's goes with the outer's.
		if (!joined) {
			if (!emit(false))
				logger::error("[ORG] {}: DXVK rejected a failed epoch's commands", Impl::SegmentLabel(a_segment));
			if (impl->batching)
				(void)impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment));
		}
		// Fatal in graph mode. Outside it the graph stops and callers fall back to D3D11.
		logger::error("[ORG] Render graph epoch failed, disabling the graph: {}", e.what());
		// What the host held when it failed: its runs in flight, what each waits for, and the timelines (read racily, for the report).
		if (impl->host)
			logger::error("[ORG] host state at the failure: {}", impl->host->DescribeAsyncState());
		impl->faulted = true;
		disabledReason = e.what();
		FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(a_segment), e.what()));
		return EpochResult::Stopped;
	}
}
