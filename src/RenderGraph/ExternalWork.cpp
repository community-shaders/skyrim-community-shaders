// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/ExternalWork.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Runtime.h>
#include <Render/RenderGraph/PersistentGraph.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/StagedUploadBatch.h>

#include <atomic>
#include <mutex>
#include <string>

namespace RenderGraph::ExternalWork
{
	namespace
	{
		struct State
		{
			std::mutex lock;
			std::unique_ptr<org::ExternalClient> client;
			std::shared_ptr<org::Runtime> runtime;
			bool shutDown = false;  // nothing is submitted any more
			std::atomic<std::uint64_t> submissions{ 0 };
		};

		State& Get()
		{
			static State state;
			return state;
		}

		/**
		* @brief The graphs' uploads queued before this work, submitted ahead of it: a buffer or texture made with contents (engine
		* geometry, a texture's first contents) is otherwise copied only at the graphs' next submission, after work outside them that
		* may use it. Render thread (the upload service's owner), with the state's lock; elsewhere nothing is taken.
		*/
		using UploadBatches = std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>;

		/** @brief The staged uploads queued so far, for SubmitUploads. Render thread, with the state's lock. */
		UploadBatches TakeQueuedUploads(State& a_state)
		{
			const auto& uploads = a_state.runtime ? a_state.runtime->Uploads() : nullptr;
			UploadBatches batches;
			if (!uploads || !uploads->TakeStagedUploadsForSubmission(batches))
				batches.clear();
			return batches;
		}

		/** @brief Submits uploads that TakeQueuedUploads took. With the state's lock. */
		void SubmitUploads(State& a_state, UploadBatches a_batches)
		{
			if (a_batches.empty())
				return;
			auto& batches = a_batches;
			// Held until the copies are submitted, so no graph's admission comes between the textures' states and their copies.
			std::unique_lock hold(a_state.runtime->Sequencer()->mutex);
			a_state.runtime->SeedFreshTextureUploads(batches, 0);
			auto keep = std::make_shared<const std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>>(std::move(batches));
			a_state.client->Submit(
				0, {},
				[keep](rhi::CommandList& a_list) {
					org::runtime::StagedUploadBatch::RecordCopies(a_list, *keep, "CS external work uploads");
					// The work after them on the queue reads what they wrote.
					const auto full = rhi::FullMemoryBarrier();
					a_list.Barriers({ .globals = { &full, 1u } });
				},
				{}, keep, {});
		}

		void SubmitQueuedUploads(State& a_state)
		{
			SubmitUploads(a_state, TakeQueuedUploads(a_state));
		}
	}

	void Start(std::shared_ptr<org::Runtime> a_runtime, rhi::Device a_device)
	{
		auto& state = Get();
		std::lock_guard guard(state.lock);
		if (state.client || state.shutDown)
			RenderGraph::Fatal("external work", "ORG's external client was made twice, or after its shutdown");
		try {
			org::ExternalClient::Desc desc{};
			state.runtime = a_runtime;
			desc.runtime = std::move(a_runtime);
			// The graphs' queue slots in their order, since a handoff matches queues by slot.
			desc.queues = { { a_device.GetQueue(rhi::QueueKind::Graphics), rhi::QueueKind::Graphics },
				{ a_device.GetQueue(rhi::QueueKind::Compute), rhi::QueueKind::Compute }, { a_device.GetQueue(rhi::QueueKind::Copy), rhi::QueueKind::Copy } };
			desc.name = "CS external work";
			desc.entryFullBarrier = true;
			// The context's operations, DCLF's commands and the presents share it, so a submission never waits for an earlier one's slot.
			desc.capacity = 256;
			state.client = std::make_unique<org::ExternalClient>(std::move(desc));
		} catch (const std::exception& e) {
			RenderGraph::Fatal("external work", fmt::format("ORG's external client could not be made: {}", e.what()));
		}
		logger::info("[ORG] external work: ORG's external client is ready with the native device (open submissions: each leaves what it used "
					 "in the state it declared, for the ledgers to carry on)");
	}

	bool Submit(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive, std::span<const rhi::TimelinePoint> a_signals, std::span<const rhi::TimelinePoint> a_waits)
	{
		// Stages whose commit point this is commit first, since this work must follow them on the GPU.
		::FrameAnchors::BeforeGpuWork("external work");
		// So do the render owner's epochs still on the submission thread.
		RenderGraphRuntime::Get().DrainSubmissions("external work");
		auto& state = Get();
		// One submission at a time. The lock also covers Start and Shutdown.
		std::lock_guard guard(state.lock);
		// The window's close: nothing is submitted any more.
		if (state.shutDown)
			return false;
		if (!state.client)
			RenderGraph::Fatal("external work", fmt::format("'{}' has no ORG external client to submit through (it is made with the native device)", a_label));
		try {
			SubmitQueuedUploads(state);
			state.client->Submit(0, a_accesses, a_record, a_signals, std::move(a_keepAlive), a_waits);
		} catch (const std::exception& e) {
			RenderGraph::Fatal("external work", fmt::format("ORG's external client could not submit '{}': {}", a_label, e.what()));
		}
		state.submissions.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	bool SubmitInOrder(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive, std::span<const rhi::TimelinePoint> a_signals, std::span<const rhi::TimelinePoint> a_waits)
	{
		if (!RenderGraphRuntime::Get().QueuesSubmissions())
			return Submit(a_label, a_accesses, a_record, std::move(a_keepAlive), a_signals, a_waits);
		// Stages whose commit point this is commit first. Their epochs are queued ahead of this work.
		::FrameAnchors::BeforeGpuWork("external work");
		auto& state = Get();
		std::shared_ptr<org::ExternalClient::Recorded> recorded;
		UploadBatches uploads;
		{
			std::lock_guard guard(state.lock);
			if (state.shutDown)
				return false;
			if (!state.client)
				RenderGraph::Fatal("external work", fmt::format("'{}' has no ORG external client to submit through (it is made with the native device)", a_label));
			// The uploads queued before this work go ahead of it, as with Submit.
			uploads = TakeQueuedUploads(state);
			try {
				recorded = state.client->Record(0, a_accesses, a_record, a_signals, std::move(a_keepAlive), a_waits);
			} catch (const std::exception& e) {
				RenderGraph::Fatal("external work", fmt::format("ORG's external client could not record '{}': {}", a_label, e.what()));
			}
		}
		// Queued after the lock goes: a pass recorded on the submission thread may submit through this client meanwhile.
		RenderGraphRuntime::Get().QueueOnSubmitThread([recorded = std::move(recorded), uploads = std::move(uploads), label = std::string(a_label)]() mutable {
			auto& state = Get();
			std::lock_guard guard(state.lock);
			if (state.shutDown)
				return;
			try {
				SubmitUploads(state, std::move(uploads));
				state.client->SubmitRecorded(std::move(recorded));
			} catch (const std::exception& e) {
				RenderGraph::Fatal("external work", fmt::format("ORG's external client could not submit '{}': {}", label, e.what()));
			}
			state.submissions.fetch_add(1, std::memory_order_relaxed);
		});
		return true;
	}

	void Shutdown()
	{
		auto& state = Get();
		std::lock_guard guard(state.lock);
		state.shutDown = true;
		if (!state.client)
			return;
		try {
			state.client->ShutdownTaskWorkers();
			// The destructor waits for every submission.
			state.client.reset();
		} catch (const std::exception& e) {
			logger::error("[ORG] external work: shutdown failed: {}", e.what());
			(void)state.client.release();
		}
		state.runtime.reset();
		logger::info("[ORG] external work: {} submissions in the session", state.submissions.load(std::memory_order_relaxed));
	}
}

