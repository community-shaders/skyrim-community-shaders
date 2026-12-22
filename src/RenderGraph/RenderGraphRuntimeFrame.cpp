// RenderGraphRuntime's frame boundaries: frame pacing, Renderer::Begin, the seal after a present, the submission thread's
// queue, and owners released once D3D11's or the graph's work is done.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraphRuntimeInternal.h"
#include "StallProbe.h"
#include "Vram/BlockTrim.h"
#include "Vram/Target.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/FrameArena.h>
#include <Render/Capture/CommandLog.h>
#include <Render/RenderGraph/RenderGraphTypes.h>
#include <Render/Runtime/IStatisticsService.h>
#include <Render/Runtime/IUploadService.h>
#include <OpenRenderGraph/Runtime.h>

std::shared_ptr<rhi::TimelinePtr> RenderGraphRuntime::FrameWaitTimeline() const
{
	return IsActive() ? impl->frameWaitTimeline : nullptr;
}

std::shared_ptr<const void> RenderGraphRuntime::DeviceOwner() const
{
	return IsActive() ? impl->device : std::shared_ptr<const void>{};
}

void RenderGraphRuntime::SignalFramePace(bool a_active)
{
	// The frame's end on the render thread. Shader hot reload's owner point, and where finished D3D11 releases are freed.
	ServicePipelineReload();
	ServiceD3D11Releases();
	RenderGraph::Engine::Tripwire::ServiceRetired();
	// Epoch failures go to their owners at the next adoption point (Frame::Driver::OnBegin), not here.
	if (!IsActive() || !impl->framePace || !a_active)
		return;
	auto& state = *impl;
	// In D3D11 stream order, after every command of the frame: the GPU signals it once the frame's work is done.
	const VkSemaphoreSubmitInfo signal{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, state.framePace, state.framePaceValue + 1,
		VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
	DxvkOrgInteropSubmission submission{};
	submission.version = DXVK_ORG_INTEROP_VERSION;
	submission.signalCount = 1;
	submission.signals = &signal;
	submission.onSubmitted = &Impl::OnStreamSubmitted;
	submission.user = impl.get();
	submission.label = "CS ORG: frame pace";
	state.streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
	if (FAILED(state.enqueueSubmission(globals::d3d::device, &submission))) {
		state.streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
		return;
	}
	++state.framePaceValue;
	state.framePaceSignalled = true;
}

void RenderGraphRuntime::OnRendererBegin()
{
	const auto frame = RenderGraph::FrameClock::clock.Begin();
	if (FrameAnchors::IsRenderOwner())
		Get().NoteFrameBegin(frame);
}

void RenderGraphRuntime::NoteGpuCompleted(std::uint64_t a_frame)
{
	RenderGraph::FrameClock::clock.NoteGpuCompleted(a_frame);
}

namespace
{
	/**
	 * @brief Times the kept recordings per pass while the profiler has a consumer (the performance overlay, DevBench, a test) or a
	 * diagnostic capture times epochs (BeginCaptureTiming). Every native stage and most guest epochs are kept recordings, and
	 * those record timestamps only in that mode, so without it the overlay listed no render graph pass. Back to the startup mode
	 * once both have been idle a while. Each switch rebuilds the graphs. A capture overrides CS_ORG_RECORDING_TIMESTAMPS; the
	 * profiler does not.
	 */
	/**
	 * @brief Sets the kept recordings' timestamp mode, and keeps ORG's shared pass-timing pools only while some mode is on.
	 * Those pools hold two queries per pass per run lease (about 800k), and while the mode is Off nothing reads them.
	 */
	template <class State>
	void SetTimestampMode(State& a_state, org::RecordingTimestampMode a_mode)
	{
		if (a_state.orgRuntime)
			if (const auto& statistics = a_state.orgRuntime->Statistics())
				statistics->SetSharedTimestamps(a_mode != org::RecordingTimestampMode::Off);
		a_state.host->SetRecordingTimestampMode(a_mode);
	}

	template <class State>
	void FollowProfilerTimestamps(State& a_state)
	{
		if (!a_state.host)
			return;
		const bool capture = a_state.captureTiming.load(std::memory_order_relaxed);
		const bool profiler = !a_state.timestampModeForced && globals::profiler && globals::profiler->IsActive();
		if (!capture && !profiler && !a_state.profilerTimestamps)
			return;
		constexpr std::uint32_t kIdleFrames = 300;
		if (capture || profiler) {
			a_state.profilerIdleFrames = 0;
			if (!a_state.profilerTimestamps) {
				a_state.profilerTimestamps = true;
				SetTimestampMode(a_state, org::RecordingTimestampMode::Passes);
				logger::info("[ORG] {}: the kept recordings record a timestamp per pass", capture ? "a diagnostic capture times epochs" : "the profiler is in use");
				// Only epochs submitted from here count toward the capture's readiness.
				if (capture && globals::state)
					a_state.captureFromRenderFrame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
			}
			return;
		}
		if (a_state.profilerTimestamps && ++a_state.profilerIdleFrames > kIdleFrames) {
			a_state.profilerTimestamps = false;
			SetTimestampMode(a_state, a_state.startupTimestampMode);
			logger::info("[ORG] the profiler and the diagnostic capture are idle: the kept recordings' timestamps go back to the startup mode");
		}
	}
}

void RenderGraphRuntime::NoteFrameBegin(std::uint64_t a_frame)
{
	if (!impl)
		return;
	auto& state = *impl;
	// The deleter takes the frame's posts in one pass.
	if (state.orgRuntime)
		state.orgRuntime->WakeDeleter();
	RenderGraph::PipelineCache::Tick(state.device);
	FollowProfilerTimestamps(state);
	const auto completed = RenderGraph::FrameClock::GpuCompleted();
	if (!completed)
		return;
	const auto ahead = a_frame > completed ? a_frame - completed : 0;
	++state.aheadCounts[(std::min<std::uint64_t>)(ahead, state.aheadCounts.size() - 1)];
	state.aheadPeak = (std::max)(state.aheadPeak, ahead);
	state.aheadPeakSession = (std::max)(state.aheadPeakSession, ahead);
	if (++state.aheadFrames < 600)
		return;
	std::string counts;
	for (std::size_t i = 0; i < state.aheadCounts.size(); ++i)
		if (state.aheadCounts[i])
			counts += fmt::format("{}{}{}: {}", counts.empty() ? "" : ", ", i, i + 1 == state.aheadCounts.size() ? "+" : "", state.aheadCounts[i]);
	logger::info("[ORG] pacing: Begin ahead of the GPU's last completed epoch, last {} frames: peak {} frames (session {}), by distance {}; published copies "
				 "per frame slot {}",
		state.aheadFrames, state.aheadPeak, state.aheadPeakSession, counts, kGameFramesInFlight);
	state.aheadCounts.fill(0);
	state.aheadPeak = 0;
	state.aheadFrames = 0;
}

namespace
{
	/**
	* @brief The relocation mover (org::relocation::Mover). Its worker prepares moves out of the sparsest blocks, and each frame's
	* relocation commit queues the copies of up to 32 MB and 64 of them, which a later commit switches. Render owner.
	* - The shared blocks and those of the textures loaded from files (org::MemoryGroup::StaticTextures), native mode: textures that are
	*   only read, while video memory use is over the shared target (Vram/Target.h). A shared block with a buffer or a written texture in it never empties, so there is little to gain from
	*   moving textures while there is room. CS_ORG_DEFRAG=1 compacts them always, 0 never.
	* - Any graph mode: the spill pool, whose texture streaming windows move by re-version. It is the pool's only compaction.
	*/
	void StartMover(bool a_native)
	{
		static const bool always = Switches::On("CS_ORG_DEFRAG"), never = Switches::Off("CS_ORG_DEFRAG");
		auto& mover = org::relocation::Mover::Get();
		const bool shared = a_native && !never && (always || Vram::Target().Over());
		if (mover.Running()) {
			mover.SetSharedOn(shared);
			return;
		}
		org::relocation::MoverSettings settings{};
		settings.shared.on = shared;
		settings.spill.on = true;
		// Textures only: after a buffer move DCLF's scene set does not take the new device addresses before its frames draw
		// (native Vulkan stops on an uncovered epoch, "addresses current false"), so buffers stay where they are.
		settings.shared.moveBuffers = settings.spill.moveBuffers = false;
		mover.Start(settings);
	}

	/** @brief The host's seal. With the stall probe on, what it and its relocation commit cost goes to the render's record. Render owner. */
	void SealHost(org::GraphHost& a_host)
	{
		if (!StallProbe::On()) {
			a_host.SealSubmitted();
			return;
		}
		static const bool named = [&] {
			if (a_host.SubmissionThreadOn())
				a_host.EnqueueOnSubmitThread([] { StallProbe::OnSubmitThread(); });
			return true;
		}();
		(void)named;
		const auto start = std::chrono::steady_clock::now();
		a_host.SealSubmitted();
		StallProbe::RelocationCommit commit;
		commit.sealUs = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - start).count();
		const auto timings = org::relocation::Service::Get().TakeCommitTimings();
		// One commit's figures, so each part's average is its time.
		const auto us = [](const auto& a_part) { return static_cast<float>(a_part.average * 1000.0); };
		commit.commitUs = us(timings.total);
		commit.pollUs = us(timings.poll);
		commit.waitUs = us(timings.wait);
		commit.queueUs = us(timings.queue);
		commit.switchUs = us(timings.change);
		commit.submitUs = us(timings.submit);
		commit.queued = static_cast<std::uint32_t>(timings.queued);
		commit.switched = static_cast<std::uint32_t>(timings.switched);
		commit.waits = static_cast<std::uint32_t>(timings.waits);
		StallProbe::OnRelocations(commit);
	}
}

void RenderGraphRuntime::SealPresented()
{
	// Before the seal.
	FrameAnchors::BeforeGpuWork("the frame's end");
	// What a site latches from here on goes to the next present.
	RenderGraph::FrameClock::clock.SealPresent();
	if (impl && impl->host) {
		SealHost(*impl->host);
		// The holders of moved buffers' device addresses follow the commit before anything is made for the next frame.
		RenderGraph::Relocation::FollowBufferMoves();
	}
	// After the seal's relocation commit: native records follow what moved, and the mover runs.
	if (impl && impl->host && FrameAnchors::IsRenderOwner()) {
		if (impl->native)
			RenderGraph::Engine::Native::FollowRelocations();
		FrameAnchors::DropSupersededRecordings();
		static const std::uint64_t stressFrames = Switches::Number("ORG_RELOCATION_STRESS_FRAMES");
		static std::uint64_t sealed = 0;
		if (stressFrames && ++sealed == stressFrames) {
			logger::info("[ORG] relocation: the stress switch stops after {} frames", stressFrames);
			org::relocation::Service::Get().SetStress(0);
		}
		StartMover(impl->native);
		// Short of memory, the frame placement closes its gaps without waiting for quiet.
		impl->host->SetFramePlacementMemoryShort(Vram::Target().Over());
	}
	// Empty allocator blocks go back to the driver over the video memory target.
	if (impl && impl->host && FrameAnchors::IsRenderOwner())
		Vram::BlockTrim::AtFrameEnd();
	// Every stage committed and the present sent the frame's work on, so this release is outside every stage window.
	if (impl) {
		auto released = std::make_shared<std::vector<std::shared_ptr<const void>>>();
		{
			const std::lock_guard lock(impl->frameEndLock);
			released->swap(impl->frameEndReleases);
		}
		if (!released->empty())
			ReleaseAfterD3D11(std::move(released));
	}
	// Native mode: logs the host's runs in flight every 600 presents, so a run that never retires shows early.
	if (impl && impl->native && impl->host) {
		static std::uint64_t s_presents = 0;
		// Once: what DCLF's frame values need (FrameValues::Available), the frame-wait timeline and a streaming queue of the uploader's own.
		if (s_presents == 0) {
			const auto uploads = impl->host->RetainUploads();
			const bool dedicated = uploads && uploads->HasDedicatedStreamingQueue();
			logger::info("[ORG native] frame values: frame-wait timeline {}, the uploader's own streaming queue {}", impl->frameWaitTimeline != nullptr, dedicated);
			// DCLF's payload, view batches and frame values are built on the uploader's own queue. Without one DCLF never draws, and
			// in native mode nothing else draws the world.
			if (!dedicated || !impl->frameWaitTimeline) {
				logger::error("[ORG native] the uploader has no queue of its own or there is no frame-wait timeline: Drawcall Limit Fix cannot draw, "
							  "so the world stays empty. The device's queue families are in the CreateVulkanDevice lines above");
				RenderGraph::Frame::Driver::RaiseViolationWarning("no upload queue for Drawcall Limit Fix");
			}
		}
		if (++s_presents % 600 == 0) {
			logger::info("[ORG native] host state after {} presents: {}", s_presents, impl->host->DescribeAsyncState());
			const auto logs = org::capture::Statistics();
			logger::info("[ORG native] recording logs: {} kept, {} KB; made {} of {} KB in all, {} over the limit", logs.logs, logs.bytes / 1024, logs.made,
				logs.madeWords * 4 / 1024, logs.cut);
		}
	}
	// The build point for frames DCLF does not run. Render owner only, since a loading screen's thread presents too.
	// DCLF's finished builds are staged here like at any poll. They attach with a snapshot at a Begin.
	if (impl && impl->builds && IsActive() && FrameAnchors::IsRenderOwner()) {
		if (buildPoints == buildPointsAtSeal)
			++buildPoints;
		(void)GuardedBuild([&] { return impl->builds->Poll("frame end"); });
		buildPointsAtSeal = buildPoints;
		impl->builds->NoteFrameEnd();
	}
}

void RenderGraphRuntime::DrainSubmissions(const char* a_why, bool a_anyThread)
{
	if (!impl || !impl->host || !impl->host->SubmissionThreadOn())
		return;
	if (!a_anyThread && !FrameAnchors::IsRenderOwner())
		return;
	impl->host->DrainSubmissions(a_why);
}

bool RenderGraphRuntime::QueuesPresent() const
{
	return QueuesSubmissions();
}

bool RenderGraphRuntime::QueuesSubmissions() const
{
	return impl && impl->host && impl->host->SubmissionThreadOn() && FrameAnchors::IsRenderOwner();
}

void RenderGraphRuntime::QueueOnSubmitThread(std::function<void()> a_closure)
{
	if (!impl || !impl->host) {
		a_closure();
		return;
	}
	impl->host->EnqueueOnSubmitThread(std::move(a_closure));
}

void RenderGraphRuntime::WaitBeforePresent(std::function<void()> a_wait)
{
	if (!impl || !impl->host) {
		a_wait();
		return;
	}
	impl->presentWaits.push_back(std::move(a_wait));
}

std::vector<std::function<void()>> RenderGraphRuntime::TakePresentWaits()
{
	return impl ? std::exchange(impl->presentWaits, {}) : std::vector<std::function<void()>>{};
}

void RenderGraphRuntime::MoveOwnerThread()
{
	// ExecuteEpoch takes the calling thread as DXVK's stream thread at each epoch. The host's owner-thread checks and the upload
	// service follow the new owner.
	if (impl && impl->host) {
		impl->host->SetOwnerThread();
		if (auto* uploads = impl->host->Uploads())
			uploads->SetOwnerThread();
	}
}

void RenderGraphRuntime::WaitFramePace()
{
	if (!impl || !std::exchange(impl->framePaceSignalled, false) || !IsActive())
		return;
	auto& state = *impl;
	// Its signal was enqueued before the present, which flushed it to the queue.
	const uint64_t lag = state.frameLatency - 1;
	if (state.framePaceValue <= lag)
		return;
	const uint64_t target = state.framePaceValue - lag;
	ZoneScopedN("CS.ORG.FramePace");
	const auto start = std::chrono::steady_clock::now();
	VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
	wait.semaphoreCount = 1;
	wait.pSemaphores = &state.framePace;
	wait.pValues = &target;
	// The signal is on the queue, so the wait ends when the GPU gets there. A device that stops is a device loss here, and a
	// GPU that never gets there stops the presents, which the hang watchdog reports.
	VkResult waited = state.waitSemaphores(state.vkDevice, &wait, 0);
	if (waited == VK_SUCCESS)
		return;
	if (waited == VK_TIMEOUT)
		waited = state.waitSemaphores(state.vkDevice, &wait, UINT64_MAX);
	if (waited != VK_SUCCESS)
		FaultIsFatal(fmt::format("the frame pace wait failed (VkResult {})", static_cast<int>(waited)));
	++state.framePaceWaits;
	state.framePaceWaited += static_cast<uint64_t>(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
	if (state.framePaceWaits % 3000 == 0)
		logger::info("[ORG] frame pacing: {} waits so far, {:.2f} ms average", state.framePaceWaits,
			static_cast<double>(state.framePaceWaited) / 1000.0 / static_cast<double>(state.framePaceWaits));
}

namespace
{
	/** @brief An event query ended at this point of D3D11's stream; null, logged once, when D3D11 cannot make one. */
	winrt::com_ptr<ID3D11Query> IssueReleaseQuery()
	{
		D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
		winrt::com_ptr<ID3D11Query> query;
		if (FAILED(globals::d3d::device->CreateQuery(&desc, query.put()))) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[ORG] a release query could not be made; the release waits for a later frame's");
			return nullptr;
		}
		globals::d3d::context->End(query.get());
		return query;
	}
}

void RenderGraphRuntime::ReleaseAtFrameEnd(std::shared_ptr<const void> a_owner)
{
	if (!a_owner || !impl)
		return;
	const std::lock_guard lock(impl->frameEndLock);
	impl->frameEndReleases.push_back(std::move(a_owner));
}

void RenderGraphRuntime::ReleaseAfterD3D11(std::shared_ptr<const void> a_owner)
{
	if (!a_owner)
		return;
	if (!impl)
		return;  // shut down: DXVK's device is gone or going, and nothing of the graph's runs any more
	// D3D11's completion below covers the graphics queue (guest: DXVK's stream) only. The arena holds a second reference until every
	// queue ORG knows reached what was submitted until now, so a reader on another queue (async compute, a graph copy) never outlives
	// the memory. The owner goes once both let go.
	if (auto* runtime = org::Runtime::Current(); runtime && runtime->Arena())
		runtime->Arena()->ReleaseAfterGpu(a_owner);
	if (impl->native) {
		impl->nativeReleases.push_back({ impl->host ? impl->host->SubmissionsMade() : 0, RenderGraph::Engine::Native::GraphicsProgress(), std::move(a_owner) });
		ServiceD3D11Releases();
		return;
	}
	// Parked without a query when D3D11 cannot make one now. A later frame issues it, which is still after the release in the stream.
	impl->d3d11Releases.push_back({ IssueReleaseQuery(), std::move(a_owner) });
	ServiceD3D11Releases();
}

void RenderGraphRuntime::ServiceD3D11Releases()
{
	if (!impl)
		return;
	if (impl->native) {
		const std::uint64_t retired = impl->retiredSubmissions.load(std::memory_order_acquire);
		const std::size_t before = impl->nativeReleases.size();
		std::vector<std::shared_ptr<const void>> done;
		while (!impl->nativeReleases.empty() && impl->nativeReleases.front().submissions <= retired) {
			auto& queue = impl->nativeReleases.front().queue;
			if (queue.timeline && queue.submitted && queue.timeline.GetCompletedValue() < queue.submitted)
				break;
			done.push_back(std::move(impl->nativeReleases.front().owner));
			impl->nativeReleases.pop_front();
		}
		// The owners' driver frees run on the runtime's deleter thread: they can block on the device's memory locks, which
		// streaming holds while it creates resources.
		if (!done.empty()) {
			if (auto* runtime = org::Runtime::Current())
				runtime->DestroyDetached(std::make_shared<std::vector<std::shared_ptr<const void>>>(std::move(done)), "native releases");
		}
		if (impl->nativeReleases.empty() || impl->nativeReleases.size() != before)
			impl->nativeHeadWaits = 0;
		else if (++impl->nativeHeadWaits % 2000 == 0) {
			auto& head = impl->nativeReleases.front();
			logger::warn("[ORG] native releases: the head has waited {} services; {} queued; it needs submission {} (retired {}) and queue value {} (completed {})",
				impl->nativeHeadWaits, impl->nativeReleases.size(), head.submissions, retired, head.queue.submitted,
				head.queue.timeline ? head.queue.timeline.GetCompletedValue() : 0);
		}
		return;
	}
	auto& releases = impl->d3d11Releases;
	// Owners parked without a query get one now, in order: each covers its release and everything issued since.
	for (auto& release : releases) {
		if (release.query)
			continue;
		release.query = IssueReleaseQuery();
		if (!release.query)
			break;
	}
	// In stream order: once one is pending (or still parked), every later one is too.
	while (!releases.empty() && releases.front().query &&
		   globals::d3d::context->GetData(releases.front().query.get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
		releases.pop_front();
}
