// Buffer view refs from the graph host's device. Built with OpenRenderGraph only.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/PreparedPass.h>
#include <Resources/BackedResource.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

#include <chrono>
#include <algorithm>
#include <filesystem>
#include <format>
#include <mutex>
#include <span>
#include <string>

namespace RenderGraph
{
	namespace logger = SKSE::log;

	BufferRef BufferRefOf(rhi::ResourceHandle a_buffer, std::uint64_t a_offset, std::source_location a_where)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		return host ? BufferRefOf(org::host::Device(*host), a_buffer, a_offset, a_where) : BufferRef{};
	}

	namespace
	{
		/** @brief The ref of a_buffer's current backing. It names the backing, so whoever keeps it must hold the buffer still or follow its moves. */
		BufferRef CurrentRef(const org::Buffer& a_buffer, std::uint64_t a_offset)
		{
			const auto version = org::CaptureBackingVersion(const_cast<org::Buffer&>(a_buffer));
			return version ? ToBufferRef(version->ViewRef(a_offset)) : BufferRef{};
		}
	}

	BufferRef BufferRefOf(const org::Buffer& a_buffer, std::uint64_t a_offset, std::source_location a_where)
	{
		// The validator judges an ORG buffer by the graph's own rule, not as a handle.
		if (UndeclaredAccess::On())
			UndeclaredAccess::NoteResource(a_buffer, "BufferRefOf", a_where);
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return {};
		// The ref names a slot whose descriptors name this native buffer, so the buffer must not move while the ref is out.
		Relocation::FollowAtIdle(a_buffer);
		return CurrentRef(a_buffer, a_offset);
	}

	BufferRef DeclaredRefOf(const org::Buffer& a_buffer, std::uint64_t a_offset, std::source_location)
	{
		if (!RenderGraphRuntime::Get().Host())
			return {};
		Relocation::FollowAtIdle(a_buffer);
		return CurrentRef(a_buffer, a_offset);
	}

	BufferRef DeclaredRefOf(rhi::Device a_device, const org::Buffer& a_buffer, std::uint64_t a_offset, std::source_location)
	{
		Relocation::FollowAtIdle(a_buffer);
		return a_device ? CurrentRef(a_buffer, a_offset) : BufferRef{};
	}

	namespace
	{
		/** @brief One site's and buffer's latch checks, kept across graph builds. */
		struct MismatchCounts
		{
			std::string site, what;
			std::atomic<std::uint64_t> checked{ 0 }, mismatched{ 0 }, skipped{ 0 };
			std::atomic<bool> logged{ false };
			std::uint64_t reportedMismatched = 0, reportedSkipped = 0;  // at the last summary, under the registry's lock
		};

		struct MismatchRegistry
		{
			std::mutex lock;
			std::vector<std::unique_ptr<MismatchCounts>> entries;
			std::atomic<std::int64_t> lastSummary{ 0 };
		};

		MismatchRegistry& Mismatches()
		{
			static MismatchRegistry registry;
			return registry;
		}

		MismatchCounts& CountsOf(std::string_view a_site, std::string_view a_what)
		{
			auto& registry = Mismatches();
			std::lock_guard guard(registry.lock);
			for (const auto& entry : registry.entries)
				if (entry->site == a_site && entry->what == a_what)
					return *entry;
			auto& made = registry.entries.emplace_back(std::make_unique<MismatchCounts>());
			made->site = a_site;
			made->what = a_what;
			return *made;
		}

		// Every 10 seconds, the sites whose counts grew. A real mismatch grows every frame, a race between frames in flight shows as skips.
		void SummarizeMismatches()
		{
			auto& registry = Mismatches();
			const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			auto last = registry.lastSummary.load(std::memory_order_relaxed);
			if (now - last < 10 || !registry.lastSummary.compare_exchange_strong(last, now))
				return;
			std::lock_guard guard(registry.lock);
			for (const auto& entry : registry.entries) {
				const auto mismatched = entry->mismatched.load(std::memory_order_relaxed);
				const auto skipped = entry->skipped.load(std::memory_order_relaxed);
				if (mismatched == entry->reportedMismatched && skipped == entry->reportedSkipped)
					continue;
				entry->reportedMismatched = mismatched;
				entry->reportedSkipped = skipped;
				logger::info("[ORG] declared view mismatch stats: {} reads '{}': {} mismatched of {} checked, {} skipped (the latch and the backing were "
							 "different frames)",
					entry->site, entry->what, mismatched, entry->checked.load(std::memory_order_relaxed), skipped);
			}
		}
	}

	struct DeclaredRefs::Entry
	{
		std::string what;
		org::ResourceBindingToken binding;
		std::shared_ptr<const RefLatch> latch;
		std::shared_ptr<org::VersionedBuffer> late;  // checked against its current version
	};

	namespace
	{
		template <class T>
		org::ResourceBindingToken Declare(org::RenderPassBuilder& a_builder, T& a_buffer, RefAccess a_access, std::string_view a_what,
			std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out, std::shared_ptr<org::VersionedBuffer> a_late = nullptr)
		{
			const auto binding = a_access == RefAccess::Write ? a_builder.UnorderedAccess(a_buffer, std::span<const org::UavView>{}).Resource() :
			                                                    a_builder.ShaderResource(a_buffer, std::span<const org::SrvView>{}).Resource();
			if (a_latch) {
				if (!a_out.entries)
					a_out.entries = std::make_shared<std::vector<DeclaredRefs::Entry>>();
				a_out.entries->push_back({ .what = std::string(a_what), .binding = binding, .latch = std::move(a_latch), .late = std::move(a_late) });
			}
			return binding;
		}
	}

	org::ResourceBindingToken DeclareRef(org::RenderPassBuilder& a_builder, const std::shared_ptr<org::Buffer>& a_buffer, RefAccess a_access, std::string_view a_what,
		std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out)
	{
		return Declare(a_builder, a_buffer, a_access, a_what, std::move(a_latch), a_out);
	}

	org::ResourceBindingToken DeclareRef(org::RenderPassBuilder& a_builder, org::VersionedBuffer& a_buffer, RefAccess a_access, std::string_view a_what,
		std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out)
	{
		return Declare(a_builder, a_buffer, a_access, a_what, std::move(a_latch), a_out);
	}

	org::ResourceBindingToken DeclareLateRef(org::RenderPassBuilder& a_builder, const std::shared_ptr<org::VersionedBuffer>& a_buffer, RefAccess a_access,
		std::string_view a_what, std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out)
	{
		return Declare(a_builder, *a_buffer, a_access, a_what, std::move(a_latch), a_out, a_buffer);
	}

	LateRefBuffer::LateRefBuffer(std::string_view a_name) :
		name(a_name)
	{
		auto standIn = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, 1, 4, false);
		standIn->SetName(std::format("{}.stand-in", a_name));
		standIn->Materialize();
		buffer = org::VersionedBuffer::CreateLateBound(std::move(standIn));
	}

	BufferRef LateRefBuffer::Publish(const std::shared_ptr<org::Buffer>& a_backing, std::shared_ptr<const void> a_owner, BufferRef a_used)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!a_backing || !host) {
			latch->Set({});
			return {};
		}
		// The same backing again keeps its version.
		if (buffer->Get() != a_backing)
			buffer->PublishLate(a_backing, std::move(a_owner));
		Relocation::FollowAtIdle(*a_backing);
		const BufferRef ref = CurrentRef(*a_backing, 0);
		latch->Set(a_used ? a_used : ref);
		return ref;
	}

	void LateRefBuffer::Declare(org::RenderPassBuilder& a_builder, RefAccess a_access, DeclaredRefs& a_out) const
	{
		DeclareLateRef(a_builder, buffer, a_access, name, latch, a_out);
	}

	BufferRef DeclaredBufferRef(const org::FramePreparationContext& a_preparation, const org::ResourceBindingToken& a_binding, std::uint64_t a_offset)
	{
		// The preparation's bindings hold the version a versioned buffer binds this frame.
		const auto resource = a_preparation.ResolveCapturedResource(a_preparation.CaptureResource(a_binding));
		rhi::Device device = a_preparation.device;
		if (!device)
			if (auto* host = RenderGraphRuntime::Get().Host())
				device = org::host::Device(*host);
		return MakeBufferRef(device, resource.GetHandle(), a_offset, std::source_location::current());
	}

	void CheckDeclaredRefs(const DeclaredRefs& a_refs, const org::FramePreparationContext& a_preparation, std::string_view a_site)
	{
		if (!a_refs.entries)
			return;
		for (const auto& entry : *a_refs.entries) {
			// Read the frame before the latch, so a frame that ends during the check makes it a skip.
			const std::uint64_t frame = RefFrame();
			const auto latched = entry.latch->Take();
			if (!latched.ref)
				continue;
			// By site and buffer, across builds.
			auto& counts = CountsOf(a_site, entry.what);
			BufferRef declared{};
			bool matched = false;
			try {
				if (entry.late) {
					// The current version and the latch must both be this frame's. Otherwise it is a race between frames in flight, not a mismatch.
					const auto current = entry.late->Get();
					auto* host = RenderGraphRuntime::Get().Host();
					if (!current || !host)
						continue;  // no version published yet
					declared = CurrentRef(*current, 0);
					if (latched.frame != frame || RefFrame() != frame) {
						counts.skipped.fetch_add(1, std::memory_order_relaxed);
						continue;
					}
					matched = declared.viewSlot == latched.ref.viewSlot;
				} else {
					// The version bound to this preparation, which may be older than the latch's latest.
					declared = DeclaredBufferRef(a_preparation, entry.binding);
					matched = declared.viewSlot == latched.ref.viewSlot ||
					          std::ranges::any_of(latched.history, [&](const BufferRef& a_ref) { return a_ref && a_ref.viewSlot == declared.viewSlot; });
				}
			} catch (const std::exception& e) {
				counts.checked.fetch_add(1, std::memory_order_relaxed);
				counts.mismatched.fetch_add(1, std::memory_order_relaxed);
				if (!counts.logged.exchange(true, std::memory_order_relaxed))
					logger::warn("[ORG] declared view mismatch: {} reads '{}' through buffer view ref {{slot {}}}, and its declaration does not resolve: {}", a_site,
						entry.what, latched.ref.viewSlot, e.what());
				continue;
			}
			counts.checked.fetch_add(1, std::memory_order_relaxed);
			if (matched)
				continue;
			counts.mismatched.fetch_add(1, std::memory_order_relaxed);
			if (!counts.logged.exchange(true, std::memory_order_relaxed))
				logger::warn("[ORG] declared view mismatch: {} reads '{}' through buffer view ref {{slot {}}} (latched in frame {}), the declared buffer's bound "
							 "backing is slot {} (first; \"declared view mismatch stats\" lines count them)",
					a_site, entry.what, latched.ref.viewSlot, latched.frame, declared.viewSlot);
		}
		SummarizeMismatches();
	}

}

