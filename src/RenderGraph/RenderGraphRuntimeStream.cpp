// RenderGraphRuntime's guest stream work: each epoch's place in DXVK's command stream (its entry, segments and exit,
// recorded on DXVK's CS thread), external epochs left open, and recordings into DXVK's own command buffer (EmitCommands).
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"

namespace
{
	/** @brief A client's recording in DXVK's stream: its callback, and the wrapper its commands record through. */
	struct AdoptedCommands
	{
		void (*record)(void*, rhi::CommandList&) = nullptr;
		void* user = nullptr;
		rhi::Device device;
		// Kept until D3D11 work issued after the call completes, since the wrapper owns GPU scratch its recording may allocate.
		std::shared_ptr<rhi::CommandListPtr> wrapper;
	};

	/** @brief DXVK's CS thread, once: DXVK's command buffer adopted as a BasicRHI list for the client's callback. */
	void RecordAdoptedCommands(void* a_user, VkCommandBuffer a_commandBuffer)
	{
		const std::unique_ptr<AdoptedCommands> commands(static_cast<AdoptedCommands*>(a_user));
		*commands->wrapper = rhi::vulkan::AdoptCommandBuffer(commands->device, a_commandBuffer, rhi::QueueKind::Graphics);
		if (!*commands->wrapper) {
			FaultIsFatal("DXVK's command buffer could not be adopted for a client's commands");
			return;
		}
		auto list = commands->wrapper->Get();
		commands->record(commands->user, list);
	}
}

void RenderGraphRuntime::Impl::NoCommands(void*, VkCommandBuffer) {}

void RenderGraphRuntime::Impl::StreamSegmentCallback(void* a_user, VkCommandBuffer a_commandBuffer)
{
	std::unique_ptr<StreamSegment> segment(static_cast<StreamSegment*>(a_user));
	ZoneScopedN("CS.ORG.StreamSegment");
	// DXVK records the segments in order, so another index here means an earlier one did not run.
	if (segment->execution->ExecutedSegments() != segment->index) {
		FaultIsFatal(fmt::format("an in-stream epoch's segment {} ran after {} executed segments", segment->index, segment->execution->ExecutedSegments()));
		return;
	}
	auto adopted = rhi::vulkan::AdoptCommandBuffer(segment->device, a_commandBuffer, rhi::QueueKind::Graphics);
	if (!adopted) {
		FaultIsFatal("DXVK's command buffer could not be adopted for an in-stream epoch's segment");
		return;
	}
	try {
		segment->execution->Execute(segment->index, adopted.Get());
	} catch (const std::exception& e) {
		FaultIsFatal(fmt::format("an in-stream epoch's segment failed ({})", e.what()));
	}
}

std::shared_ptr<RenderGraphRuntime::Impl::EpochStream> RenderGraphRuntime::Impl::OpenEpochStream()
{
	auto outer = std::move(epochStream);
	epochStream = std::make_shared<EpochStream>();
	epochStream->entry = ++streamPointValue;
	host->SetSubmissionContext(epochStream);
	return outer;
}

std::shared_ptr<RenderGraphRuntime::Impl::EpochStream> RenderGraphRuntime::Impl::CloseEpochStream(std::shared_ptr<EpochStream> a_outer)
{
	auto stream = std::exchange(epochStream, std::move(a_outer));
	host->SetSubmissionContext(epochStream);
	return stream;
}

void RenderGraphRuntime::Impl::RecordDeferredEpoch(void* a_user, const DxvkOrgInteropStreamRecorder* a_recorder)
{
	std::unique_ptr<DeferredEpoch> epoch(static_cast<DeferredEpoch*>(a_user));
	ZoneScopedN("CS.ORG.DeferredEpoch");
	auto& self = *epoch->impl;
	const auto* execution = epoch->execution.get();
	bool finished = true;
	if (execution) {
		ZoneScopedN("CS.ORG.DeferredEpoch.WaitFinished");
		finished = execution->WaitFinished();
	}
	if (!finished)
		FaultIsFatal(fmt::format("{}: the submission thread failed this epoch's tickets", epoch->label));
	const bool execute = epoch->execute && finished;
	// DXVK's CS thread is one thread: the scratch is reused across epochs.
	thread_local std::vector<VkSemaphoreSubmitInfo> waits, signals;
	const auto point = [](VkSemaphore a_semaphore, std::uint64_t a_value) {
		return VkSemaphoreSubmitInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, a_semaphore, a_value, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
	};
	const auto record = [&](PFN_dxvkOrgInteropCommandBufferCallback a_callback, void* a_callbackUser, bool a_commands, bool a_split, const char* a_kind) {
		DxvkOrgInteropExternalCommands commands{};
		commands.version = DXVK_ORG_EXTERNAL_COMMANDS_VERSION;
		commands.flags = a_commands ? (DXVK_ORG_EXTERNAL_COMMANDS_BINDS_STATE | DXVK_ORG_EXTERNAL_COMMANDS_FULL_BARRIER) : 0u;
		commands.callback = a_callback;
		commands.user = a_callbackUser;
		commands.waitCount = static_cast<std::uint32_t>(waits.size());
		commands.waits = waits.data();
		commands.signalCount = static_cast<std::uint32_t>(signals.size());
		commands.signals = signals.data();
		commands.label = epoch->label;
		const bool recorded = SUCCEEDED(a_recorder->record(a_recorder->context, &commands, a_split ? VK_TRUE : VK_FALSE));
		std::scoped_lock lock(self.streamOrderMutex);
		if (a_split)
			self.RecordStreamEventLocked<StreamPoint, StreamPoint>("segment split", epoch->label, 0, {}, {});
		self.RecordStreamEventLocked<VkSemaphoreSubmitInfo, VkSemaphoreSubmitInfo>(recorded ? a_kind : "rejected by DXVK", epoch->label, 0, waits, signals);
		return recorded;
	};
	bool split = false;
	if (const auto* stream = epoch->stream.get()) {
		waits.clear();
		signals.clear();
		// Values only grow. An epoch emitted after a later-started one (nested) is entered by that one's point already.
		// Without off-stream queues (no streamPoint) nothing waits for an entry.
		if (self.streamPoint && stream->entry > self.signalledEntry) {
			signals.push_back(point(self.streamPoint, stream->entry));
			self.signalledEntry = stream->entry;
			(void)record(&NoCommands, nullptr, false, false, "entry");
		}
		split = stream->computeEntered || stream->copyEntered;
	}
	const std::size_t segments = execution ? execution->segments.size() : 0;
	// A caller's own recording runs once even without segments (it draws, and drains its queues).
	const std::size_t parts = epoch->recorded ? (std::max<std::size_t>)(segments, 1) : segments;
	for (std::size_t index = 0; index < parts; ++index) {
		waits.clear();
		signals.clear();
		if (index == 0 && epoch->recorded && epoch->recorder.firstWait.semaphore)
			waits.push_back(point(epoch->recorder.firstWait.semaphore, epoch->recorder.firstWait.value));
		bool resolved = true;
		if (index < segments) {
			const auto& segment = execution->segments[index];
			split = split || (segment.split && index);
			for (const auto& wait : segment.waits)
				if (const auto converted = NativeTimelinePoint(wait); converted.semaphore)
					waits.push_back(point(converted.semaphore, converted.value));
			for (const auto& signal : segment.signals) {
				const auto converted = NativeTimelinePoint(signal);
				resolved = resolved && converted.semaphore;
				if (converted.semaphore)
					signals.push_back(point(converted.semaphore, converted.value));
			}
		}
		if (!resolved)
			FaultIsFatal(fmt::format("{}: a segment's signal is not on one of the host's timelines", epoch->label));
		if (!execute || !resolved) {
			(void)record(&NoCommands, nullptr, false, split, "segment signalled unexecuted");
		} else if (epoch->recorded) {
			auto wrapper = std::make_shared<rhi::CommandListPtr>();
			auto* commands = new AdoptedCommands{ epoch->recorder.record, epoch->recorder.user, epoch->device, wrapper };
			if (record(&RecordAdoptedCommands, commands, true, split, "commands")) {
				// Released at a frame's end behind that frame's work, which covers these commands.
				const std::lock_guard lock(self.frameEndLock);
				self.frameEndReleases.push_back(std::move(wrapper));
			} else {
				delete commands;
			}
		} else {
			auto* user = new StreamSegment{ epoch->execution, index, epoch->device };
			if (!record(&StreamSegmentCallback, user, true, split, "commands"))
				delete user;
		}
		split = false;
	}
	if (const auto* stream = epoch->stream.get(); stream && !stream->tail.empty()) {
		waits.assign(stream->tail.begin(), stream->tail.end());
		signals.clear();
		for (auto& wait : waits)
			wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		(void)record(&NoCommands, nullptr, false, split || (execution && execution->exitSplit), "exit wait");
	}
}

bool RenderGraphRuntime::Impl::EmitEpoch(std::shared_ptr<org::ExternalEpochExecution> a_execution, std::shared_ptr<EpochStream> a_stream, bool a_execute,
	const char* a_label, const RenderGraphRuntime::SegmentRecorder* a_recorder)
{
	if (native || (!a_execution && !a_stream && !a_recorder))
		return true;
	ZoneScopedN("CS.ORG.EmitEpoch");
	// Stages whose commit point this is commit first.
	FrameAnchors::BeforeGpuWork("external commands");
	const std::uint64_t entry = a_stream ? a_stream->entry : 0;
	auto epoch = std::make_unique<DeferredEpoch>(DeferredEpoch{ this, std::move(a_execution), std::move(a_stream), a_label, a_execute,
		a_recorder != nullptr, a_recorder ? *a_recorder : RenderGraphRuntime::SegmentRecorder{}, host->Device() });
	if (FAILED(emitDeferredExternalCommands(globals::d3d::device, &RecordDeferredEpoch, epoch.get())))
		return false;
	(void)epoch.release();  // the callback's
	if (entry)
		emittedEntry = entry;
	return true;
}

bool RenderGraphRuntime::Impl::CloseExternal(bool a_execute, const RenderGraphRuntime::SegmentRecorder* a_recorder)
{
	externalOpen = false;
	RecordStreamEvent(a_execute ? "external epoch emitted" : "external epoch closed, not emitted", externalLabel);
	auto stream = CloseEpochStream(std::move(externalOuter));
	return EmitEpoch(std::move(externalExecution), std::move(stream), a_execute, externalLabel, a_recorder);
}

void RenderGraphRuntime::Impl::CloseLeftOpenExternal()
{
	if (!externalOpen)
		return;
	// Every ExecuteExternalEpoch is followed by its EmitExternalEpoch before the next epoch.
	FaultIsFatal(fmt::format("{}: an external epoch was not emitted before the next epoch", externalLabel));
	RecordStreamEvent("external left open", externalLabel);
	if (!CloseExternal(false, nullptr))
		logger::error("[ORG] {}: DXVK rejected the epoch's commands", externalLabel);
}

std::uint64_t RenderGraphRuntime::FlushPendingStreamWork()
{
	if (!IsActive())
		return 0;
	// A stage whose commit point this is commits before the wait.
	FrameAnchors::BeforeGpuWork("a wait for the GPU");
	// So do the epochs still on the submission thread.
	DrainSubmissions("a wait for the GPU");
	const uint64_t enqueued = impl->streamEnqueued.load(std::memory_order_acquire);
	const uint64_t submitted = impl->streamSubmitted.load(std::memory_order_acquire);
	// The epochs emitted since the last flush are in DXVK's current command list, their entries and signals with them.
	const bool epochs = std::exchange(impl->flushedEntry, impl->emittedEntry) != impl->emittedEntry;
	if (enqueued <= submitted && !epochs)
		return 0;
	if (auto* context = globals::d3d::context)
		context->Flush();
	impl->NoteStreamClosed("flush before a wait", "");
	static std::atomic<uint32_t> logged = 0;
	if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
		logger::info("[ORG] flushed DXVK's stream before a render-thread wait: {} graph submissions were still in it (enqueued {}, submitted {}), epochs "
					 "emitted since the last flush: {}",
			enqueued - submitted, enqueued, submitted, epochs);
	return enqueued - submitted + (epochs ? 1 : 0);
}

bool RenderGraphRuntime::OffStreamQueuesIdle() const
{
	return !impl || (!impl->epochStream && !impl->externalOpen);
}

bool RenderGraphRuntime::EmitExternalCommands(void (*a_record)(void* a_user, VkCommandBuffer a_commandBuffer), void* a_user,
	std::span<const ExternalCommandsWait> a_waits, std::span<const ExternalCommandsWait> a_signals, bool a_bindsState, const char* a_label,
	bool a_fullBarrier)
{
	if (!impl || !a_record)
		return false;
	// Native mode takes no Vulkan command buffers. EmitCommands records BasicRHI commands, and epoch work records inline at execution.
	if (impl->native)
		RenderGraph::Fatal("the render graph in native mode",
			fmt::format("EmitExternalCommands ('{}') takes Vulkan command buffers, which native mode has none of; use EmitCommands", a_label ? a_label : ""));
	// Stages whose commit point this is commit first.
	FrameAnchors::BeforeGpuWork("external commands");
	// DXVK copies the semaphores at the call: one scratch per calling thread (the render thread), reused.
	thread_local std::vector<VkSemaphoreSubmitInfo> semaphores;
	semaphores.clear();
	for (const auto points : { a_waits, a_signals }) {
		for (const auto& point : points) {
			VkSemaphoreSubmitInfo info{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
			info.semaphore = point.semaphore;
			info.value = point.value;
			info.stageMask = point.stages;
			semaphores.push_back(info);
		}
	}
	DxvkOrgInteropExternalCommands commands{};
	commands.version = DXVK_ORG_EXTERNAL_COMMANDS_VERSION;
	commands.flags = (a_bindsState ? DXVK_ORG_EXTERNAL_COMMANDS_BINDS_STATE : 0u) | (a_fullBarrier ? DXVK_ORG_EXTERNAL_COMMANDS_FULL_BARRIER : 0u);
	commands.callback = a_record;
	commands.user = a_user;
	commands.waitCount = static_cast<std::uint32_t>(a_waits.size());
	commands.waits = semaphores.data();
	commands.signalCount = static_cast<std::uint32_t>(a_signals.size());
	commands.signals = semaphores.data() + a_waits.size();
	commands.label = a_label;
	// The guard may flush, and DXVK's worker sees that before these commands. The scratch above is unaffected.
	impl->GuardStreamWaits(a_waits, a_label);
	if (FAILED(impl->emitExternalCommands(globals::d3d::device, &commands)))
		return false;
	impl->NoteExternalCommands(a_label, a_waits, a_signals);
	return true;
}

RenderGraphRuntime::ExternalCommandsWait RenderGraphRuntime::NativeTimelinePoint(const rhi::TimelinePoint& a_point)
{
	const auto& runtime = Get();
	rhi::Timeline object(a_point.t);
	if (runtime.IsActive() && runtime.impl->nativeTimelines) {
		object.impl = runtime.impl->nativeTimelines.Get().impl;
		object.vt = runtime.impl->nativeTimelines.Get().vt;
	}
	rhi::VulkanTimelineInfo info{};
	if (!object || !rhi::QueryNativeTimeline(object, rhi::RHI_IID_VK_TIMELINE, &info, sizeof(info)))
		return {};
	return { static_cast<VkSemaphore_T*>(info.timeline), a_point.value, 0 };
}

bool RenderGraphRuntime::EmitCommands(void (*a_record)(void* a_user, rhi::CommandList& a_commands), void* a_user, const rhi::TimelinePoint* a_waits,
	std::uint32_t a_waitCount, const rhi::TimelinePoint* a_signals, std::uint32_t a_signalCount, bool a_bindsState, const char* a_label, bool a_fullBarrier)
{
	if (!impl || !impl->host)
		return false;
	if (impl->native) {
		// Stages whose commit point this is commit first.
		FrameAnchors::BeforeGpuWork("commands");
		// The commands follow the epochs still on the submission thread: queued after them, or after a drain (Native::EmitCommands).
		return RenderGraph::Engine::Native::EmitCommands(a_record, a_user, a_waits, a_waitCount, a_signals, a_signalCount, a_label);
	}
	// DXVK takes Vulkan semaphores: each point through the host's timelines.
	thread_local std::vector<ExternalCommandsWait> points;
	points.clear();
	for (const auto& point : std::span(a_waits, a_waitCount))
		points.push_back(NativeTimelinePoint(point));
	for (const auto& point : std::span(a_signals, a_signalCount))
		points.push_back(NativeTimelinePoint(point));
	if (std::ranges::any_of(points, [](const ExternalCommandsWait& a_point) { return a_point.semaphore == nullptr; })) {
		FaultIsFatal(fmt::format("EmitCommands ('{}'): a wait or signal is not on one of the host's timelines", a_label ? a_label : ""));
		return false;
	}
	const std::span<const ExternalCommandsWait> waits(points.data(), a_waitCount), signals(points.data() + a_waitCount, a_signalCount);
	if (!a_record)
		return EmitExternalCommands(&Impl::NoCommands, nullptr, waits, signals, false, a_label, a_fullBarrier);
	auto wrapper = std::make_shared<rhi::CommandListPtr>();
	// DXVK's CS thread frees it in the callback, which may run before the call returns; when the call fails, it never runs.
	auto* commands = new AdoptedCommands{ a_record, a_user, impl->host->Device(), wrapper };
	if (!EmitExternalCommands(&RecordAdoptedCommands, commands, waits, signals, a_bindsState, a_label, a_fullBarrier)) {
		delete commands;
		return false;
	}
	// Released at the frame's end behind the frame's work, which covers these commands.
	{
		const std::lock_guard lock(impl->frameEndLock);
		impl->frameEndReleases.push_back(std::move(wrapper));
	}
	return true;
}

bool RenderGraphRuntime::RecordsAtExecution(std::uint32_t a_epoch) const
{
	if (!impl || !impl->host)
		return false;
	return impl->host->InlineAtExecution() || std::ranges::contains(impl->inStreamEpochs, a_epoch);
}

std::vector<std::uint32_t> RenderGraphRuntime::InStreamEpochs() const
{
	return impl ? impl->inStreamEpochs : std::vector<std::uint32_t>{};
}
