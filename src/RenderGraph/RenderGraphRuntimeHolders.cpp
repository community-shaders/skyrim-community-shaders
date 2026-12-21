// The render graph runtime's rows in the holder table: CS's GPU release queues, and adapters for what ORG and BasicRHI hold
// (their deferred deletions, upload pages, geometry pages and memory blocks). The submodules only expose statistics; the rows
// that read them live here.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"
#include "Snapshot/Holders.h"

#include <OpenRenderGraph/DeviceMemory.h>
#include <OpenRenderGraph/GpuLedger.h>
#include <OpenRenderGraph/Runtime.h>
#include <Resources/MemoryGroup.h>
#include <Resources/RangePool.h>

#include <array>
#include <chrono>
#include <mutex>

namespace
{
	namespace H = ::Snapshot::Holders;

	/**
	 * @brief The memory groups' blocks, visited once per census rather than once per row: every group's rows read the same visit.
	 * A visit older than a quarter second is taken again.
	 */
	const org::memory::GroupBlocks& GroupBlocks(org::MemoryGroup a_group)
	{
		static std::mutex lock;
		static org::memory::GroupBlocks blocks[org::memory::kMemoryGroups]{};
		static std::chrono::steady_clock::time_point taken{};
		const std::scoped_lock held(lock);
		const auto now = std::chrono::steady_clock::now();
		if (now - taken > std::chrono::milliseconds(250)) {
			if (!org::memory::MemoryGroupBlocks(blocks))
				for (auto& group : blocks)
					group = {};
			taken = now;
		}
		return blocks[static_cast<std::size_t>(a_group)];
	}

	template <org::MemoryGroup Group>
	void RegisterGroup(const char* a_live, const char* a_empty, const char* a_partial, const char* a_limit)
	{
		H::Register({ .name = a_live, .bound = H::Bound::Process, .side = H::Side::Any,
			.count = [] {
				const auto& group = GroupBlocks(Group);
				return H::Count{ .items = group.blocks, .bytes = group.blockBytes };
			},
			.limit = a_limit, .varies = "the allocator's layout: blocks are not compacted", .holds = "a device memory block of the group (bytes: the blocks' size)" });
		H::Register({ .name = a_empty, .bound = H::Bound::Process, .side = H::Side::Any,
			.count = [] {
				const auto& group = GroupBlocks(Group);
				return H::Count{ .items = group.emptyBlocks, .bytes = group.emptyBytes };
			},
			.limit = a_limit, .varies = "the allocator's layout: blocks are not compacted", .holds = "a block of the group with no allocation in it" });
		H::Register({ .name = a_partial, .bound = H::Bound::Process, .side = H::Side::Any,
			.count = [] {
				const auto& group = GroupBlocks(Group);
				return H::Count{ .items = group.partialBlocks, .bytes = group.blockBytes - group.usedBytes - group.emptyBytes };
			},
			.limit = "blocks are not compacted: a partly filled block stays until its last allocation goes", .varies = "the allocator's layout: blocks are not compacted",
			.holds = "a partly filled block of the group (bytes: the free space in partly filled blocks)" });
	}
}

bool RenderGraphRuntime::RegisterHolders()
{
	// CS's own GPU release queues: the render owner drains the first two each frame, any thread fills the third.
	H::Register({ .name = "RenderGraph.Releases.D3D11", .bound = H::Bound::Frame, .side = H::Side::Render,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl || impl->d3d11Releases.empty())
				return H::Count{};
			// The head's query identifies it: the watch needs only to see whether the head changed.
			return H::Count{ .items = impl->d3d11Releases.size(), .oldest = reinterpret_cast<std::uintptr_t>(impl->d3d11Releases.front().query.get()) };
		},
		.watch = true, .holds = "an owner held until an event query issued after its release completes (guest)" });
	H::Register({ .name = "RenderGraph.Releases.Native", .bound = H::Bound::Frame, .side = H::Side::Render,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl)
				return H::Count{};
			return H::Count{ .items = impl->nativeReleases.size(), .oldest = impl->nativeReleases.empty() ? 0 : impl->nativeReleases.front().submissions };
		},
		.watch = true, .holds = "an owner held until every graph submission made before its release completes (native)" });
	H::Register({ .name = "RenderGraph.Releases.FrameEnd", .bound = H::Bound::Frame, .side = H::Side::Any,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl)
				return H::Count{};
			const std::scoped_lock held(impl->frameEndLock);
			return H::Count{ .items = impl->frameEndReleases.size() };
		},
		.holds = "a guest wrapper released at the frame's end behind the frame's work" });

	// ORG's deferred deletions and descriptor releases, gated by every queue's submitted work.
	H::Register({ .name = "ORG.Deletions", .bound = H::Bound::Frame, .side = H::Side::Any,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl || !impl->orgRuntime)
				return H::Count{};
			const auto pending = impl->orgRuntime->Pending();
			return H::Count{ .items = pending.objects + pending.allocations + pending.owners, .bytes = pending.allocationBytes, .oldest = pending.oldestDeletion };
		},
		.watch = true, .holds = "a GPU object, allocation or owner marked for release, waiting for its frontier (bytes: allocations only)" });
	H::Register({ .name = "ORG.DescriptorReleases", .bound = H::Bound::Frame, .side = H::Side::Any,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl || !impl->orgRuntime)
				return H::Count{};
			const auto pending = impl->orgRuntime->Pending();
			return H::Count{ .items = pending.descriptorReleases, .oldest = pending.oldestDescriptorRelease };
		},
		.watch = true, .holds = "a descriptor heap release waiting for its frontier" });
	H::Register({ .name = "ORG.UploadPages", .bound = H::Bound::Process, .side = H::Side::Any,
		.count = [] {
			const auto pages = org::Runtime::UploadPageCensus();
			return H::Count{ .items = pages.free + pages.ready + pages.open + pages.inFlight, .bytes = pages.bytes };
		},
		.limit = "trimmed to what recent frames used; free pages go when idle", .varies = "what recent frames used",
		.holds = "a mapped upload page, free, ready, open or in flight" });
	H::Register({ .name = "BasicRHI.DeferredFrees", .bound = H::Bound::Frame, .side = H::Side::Any,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl || !impl->device || !*impl->device)
				return H::Count{};
			const auto frees = impl->device->Get().DeferredFrees();
			return H::Count{ .items = frees.count, .bytes = frees.bytes[0] + frees.bytes[1], .oldest = frees.oldestEpoch };
		},
		.watch = true, .holds = "a driver free queued until the GPU is past its memory" });

#if ORG_ENABLE_GPU_LEDGER
	// ORG's GPU memory ledger mirrors every live placed or committed resource, and keeps freed ones for its checks.
	H::Register({ .name = "ORG.GpuLedger.Occupants", .bound = H::Bound::Process, .side = H::Side::Any,
		.count = [] {
			const auto* ledger = org::GpuMemoryLedger::Get();
			if (!ledger)
				return H::Count{};
			const auto census = ledger->GetCensus();
			return H::Count{ .items = census.occupants, .bytes = census.occupantBytes };
		},
		.limit = "one row per live GPU resource: goes when the resource is freed", .varies = "what the device holds",
		.holds = "the ledger's record of a live GPU resource (bytes: the resource's, not the ledger's)" });
	H::Register({ .name = "ORG.GpuLedger.Freed", .bound = H::Bound::Process, .side = H::Side::Any,
		.count = [] {
			const auto* ledger = org::GpuMemoryLedger::Get();
			return ledger ? H::Count{ .items = ledger->GetCensus().freedTracked } : H::Count{};
		},
		.limit = "the newest 8192 freed resources", .varies = "how many resources were freed recently",
		.holds = "the ledger's record of a freed GPU resource, kept so later uses of its bytes can be checked" });
#endif

	// The engine's static geometry: its pages hold the world's meshes, so at the main menu only the menu's own remain.
	H::Register({ .name = "ORG.GeometryPool.Pages", .bound = H::Bound::Process, .side = H::Side::Any,
		.count = [] {
			auto* impl = Get().impl.get();
			if (!impl || !impl->geometry)
				return H::Count{};
			const auto report = impl->geometry->MakeReport();
			return H::Count{ .items = report.pages.size(), .bytes = report.CommittedBytes() };
		},
		.limit = "a page goes with its last range", .varies = "the pool's layout: pages are not compacted", .holds = "a geometry page of the engine's static vertex and index buffers" });

	RegisterGroup<org::MemoryGroup::Default>("ORG.Memory.Default", "ORG.Memory.Default.Empty", "ORG.Memory.Default.Partial",
		"the allocator keeps a few empty blocks per pool (BasicRHI keptEmptyBlocks)");
	RegisterGroup<org::MemoryGroup::PerFrame>("ORG.Memory.PerFrame", "ORG.Memory.PerFrame.Empty", "ORG.Memory.PerFrame.Partial",
		"sized by the frames in flight");
	RegisterGroup<org::MemoryGroup::Mapped>("ORG.Memory.Mapped", "ORG.Memory.Mapped.Empty", "ORG.Memory.Mapped.Partial", "keeps no empty block");
	RegisterGroup<org::MemoryGroup::MappedLarge>("ORG.Memory.MappedLarge", "ORG.Memory.MappedLarge.Empty", "ORG.Memory.MappedLarge.Partial",
		"the allocator keeps a few empty blocks per pool (BasicRHI keptEmptyBlocks)");
	RegisterGroup<org::MemoryGroup::StaticTextures>("ORG.Memory.StaticTextures", "ORG.Memory.StaticTextures.Empty",
		"ORG.Memory.StaticTextures.Partial", "the allocator keeps a few empty blocks per pool (BasicRHI keptEmptyBlocks)");
	RegisterGroup<org::MemoryGroup::EngineTextures>("ORG.Memory.EngineTextures", "ORG.Memory.EngineTextures.Empty",
		"ORG.Memory.EngineTextures.Partial", "the allocator keeps a few empty blocks per pool (BasicRHI keptEmptyBlocks)");
	RegisterGroup<org::MemoryGroup::PinnedBuffers>("ORG.Memory.PinnedBuffers", "ORG.Memory.PinnedBuffers.Empty",
		"ORG.Memory.PinnedBuffers.Partial", "keeps no empty block");
	return true;
}

namespace
{
	[[maybe_unused]] const bool g_runtimeHolders = RenderGraphRuntime::RegisterHolders();
}
