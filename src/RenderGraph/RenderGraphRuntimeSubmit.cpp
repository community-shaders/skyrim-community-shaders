// RenderGraphRuntime's queue submissions: BasicRHI's submission hooks on DXVK's device, the compute and copy submitter
// threads, the epoch's batched stream submissions, and the stream-order bookkeeping that guards waits on off-stream work
// and describes it for stall reports.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"

VkResult RenderGraphRuntime::Impl::SubmitOwnQueue(VkQueue a_queue, const VkSubmitInfo2& a_submit)
{
	lockQueueSubmissions(globals::d3d::device, TRUE);
	const VkResult result = queueSubmit2(a_queue, 1, &a_submit, VK_NULL_HANDLE);
	lockQueueSubmissions(globals::d3d::device, FALSE);
	return result;
}

void RenderGraphRuntime::Impl::RaiseTo(std::vector<StreamPoint>& a_points, VkSemaphore a_semaphore, std::uint64_t a_value)
{
	const auto found = std::ranges::find(a_points, a_semaphore, &StreamPoint::semaphore);
	if (found == a_points.end())
		a_points.push_back({ a_semaphore, a_value });
	else
		found->value = (std::max)(found->value, a_value);
}

void RenderGraphRuntime::Impl::RecordStreamEvent(const char* a_kind, const char* a_label, std::uint64_t a_detail)
{
	std::scoped_lock lock(streamOrderMutex);
	RecordStreamEventLocked<StreamPoint, StreamPoint>(a_kind, a_label, a_detail, {}, {});
}

RenderGraphRuntime::Impl::StreamSignal& RenderGraphRuntime::Impl::StreamSignalLocked(VkSemaphore a_semaphore)
{
	const auto found = std::ranges::find(streamSignals, a_semaphore, &StreamSignal::semaphore);
	if (found != streamSignals.end())
		return *found;
	return streamSignals.emplace_back(StreamSignal{ a_semaphore, 0, 0 });
}

void RenderGraphRuntime::Impl::NoteStreamClosed(const char* a_kind, const char* a_label)
{
	std::scoped_lock lock(streamOrderMutex);
	for (auto& signal : streamSignals)
		signal.closed = (std::max)(signal.closed, signal.open);
	RecordStreamEventLocked<StreamPoint, StreamPoint>(a_kind, a_label, 0, {}, {});
}

void RenderGraphRuntime::Impl::NoteEnqueued(const char* a_kind, const char* a_label, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals)
{
	std::scoped_lock lock(streamOrderMutex);
	for (auto& signal : streamSignals)
		signal.closed = (std::max)(signal.closed, signal.open);
	for (const auto& signal : a_signals) {
		auto& state = StreamSignalLocked(signal.semaphore);
		state.closed = (std::max)(state.closed, signal.value);
	}
	RecordStreamEventLocked(a_kind, a_label, 0, a_waits, a_signals);
}

void RenderGraphRuntime::Impl::NoteExternalCommands(const char* a_label, std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits,
	std::span<const RenderGraphRuntime::ExternalCommandsWait> a_signals)
{
	std::scoped_lock lock(streamOrderMutex);
	for (const auto& signal : a_signals) {
		auto& state = StreamSignalLocked(signal.semaphore);
		state.open = (std::max)(state.open, signal.value);
	}
	RecordStreamEventLocked(a_signals.empty() ? "wait-only commands" : "commands", a_label, 0, a_waits, a_signals);
}

void RenderGraphRuntime::Impl::NoteOffStream(bool a_copy, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals)
{
	std::scoped_lock lock(streamOrderMutex);
	auto& running = queueDependencies[a_copy ? 1 : 0];
	for (const auto& wait : a_waits)
		RaiseTo(running, wait.semaphore, wait.value);
	OffStreamSubmission submission;
	submission.serial = ++offStreamSerial;
	submission.copy = a_copy;
	for (const auto& signal : a_signals) {
		submission.signals.push_back({ signal.semaphore, signal.value });
		if (std::ranges::find(offStreamSemaphores, signal.semaphore) == offStreamSemaphores.end())
			offStreamSemaphores.push_back(signal.semaphore);
	}
	submission.dependencies = running;
	if (offStreamSubmissions.size() == kOffStreamKept)
		offStreamSubmissions.pop_front();
	offStreamSubmissions.push_back(std::move(submission));
	RecordStreamEventLocked(a_copy ? "copy submission" : "compute submission", "", offStreamSerial, a_waits, a_signals);
}

void RenderGraphRuntime::Impl::GuardStreamWaits(std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits, const char* a_label)
{
	if (a_waits.empty())
		return;
	bool flush = false;
	std::uint64_t flushFor = 0;
	StreamPoint unordered{};
	std::uint64_t unorderedFor = 0;
	{
		std::scoped_lock lock(streamOrderMutex);
		if (offStreamSemaphores.empty())
			return;
		for (const auto& wait : a_waits) {
			if (std::ranges::find(offStreamSemaphores, wait.semaphore) == offStreamSemaphores.end())
				continue;
			// The wait ends with the first submission whose signal reaches its value.
			const OffStreamSubmission* awaited = nullptr;
			for (const auto& submission : offStreamSubmissions)
				if (std::ranges::any_of(submission.signals, [&](const StreamPoint& a_signal) { return a_signal.semaphore == wait.semaphore && a_signal.value >= wait.value; })) {
					awaited = &submission;
					break;
				}
			if (!awaited)
				continue;
			for (const auto& dependency : awaited->dependencies) {
				const auto signal = std::ranges::find(streamSignals, dependency.semaphore, &StreamSignal::semaphore);
				if (signal == streamSignals.end() || dependency.value <= signal->closed)
					continue;
				if (dependency.value <= signal->open) {
					flush = true;
					flushFor = awaited->serial;
				} else if (!unorderedFor) {
					unordered = dependency;
					unorderedFor = awaited->serial;
				}
			}
		}
	}
	if (flush) {
		globals::d3d::context->Flush();
		NoteStreamClosed("guard flush", a_label);
		std::uint32_t logged = 0;
		{
			std::scoped_lock lock(streamOrderMutex);
			++guardFlushes;
			if (guardLogged < 8)
				logged = ++guardLogged;
		}
		if (logged)
			logger::warn("[ORG] stream order: flushed DXVK's command list before {}'s wait. Off-stream submission #{} waits for a value that list "
						 "signals, so the list would have waited for itself. {}",
				a_label, flushFor, DescribeStreamOrder(32));
	}
	if (unorderedFor) {
		static const auto counterValue = deviceProcAddr ? reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(deviceProcAddr(adoptedDevice, "vkGetSemaphoreCounterValue")) : nullptr;
		std::uint64_t reached = 0;
		if (counterValue)
			(void)counterValue(vkDevice, unordered.semaphore, &reached);
		if (reached < unordered.value) {
			std::uint32_t logged = 0;
			{
				std::scoped_lock lock(streamOrderMutex);
				++guardUnordered;
				const StreamPoint point = unordered;
				RecordStreamEventLocked<StreamPoint, StreamPoint>("unordered wait", a_label, unorderedFor, { &point, 1 }, {});
				if (guardLogged < 8)
					logged = ++guardLogged;
			}
			if (logged)
				logger::error("[ORG] stream order: {} waits for off-stream submission #{}, which waits for {} {} (at {}). DXVK's stream has not "
							  "signalled that value, and this wait holds back what would: the GPU waits for itself. {}",
					a_label, unorderedFor, SemaphoreName(unordered.semaphore), unordered.value, reached, DescribeStreamOrder(48));
		}
	}
}

std::string RenderGraphRuntime::Impl::SemaphoreName(VkSemaphore a_semaphore) const
{
	if (a_semaphore == streamPoint)
		return "streamPoint";
	if (a_semaphore == computeExit)
		return "computeExit";
	if (a_semaphore == copyExit)
		return "copyExit";
	if (a_semaphore == framePace)
		return "framePace";
	rhi::VulkanTimelineInfo info{};
	if (frameWaitTimeline && *frameWaitTimeline && rhi::QueryNativeTimeline(frameWaitTimeline->Get(), rhi::RHI_IID_VK_TIMELINE, &info, sizeof(info)) &&
		static_cast<VkSemaphore>(info.timeline) == a_semaphore)
		return "frameWait";
	if (host)
		for (const auto& [timeline, value] : host->PassedSealedPoint().points) {
			rhi::VulkanTimelineInfo hostInfo{};
			if (timeline && *timeline && rhi::QueryNativeTimeline(timeline->Get(), rhi::RHI_IID_VK_TIMELINE, &hostInfo, sizeof(hostInfo)) &&
				static_cast<VkSemaphore>(hostInfo.timeline) == a_semaphore)
				return fmt::format("t{}", (*timeline)->GetHandle().index);
		}
	return fmt::format("{}", static_cast<const void*>(a_semaphore));
}

std::string RenderGraphRuntime::Impl::DescribeStreamOrder(std::size_t a_events) const
{
	static const auto counterValue = deviceProcAddr ? reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(deviceProcAddr(adoptedDevice, "vkGetSemaphoreCounterValue")) : nullptr;
	std::vector<StreamEvent> events;
	std::vector<StreamSignal> signals;
	std::vector<OffStreamSubmission> submissions;
	std::uint64_t flushes = 0, unorderedWaits = 0;
	{
		std::scoped_lock lock(streamOrderMutex);
		const std::size_t count = (std::min)({ a_events, kStreamEvents, static_cast<std::size_t>(streamEventCount) });
		for (std::size_t i = count; i > 0; --i)
			events.push_back((*streamEvents)[(streamEventCount - i) % kStreamEvents]);
		signals = streamSignals;
		submissions.assign(offStreamSubmissions.begin(), offStreamSubmissions.end());
		flushes = guardFlushes;
		unorderedWaits = guardUnordered;
	}
	// Each semaphore's name and the value it has reached, looked up once.
	struct Named
	{
		VkSemaphore semaphore;
		std::string name;
		std::uint64_t reached;
	};
	std::deque<Named> names;
	const auto lookup = [&](VkSemaphore a_semaphore) -> const Named& {
		for (const auto& entry : names)
			if (entry.semaphore == a_semaphore)
				return entry;
		std::uint64_t reached = 0;
		if (counterValue && a_semaphore)
			(void)counterValue(vkDevice, a_semaphore, &reached);
		return names.emplace_back(Named{ a_semaphore, SemaphoreName(a_semaphore), reached });
	};
	std::string out = fmt::format("guard flushes {}, unordered waits {}; stream signals (open/closed/reached):", flushes, unorderedWaits);
	for (const auto& signal : signals) {
		const auto& entry = lookup(signal.semaphore);
		out += fmt::format(" {} {}/{}/{}", entry.name, signal.open, signal.closed, entry.reached);
	}
	// Only the off-stream submissions not done yet: their waits are the other side of a cycle.
	out += "; off-stream submissions not done:";
	for (const auto& submission : submissions) {
		bool done = !submission.signals.empty();
		for (const auto& signal : submission.signals)
			done = done && lookup(signal.semaphore).reached >= signal.value;
		if (done)
			continue;
		out += fmt::format("\n    #{} {} signals", submission.serial, submission.copy ? "copy" : "compute");
		for (const auto& signal : submission.signals)
			out += fmt::format(" {}={}", lookup(signal.semaphore).name, signal.value);
		out += "; waits (its own and the earlier ones' on its queue):";
		for (const auto& dependency : submission.dependencies) {
			const auto& entry = lookup(dependency.semaphore);
			out += fmt::format(" {}>={}", entry.name, dependency.value);
			if (entry.reached < dependency.value)
				out += fmt::format(" (at {}, PENDING)", entry.reached);
		}
	}
	out += fmt::format("; the last {} events, oldest first:", events.size());
	for (const auto& event : events) {
		out += fmt::format("\n    [{}] {}", event.serial, event.kind);
		if (event.label[0])
			out += fmt::format(" '{}'", event.label);
		if (event.detail)
			out += fmt::format(" #{}", event.detail);
		const std::size_t points = std::size_t{ event.waits } + event.signals;
		for (std::size_t i = 0; i < points; ++i) {
			const auto& point = event.points[i];
			const auto& entry = lookup(point.semaphore);
			if (i == 0 && event.waits)
				out += "; waits:";
			if (i == event.waits)
				out += "; signals:";
			out += fmt::format(" {}{}{}", entry.name, i < event.waits ? ">=" : "=", point.value);
			if (entry.reached < point.value)
				out += " (PENDING)";
		}
		if (event.truncated)
			out += " ...";
	}
	return out;
}

void RenderGraphRuntime::Impl::ComputeSubmitter::Start(Impl& a_impl, const wchar_t* a_name)
{
	thread = std::thread([this, &a_impl, a_name] {
		SetThreadDescription(GetCurrentThread(), a_name);
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
		for (;;) {
			available.acquire();
			Batch batch;
			if (!batches.TryPop(batch))
				continue;
			if (batch.stop)
				return;
			VkSubmitInfo2 submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
			submit.waitSemaphoreInfoCount = static_cast<uint32_t>(batch.waits.size());
			submit.pWaitSemaphoreInfos = batch.waits.data();
			submit.commandBufferInfoCount = static_cast<uint32_t>(batch.commandBuffers.size());
			submit.pCommandBufferInfos = batch.commandBuffers.data();
			submit.signalSemaphoreInfoCount = static_cast<uint32_t>(batch.signals.size());
			submit.pSignalSemaphoreInfos = batch.signals.data();
			VkResult result;
			{
				ZoneScopedN("CS.ORG.ComputeSubmit");
				result = a_impl.SubmitOwnQueue(batch.queue, submit);
			}
			if (result != VK_SUCCESS) {
				auto expected = VK_SUCCESS;
				failure.compare_exchange_strong(expected, result);
			}
			submitted.fetch_add(1, std::memory_order_release);
			submitted.notify_all();
		}
	});
}

void RenderGraphRuntime::Impl::ComputeSubmitter::Push(Batch&& a_batch)
{
	pushed.fetch_add(1, std::memory_order_relaxed);
	batches.Push(std::move(a_batch));
	available.release();
}

void RenderGraphRuntime::Impl::ComputeSubmitter::Flush()
{
	const auto target = pushed.load(std::memory_order_relaxed);
	for (auto done = submitted.load(std::memory_order_acquire); done < target; done = submitted.load(std::memory_order_acquire))
		submitted.wait(done, std::memory_order_acquire);
}

RenderGraphRuntime::Impl::ComputeSubmitter::~ComputeSubmitter() { Stop(); }

void RenderGraphRuntime::Impl::ComputeSubmitter::Stop()
{
	if (!thread.joinable())
		return;
	Flush();
	Batch stop;
	stop.stop = true;
	batches.Push(std::move(stop));
	available.release();
	thread.join();
}

bool RenderGraphRuntime::Impl::FlushPendingSubmits(const char* a_label)
{
	batching = false;
	if (!pendingCount)
		return true;
	pendingInfos.assign(pendingCount, VkSubmitInfo2{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 });
	for (std::size_t i = 0; i < pendingCount; ++i) {
		const auto& pending = pendingSubmits[i];
		auto& info = pendingInfos[i];
		info.waitSemaphoreInfoCount = static_cast<uint32_t>(pending.waits.size());
		info.pWaitSemaphoreInfos = pending.waits.data();
		info.commandBufferInfoCount = static_cast<uint32_t>(pending.commandBuffers.size());
		info.pCommandBufferInfos = pending.commandBuffers.data();
		info.signalSemaphoreInfoCount = static_cast<uint32_t>(pending.signals.size());
		info.pSignalSemaphoreInfos = pending.signals.data();
	}
	DxvkOrgInteropSubmissionBatch batch{};
	batch.version = DXVK_ORG_INTEROP_VERSION;
	batch.submitCount = static_cast<uint32_t>(pendingCount);
	batch.submits = pendingInfos.data();
	batch.onSubmitted = &Impl::OnStreamSubmitted;
	batch.user = this;
	batch.label = a_label;
	const std::size_t enqueued = pendingCount;
	pendingCount = 0;
	streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
	if (FAILED(enqueueSubmissions(globals::d3d::device, &batch))) {
		streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
		return false;
	}
	for (std::size_t i = 0; i < enqueued; ++i)
		NoteEnqueued("graph submission", a_label, pendingSubmits[i].waits, pendingSubmits[i].signals);
	return true;
}

void RenderGraphRuntime::Impl::LockQueue(void* a_user, VkQueue)
{
	static_cast<Impl*>(a_user)->interop->LockSubmissionQueue();
}

void RenderGraphRuntime::Impl::UnlockQueue(void* a_user, VkQueue)
{
	static_cast<Impl*>(a_user)->interop->ReleaseSubmissionQueue();
}

void RenderGraphRuntime::Impl::OnStreamSubmitted(void* a_user, VkResult a_result)
{
	auto* self = static_cast<Impl*>(a_user);
	if (a_result != VK_SUCCESS && !self->faulted.exchange(true)) {
		logger::error("[ORG] DXVK failed to submit render graph work ({}); disabling the graph", static_cast<int>(a_result));
		FaultIsFatal(fmt::format("DXVK failed to submit render graph work (VkResult {})", static_cast<int>(a_result)));
	}
	self->streamSubmitted.fetch_add(1, std::memory_order_release);
}

bool RenderGraphRuntime::Impl::WaitForStreamSubmissions(std::chrono::milliseconds a_timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + a_timeout;
	const uint64_t target = streamEnqueued.load(std::memory_order_acquire);
	for (uint64_t done = streamSubmitted.load(std::memory_order_acquire); done < target; done = streamSubmitted.load(std::memory_order_acquire)) {
		if (std::chrono::steady_clock::now() >= deadline)
			return false;
		// Only other threads reach this, and the graph does not submit from them per frame, so polling is cheap.
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	return true;
}

VkResult RenderGraphRuntime::Impl::Submit(void* a_user, VkQueue a_queue, const VkSubmitInfo2& a_submit)
{
	auto* self = static_cast<Impl*>(a_user);
	// The compute and copy queues are the graph's alone. Timeline waits on values still in DXVK's stream are legal.
	// The host's submission thread finishes the epochs' tickets.
	auto* host = self->finishingHost.load(std::memory_order_acquire);
	const bool finishing = host && host->OnSubmissionThread();
	const bool copy = a_queue == self->copyQueue;
	if (copy || a_queue == self->computeQueue) {
		ZoneScopedN("CS.ORG.OffStreamSubmit");
		// The ticket's epoch: its place in DXVK's stream is the entry point this queue's first submission of it waits for.
		auto* stream = finishing ? static_cast<EpochStream*>(host->SubmissionContext()) : nullptr;
		if (!stream) {
			logger::error("[ORG] A {}-queue submission came from outside an epoch's ticket on the submission thread", copy ? "copy" : "compute");
			return VK_ERROR_UNKNOWN;
		}
		VkSubmitInfo2 submit = a_submit;
		bool& entered = copy ? stream->copyEntered : stream->computeEntered;
		if (!entered) {
			entered = true;
			stream->waits.assign(a_submit.pWaitSemaphoreInfos, a_submit.pWaitSemaphoreInfos + a_submit.waitSemaphoreInfoCount);
			stream->waits.push_back({ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, self->streamPoint, stream->entry,
				VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 });
			submit.waitSemaphoreInfoCount = static_cast<uint32_t>(stream->waits.size());
			submit.pWaitSemaphoreInfos = stream->waits.data();
		}
		// Also signal the queue's exit timeline, which the stream's exit wait uses.
		auto& submitter = copy ? self->copySubmitter : self->computeSubmitter;
		if (const VkResult failed = submitter.failure.load(std::memory_order_acquire); failed != VK_SUCCESS)
			return failed;
		const VkSemaphoreSubmitInfo exit{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, copy ? self->copyExit : self->computeExit,
			copy ? ++self->copyExitValue : ++self->computeExitValue, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
		ComputeSubmitter::Batch batch;
		batch.queue = a_queue;
		batch.waits.assign(submit.pWaitSemaphoreInfos, submit.pWaitSemaphoreInfos + submit.waitSemaphoreInfoCount);
		batch.commandBuffers.assign(submit.pCommandBufferInfos, submit.pCommandBufferInfos + submit.commandBufferInfoCount);
		batch.signals.assign(submit.pSignalSemaphoreInfos, submit.pSignalSemaphoreInfos + submit.signalSemaphoreInfoCount);
		batch.signals.push_back(exit);
		self->NoteOffStream(copy, batch.waits, batch.signals);
		submitter.Push(std::move(batch));
		const auto tail = std::ranges::find(stream->tail, exit.semaphore, &VkSemaphoreSubmitInfo::semaphore);
		if (tail != stream->tail.end())
			*tail = exit;
		else
			stream->tail.push_back(exit);
		return VK_SUCCESS;
	}
	if (finishing) {
		// The in-stream epochs' graphics work is DXVK's stream, which waits for this thread: a graphics submission from it would
		// wait for that stream in turn.
		logger::error("[ORG] A graphics-queue submission came from the submission thread");
		return VK_ERROR_UNKNOWN;
	}
	if (a_queue == self->uploadQueue) {
		return self->SubmitOwnQueue(a_queue, a_submit);
	}
	if (::GetCurrentThreadId() == self->streamThread.load(std::memory_order_relaxed)) {
		if (self->batching) {
			if (self->pendingCount == self->pendingSubmits.size())
				self->pendingSubmits.emplace_back();
			auto& pending = self->pendingSubmits[self->pendingCount++];
			pending.waits.assign(a_submit.pWaitSemaphoreInfos, a_submit.pWaitSemaphoreInfos + a_submit.waitSemaphoreInfoCount);
			pending.commandBuffers.assign(a_submit.pCommandBufferInfos, a_submit.pCommandBufferInfos + a_submit.commandBufferInfoCount);
			pending.signals.assign(a_submit.pSignalSemaphoreInfos, a_submit.pSignalSemaphoreInfos + a_submit.signalSemaphoreInfoCount);
			return VK_SUCCESS;
		}
		// In D3D11 stream order, after every D3D11 command so far. Nothing is waited for here.
		DxvkOrgInteropSubmission submission{};
		submission.version = DXVK_ORG_INTEROP_VERSION;
		submission.waitCount = a_submit.waitSemaphoreInfoCount;
		submission.waits = a_submit.pWaitSemaphoreInfos;
		submission.commandBufferCount = a_submit.commandBufferInfoCount;
		submission.commandBuffers = a_submit.pCommandBufferInfos;
		submission.signalCount = a_submit.signalSemaphoreInfoCount;
		submission.signals = a_submit.pSignalSemaphoreInfos;
		submission.onSubmitted = &Impl::OnStreamSubmitted;
		submission.user = self;
		// Nsight and RenderDoc group the epoch's command buffers under this label. DXVK adds it only under a capture tool.
		submission.label = SegmentLabel(RenderGraphRuntime::Get().CurrentSegment());
		self->streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
		if (FAILED(self->enqueueSubmission(globals::d3d::device, &submission))) {
			self->streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
			return VK_ERROR_UNKNOWN;
		}
		self->NoteEnqueued("graph submission", submission.label, { a_submit.pWaitSemaphoreInfos, a_submit.waitSemaphoreInfoCount },
			{ a_submit.pSignalSemaphoreInfos, a_submit.signalSemaphoreInfoCount });
		return VK_SUCCESS;
	}

	// Graphics work goes into DXVK's stream in its order, so only the thread that owns the stream submits it. From another thread
	// it would either jump ahead of the stream or wait for it.
	FaultIsFatal(fmt::format("a graphics-queue submission came from thread {}, not the render thread {}", ::GetCurrentThreadId(),
		self->streamThread.load(std::memory_order_relaxed)));
	return VK_ERROR_UNKNOWN;
}

std::string RenderGraphRuntime::DescribeStreamOrder(std::size_t a_events) const
{
	return IsActive() ? impl->DescribeStreamOrder(a_events) : std::string("inactive");
}
