#include "EnginePorts/Textures/TextureFeedback.h"
#include "RenderGraph/BufferRefs.h"

#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "RenderGraph/Validation/Memcheck.h"
#include "State.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/PassBuilders.h>
#include <Render/RunReadback.h>
#include <Render/Runtime/IUploadService.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include <ORGModuleServices/Async/PublishedValue.h>

namespace DCLF::TextureFeedback
{
	namespace
	{
		constexpr std::uint64_t kBytes = std::uint64_t(kWords) * sizeof(std::uint32_t);
		// One region per stable run of the colour epoch, as the other DCLF readbacks.
		constexpr std::uint32_t kRegions = 16;

		std::mutex makeLock;
		std::shared_ptr<org::Buffer> buffer;         // kept for the process
		std::shared_ptr<org::RunReadback> readback;  // kept across builds, since kept recordings name its regions
		std::atomic<std::uint64_t> ref{ 0 };
		org::async::PublishedValue<const GrassViews> grassViews;

		// Render thread. Whether each region has a copy, and the frame its last copy was recorded in.
		std::array<bool, kRegions> copied{};
		std::array<std::uint32_t, kRegions> copiedFrame{};
		// The newest done copy: its frame in the high word, its region plus kPublished in the low. 0 before the first.
		constexpr std::uint64_t kPublished = 0x100;
		std::atomic<std::uint64_t> newest{ 0 };
		// The worker's: the copy it last read.
		std::uint64_t taken = 0;
		std::atomic<std::uint64_t> reads{ 0 }, ageFrames{ 0 };
		std::atomic<std::uint32_t> maxAge{ 0 };

		std::uint32_t FrameNow()
		{
			return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
		}

		struct ReadbackBindings
		{
			org::ResourceBindingToken words;
		};
		struct ReadbackPrepared
		{
			std::shared_ptr<org::RunReadback> readback;
		};

		/** @brief Copies every word into the run's region. A fixed copy, so the recording depends on the run alone. */
		class ReadbackPass final : public org::TypedRenderGraphPass<ReadbackPass, ReadbackPrepared, ReadbackBindings>
		{
		public:
			ReadbackPass(std::shared_ptr<org::Buffer> a_words, std::shared_ptr<org::RunReadback> a_readback) :
				words(std::move(a_words)), target(std::move(a_readback)) {}

			// The pixel stages' writes are not declared. The copy needs no order with them: a word it misses comes with the next copy.
			ReadbackBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(words) };
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			ReadbackPrepared Prepare(const ReadbackBindings&, const org::PassPrepareContext&) const { return { target }; }

			static void Record(const ReadbackBindings& a_bindings, const ReadbackPrepared& a_prepared, org::PassRecordContext& a_recording)
			{
				const auto& into = a_prepared.readback;
				const std::uint32_t region = into ? into->RegionOf(a_recording.Run()) : org::RunReadback::kNoRegion;
				if (region == org::RunReadback::kNoRegion)
					return;
				into->RecordCopy(a_recording.Commands(), region, 0, a_recording.Resolve(a_bindings.words).GetHandle(), 0, kBytes);
			}

		private:
			std::shared_ptr<org::Buffer> words;
			std::shared_ptr<org::RunReadback> target;
		};
	}

	void Ensure()
	{
		std::scoped_lock lock(makeLock);
		if (buffer)
			return;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !org::host::Graph(*host))
			return;
		const auto& uploads = org::host::GetRuntime(*host).Uploads();
		if (!uploads) {
			logger::warn("[DCLF] Texture streaming's feedback buffer has no upload service: no feedback");
			return;
		}
		auto made = org::Buffer::CreateShared(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, kBytes, true);
		made->SetName("cs.dclf.texture-feedback");
		auto into = org::RunReadback::CreateRegions("cs.dclf.texture-feedback-readback", static_cast<std::uint32_t>(kBytes), kRegions,
			RenderGraph::FatalHandler("Drawcall Limit Fix"));
		// Shaders write it unordered and only the readback pass reads it, which needs no order with them.
		if (RenderGraph::UndeclaredAccess::On())
			RenderGraph::UndeclaredAccess::NoteHostFeedback(made);
		RenderGraph::Memcheck::DeclareFeedback(made->GetAPIResource().GetHandle());
		const auto bufferRef = RenderGraph::BufferRefOf(*made);
		if (!into || !bufferRef) {
			logger::warn("[DCLF] Texture streaming's feedback buffer has no {}: no feedback", into ? "buffer view ref" : "readback");
			return;
		}
		// Zero words are empty. The next graph submission copies the zeros in before its own work.
		const std::vector<std::uint32_t> zeros(kWords, 0u);
		uploads->UploadData(zeros.data(), kBytes, org::runtime::UploadTarget::FromShared(made), 0, __FILE__, __LINE__);
		buffer = std::move(made);
		readback = std::move(into);
		ref.store(bufferRef.Bits(), std::memory_order_release);
	}

	void PublishGrassViews(std::shared_ptr<const GrassViews> a_views) { grassViews.Publish(std::move(a_views)); }

	std::shared_ptr<const GrassViews> PublishedGrassViews() { return grassViews.Load(); }

	RenderGraph::BufferRef Ref()
	{
		const std::uint64_t bits = ref.load(std::memory_order_acquire);
		return { static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32) };
	}

	std::shared_ptr<org::RenderPass> MakeReadbackPass()
	{
		std::scoped_lock lock(makeLock);
		return buffer && readback ? std::make_shared<ReadbackPass>(buffer, readback) : nullptr;
	}

	void NoteColourCommit()
	{
		std::shared_ptr<org::RunReadback> into;
		{
			std::scoped_lock lock(makeLock);
			into = readback;
		}
		auto* host = RenderGraphRuntime::Get().Host();
		if (!into || !host)
			return;
		// Inside the colour commit the run's last execution is done, and this one is not yet submitted.
		const std::uint32_t region = into->RegionOf(org::host::CurrentRun(*host));
		if (region >= kRegions)
			return;
		if (copied[region])
			newest.store((std::uint64_t(copiedFrame[region]) << 32) | kPublished | region, std::memory_order_release);
		copied[region] = true;
		copiedFrame[region] = FrameNow();
	}

	bool ReadNewest(const std::function<void(const std::uint32_t*, std::uint32_t)>& a_read)
	{
		const std::uint64_t copy = newest.load(std::memory_order_acquire);
		if (!copy || copy == taken)
			return false;
		std::shared_ptr<org::RunReadback> from;
		{
			std::scoped_lock lock(makeLock);
			from = readback;
		}
		if (!from)
			return false;
		taken = copy;
		// The run may copy into the region again meanwhile. Each word is valid alone, so a torn read only gives older words.
		from->ReadRegion(static_cast<std::uint32_t>(copy & 0xFF), [&](const std::byte* a_bytes) {
			a_read(reinterpret_cast<const std::uint32_t*>(a_bytes), static_cast<std::uint32_t>(copy >> 32));
		});
		const std::uint32_t age = FrameNow() - static_cast<std::uint32_t>(copy >> 32);
		reads.fetch_add(1, std::memory_order_relaxed);
		ageFrames.fetch_add(age, std::memory_order_relaxed);
		for (std::uint32_t seen = maxAge.load(std::memory_order_relaxed); age > seen && !maxAge.compare_exchange_weak(seen, age, std::memory_order_relaxed);) {}
		return true;
	}

	ReadbackStats TakeReadbackStats()
	{
		return { reads.exchange(0, std::memory_order_relaxed), ageFrames.exchange(0, std::memory_order_relaxed), maxAge.exchange(0, std::memory_order_relaxed) };
	}
}
