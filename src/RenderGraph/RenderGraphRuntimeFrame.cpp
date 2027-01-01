// RenderGraphRuntime's frame boundaries: pacing, the seal after a present, and owners released once the GPU is done with them.

#include "RenderGraph/DeviceFeatures.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraphRuntimeInternal.h"
#include "Vram/BlockTrim.h"
#include "Vram/Target.h"

#include <Render/FrameArena.h>
#include <Render/Runtime/IStatisticsService.h>

std::shared_ptr<rhi::TimelinePtr> RenderGraphRuntime::FrameWaitTimeline() const
{
	return IsActive() ? impl->frameWaitTimeline : nullptr;
}

std::shared_ptr<const void> RenderGraphRuntime::DeviceOwner() const
{
	return IsActive() ? impl->device : std::shared_ptr<const void>{};
}

void RenderGraphRuntime::Impl::CheckUploadQueue()
{
	if (uploadQueueChecked || !host)
		return;
	const auto uploads = host->RetainUploads();
	if (!uploads)
		return;
	uploadQueueChecked = true;
	if (!uploads->HasDedicatedStreamingQueue())
		RenderGraph::DeviceCreationFailed(RenderGraphRuntime::Describe().name, "it has no queue of its own for uploads");
}

void RenderGraphRuntime::ServiceFrameEnd()
{
	ServicePipelineReload();
	// Epoch failures go to their owners at Frame::Driver::OnBegin.
}

void RenderGraphRuntime::OnRendererBegin()
{
	auto& runtime = Get();
	const bool owner = FrameAnchors::IsRenderOwner();
	if (owner && runtime.impl) {
		const auto ending = RenderGraph::FrameClock::BeginFrame();
		runtime.impl->NoteFrameEnded(ending);
		// The render thread has already waited where it paces its frame. A frame of another thread waits here.
		runtime.WaitFrameSlot(ending + 1);
	}
	RenderGraph::FrameClock::clock.Begin();
	if (owner)
		runtime.NoteFrameBegin();
}

void RenderGraphRuntime::Impl::NoteFrameEnded(std::uint64_t a_frame)
{
	const std::uint64_t submissions = host->SubmissionsMade();
	const auto point = host->SubmittedPoint();
	// Frames that another thread began have no entry yet.
	for (auto frame = endedFrame.load(std::memory_order_relaxed) + 1; frame <= a_frame; ++frame) {
		endedSubmissions[frame % endedSubmissions.size()].store(submissions, std::memory_order_relaxed);
		slotPoints[RenderGraph::FrameClock::SlotOf(frame)] = point;
	}
	endedFrame.store(a_frame, std::memory_order_release);
	// They may have retired already, and an idle host reports nothing more.
	AdvanceGpuCompleted();
}

void RenderGraphRuntime::Impl::AdvanceGpuCompleted()
{
	const std::uint64_t ended = endedFrame.load(std::memory_order_acquire);
	const std::uint64_t retired = RenderGraph::Frame::Retirement::Clock()->Completed();
	auto frame = RenderGraph::FrameClock::GpuCompleted();
	while (frame < ended && endedSubmissions[(frame + 1) % endedSubmissions.size()].load(std::memory_order_relaxed) <= retired)
		++frame;
	RenderGraph::FrameClock::clock.NoteGpuCompleted(frame);
}

void RenderGraphRuntime::WaitFrameSlot(std::uint64_t a_frame)
{
	constexpr std::uint64_t kSlots = RenderGraph::FrameClock::kSlots;
	const std::uint64_t last = a_frame > kSlots ? a_frame - kSlots : 0;
	if (RenderGraph::FrameClock::GpuCompleted() >= last || !impl)
		return;
	// A frame without an entry ended before the host was made. The frame clock follows at the next Begin.
	if (impl->endedFrame.load(std::memory_order_relaxed) < last)
		return;
	const auto& point = impl->slotPoints[RenderGraph::FrameClock::SlotOf(last)];
	if (!point.Reached()) {
		ZoneScopedN("CS.Native.FrameSlotWait");
		const auto began = std::chrono::steady_clock::now();
		if (!point.Wait())
			RenderGraph::Fatal("frame pacing", fmt::format("the GPU did not finish frame {}, whose slot frame {} takes", last, a_frame));
		impl->slotWaits.fetch_add(1, std::memory_order_relaxed);
		impl->slotWaitNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count(), std::memory_order_relaxed);
	}
	// The host reports the completion on its own thread, which can come later.
	RenderGraph::FrameClock::clock.NoteGpuCompleted(last);
}

RenderGraphRuntime::SlotWaits RenderGraphRuntime::TakeSlotWaits()
{
	if (!impl)
		return {};
	return { impl->slotWaits.exchange(0, std::memory_order_relaxed), impl->slotWaitNs.exchange(0, std::memory_order_relaxed) };
}

namespace
{
	/** @brief ORG's shared pass-timing pools hold about 800k queries, so they are kept only while a timestamp mode is on. */
	template <class State>
	void SetTimestampMode(State& a_state, org::RecordingTimestampMode a_mode)
	{
		if (a_state.graphRuntime)
			if (const auto& statistics = a_state.graphRuntime->Statistics())
				statistics->SetSharedTimestamps(a_mode != org::RecordingTimestampMode::Off);
		a_state.host->SetRecordingTimestampMode(a_mode, org::RecordingTimestampSwitch::RecordAgain);
	}

	/**
	 * @brief Has the kept recordings time their passes while the profiler or a diagnostic capture reads them, and goes back to
	 * the startup mode once both have been idle a while. A switch only records again. CS_ORG_RECORDING_TIMESTAMPS keeps the profiler from switching.
	 */
	template <class State>
	void FollowProfilerTimestamps(State& a_state)
	{
		if (!a_state.host)
			return;
		const bool capture = GpuTimingSource::Capturing();
		const bool profiler = !a_state.timestampModeForced && globals::profiler && globals::profiler->IsActive();
		const bool wanted = capture || profiler;
		if (!wanted && !a_state.profilerTimestamps)
			return;
		constexpr std::uint32_t kIdleFrames = 300;
		if (wanted) {
			a_state.profilerIdleFrames = 0;
			if (!a_state.profilerTimestamps) {
				a_state.profilerTimestamps = true;
				SetTimestampMode(a_state, org::RecordingTimestampMode::Passes);
				logger::info("[ORG] {}: the kept recordings record a timestamp per pass",
					capture ? "a diagnostic capture times epochs" : "the profiler is in use");
			}
			return;
		}
		if (++a_state.profilerIdleFrames > kIdleFrames) {
			a_state.profilerTimestamps = false;
			SetTimestampMode(a_state, a_state.startupTimestampMode);
			logger::info("[ORG] the profiler and the diagnostic capture are idle: the kept recordings' timestamps go back to the startup mode");
		}
	}
}

void RenderGraphRuntime::NoteFrameBegin()
{
	if (!impl)
		return;
	auto& state = *impl;
	state.graphRuntime->WakeDeleter();
	RenderGraph::PipelineCache::Tick(state.device);
	FollowProfilerTimestamps(state);
}

namespace
{
	/**
	 * @brief Starts ORG's relocation mover, or updates what it moves. Render owner.
	 * - Shared and static texture blocks: only while video memory is over its target. CS_ORG_DEFRAG=1 compacts them always, 0 never.
	 * - The spill pool, which nothing else compacts: always.
	 */
	void StartMover()
	{
		static const bool always = Switches::On("CS_ORG_DEFRAG"), never = Switches::Off("CS_ORG_DEFRAG");
		auto& mover = org::relocation::Mover::Get();
		const bool shared = !never && (always || Vram::Target().Over());
		if (mover.Running()) {
			mover.SetSharedOn(shared);
			return;
		}
		org::relocation::MoverSettings settings{};
		settings.shared.on = shared;
		settings.spill.on = true;
		// Textures only: DCLF's scene set would take a moved buffer's new address after its frames already draw.
		settings.shared.moveBuffers = settings.spill.moveBuffers = false;
		mover.Start(settings);
	}
}

void RenderGraphRuntime::SealPresented()
{
	FrameAnchors::BeforeGpuWork("the frame's end");
	RenderGraph::FrameClock::clock.SealPresent();  // what a site latches from here on goes to the next present
	if (!impl)
		return;
	impl->host->SealSubmitted();
	// Holders of moved buffers' addresses follow before anything is made for the next frame.
	RenderGraph::Relocation::FollowBufferMoves();
	// A loading screen's thread presents too.
	const bool owner = FrameAnchors::IsRenderOwner();
	if (owner) {
		RenderGraph::Engine::Native::FollowRelocations();
		FrameAnchors::DropSupersededRecordings();
		StartMover();
		// Short of memory, the frame placement closes its gaps without waiting for quiet.
		impl->host->SetFramePlacementMemoryShort(Vram::Target().Over());
		Vram::BlockTrim::AtFrameEnd();
		// Outside every stage's window.
		auto released = std::make_shared<std::vector<std::shared_ptr<const void>>>();
		{
			const std::lock_guard lock(impl->frameEndLock);
			released->swap(impl->frameEndReleases);
		}
		if (!released->empty())
			ReleaseAfterGpu(std::move(released));
	}
	impl->CheckUploadQueue();
	// Builds are polled here for frames DCLF does not run.
	if (owner) {
		(void)GuardedBuild([&] { return impl->builds->Poll("frame end"); });
		impl->builds->NoteFrameEnd();
	}
}

void RenderGraphRuntime::DrainSubmissions(const char* a_why, bool a_anyThread)
{
	if (impl && (a_anyThread || FrameAnchors::IsRenderOwner()))
		impl->host->DrainSubmissions(a_why);
}

bool RenderGraphRuntime::QueuesSubmissions() const
{
	return impl && FrameAnchors::IsRenderOwner();
}

void RenderGraphRuntime::QueueOnSubmitThread(std::function<void()> a_closure)
{
	if (!impl) {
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
	if (impl) {
		impl->host->SetOwnerThread();
		if (auto* uploads = impl->host->Uploads())
			uploads->SetOwnerThread();
	}
}

void RenderGraphRuntime::ReleaseAtFrameEnd(std::shared_ptr<const void> a_owner)
{
	if (!a_owner || !impl)
		return;
	const std::lock_guard lock(impl->frameEndLock);
	impl->frameEndReleases.push_back(std::move(a_owner));
}

void RenderGraphRuntime::ReleaseAfterGpu(std::shared_ptr<const void> a_owner)
{
	// The arena counts work still queued on the submission thread, and drops the owner on the runtime's deleter thread.
	if (auto* runtime = org::Runtime::Current(); a_owner && runtime)
		runtime->Arena()->ReleaseAfterGpu(std::move(a_owner));
}
