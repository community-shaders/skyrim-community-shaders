#include "SceneRenderer/Gpu/GpuResources.h"
#include "Snapshot/Holders.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/RangePool.h>

#include <ankerl/unordered_dense.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace SceneRenderer
{
	namespace
	{
		std::atomic<std::uint64_t> g_leases{ 0 };

		// A lease's owner. Its last release ends the import.
		struct Held
		{
			// The reference the description was taken under, so the address cannot be reused while the lease lives.
			winrt::com_ptr<ID3D11Buffer> reference;
			GpuResources::Buffer place;
			std::uint64_t contents = 0;
			std::shared_ptr<const org::Range> range;  // static geometry's
			std::shared_ptr<const void> refKeep;

			Held() { g_leases.fetch_add(1, std::memory_order_relaxed); }
			~Held() { g_leases.fetch_sub(1, std::memory_order_relaxed); }
			Held(const Held&) = delete;
			Held& operator=(const Held&) = delete;
		};

		GpuResources::LeasedBuffer LeaseOf(std::shared_ptr<const Held> a_held)
		{
			return { a_held->place, a_held->contents, std::move(a_held) };
		}

		struct NoLock
		{
			void lock() {}
			void unlock() {}
		};

		/**
		 * @brief The buffers outside the geometry pool that are leased now. All leases on one share its import, and so its contents number. The
		 * frame's draws have a set of their own, so that they take no lock.
		 */
		template <class Lock>
		class ImportedBuffers
		{
		public:
			std::shared_ptr<const Held> Find(ID3D11Buffer* a_buffer)
			{
				const std::scoped_lock guard(lock);
				const auto it = held.find(a_buffer);
				return it != held.end() ? it->second.lock() : nullptr;
			}
			/** @brief a_held, or what another thread imported meanwhile. */
			std::shared_ptr<const Held> Add(std::shared_ptr<Held> a_held)
			{
				const std::scoped_lock guard(lock);
				auto& known = held[a_held->reference.get()];
				if (auto other = known.lock())
					return other;
				a_held->contents = ++numbers | kOutsidePool;
				known = a_held;
				if (held.size() >= pruneAt) {
					std::erase_if(held, [](const auto& a_entry) { return a_entry.second.expired(); });
					pruneAt = std::max<std::size_t>(64, 2 * held.size());
				}
				return a_held;
			}

		private:
			// Apart from the geometry pool's numbers.
			static constexpr std::uint64_t kOutsidePool = 1ull << 63;

			Lock lock;
			ankerl::unordered_dense::map<ID3D11Buffer*, std::weak_ptr<const Held>> held;
			std::size_t pruneAt = 64;
			std::uint64_t numbers = 0;
		};
		template <class Lock>
		ImportedBuffers<Lock>& Imported()
		{
			static auto* imports = new ImportedBuffers<Lock>();  // never destroyed: a lease may be taken while the process ends
			return *imports;
		}
	}

	bool GpuResources::Enabled() { return RenderGraphRuntime::Get().IsActive(); }

	namespace
	{
		template <class Lock>
		std::optional<GpuResources::LeasedBuffer> AcquireWith(ID3D11Buffer* a_buffer, std::source_location a_where)
		{
			if (!a_buffer)
				return std::nullopt;
			if (auto direct = RenderGraph::Engine::Buffers::Resolve(a_buffer)) {
				if (!direct->address)
					return std::nullopt;
				auto held = std::make_shared<Held>();
				held->reference.copy_from(a_buffer);
				held->contents = direct->contents;
				held->range = std::move(direct->range);
				held->place = { 0, 0, held->range->Size(), direct->address, direct->ref };
				auto lease = LeaseOf(std::move(held));
				lease.buffer.size = direct->size;
				return lease;
			}
			// Not for the engine's buffers on the graph, which would report ring chunks as undeclared.
			if (RenderGraph::UndeclaredAccess::On())
				RenderGraph::UndeclaredAccess::NoteBuffer(a_buffer, "GpuResources::Acquire", a_where);
			if (auto known = Imported<Lock>().Find(a_buffer))
				return LeaseOf(std::move(known));

			auto held = std::make_shared<Held>();
			held->reference.copy_from(a_buffer);
			NativeResourceInfo info{};
			if (!::RenderGraph::Engine::Native::DescribeResource(a_buffer, info) || info.kind != NativeResourceKind::Buffer || !info.buffer.address)
				return std::nullopt;
			held->place = { info.buffer.buffer, info.buffer.offset, info.buffer.size, info.buffer.address };
			if (auto* host = RenderGraphRuntime::Get().Host())
				held->place.ref = RenderGraph::ImportBufferRef(org::host::Device(*host), held->place.vkBuffer, held->place.offset, held->place.size, held->place.address, held->refKeep);
			return LeaseOf(Imported<Lock>().Add(std::move(held)));
		}
	}

	std::optional<GpuResources::LeasedBuffer> GpuResources::Acquire(ID3D11Buffer* a_buffer, std::source_location a_where)
	{
		return AcquireWith<std::mutex>(a_buffer, a_where);
	}

	std::optional<GpuResources::LeasedBuffer> GpuResources::AcquireForDraw(ID3D11Buffer* a_buffer, std::source_location a_where)
	{
		return AcquireWith<NoLock>(a_buffer, a_where);
	}

	Util::Resolved<GpuResources::MeshLease> GpuResources::LeaseMesh(ID3D11Buffer* a_vertex, ID3D11Buffer* a_index)
	{
		using Result = Util::Resolved<MeshLease>;
		if (!a_vertex || !a_index)
			return Result::Empty();
		if (!Enabled())
			return Result::Pending(Util::Wake::ContextPublished, "the render graph is not up yet");
		auto vertex = Acquire(a_vertex);
		if (!vertex)
			return Result::Never("its vertex buffer cannot be imported");
		auto index = Acquire(a_index);
		if (!index)
			return Result::Never("its index buffer cannot be imported");
		if (!vertex->buffer.ref || !index->buffer.ref)
			return Result::Never("a buffer of it has no view");
		return Result::Ready({ std::move(*vertex), std::move(*index) });
	}

	bool GpuResources::MovedSince(std::uint64_t& a_cursor, std::vector<std::uint64_t>& a_moved)
	{
		a_moved.clear();
		const auto* pool = RenderGraphRuntime::Get().GeometryPool();
		return !pool || pool->ReadMoves(a_cursor, [&](const org::RangeMoves& a_moves) { a_moved.insert(a_moved.end(), a_moves.contents.begin(), a_moves.contents.end()); });
	}

	GpuResources::Buffer GpuResources::PlaceOf(const std::shared_ptr<const void>& a_owner)
	{
		return a_owner ? static_cast<const Held*>(a_owner.get())->place : Buffer{};
	}

	std::shared_ptr<const org::Range> GpuResources::RangeOf(const std::shared_ptr<const void>& a_owner)
	{
		return a_owner ? static_cast<const Held*>(a_owner.get())->range : nullptr;
	}

	std::uint64_t GpuResources::ContentsOf(const std::shared_ptr<const void>& a_owner)
	{
		return a_owner ? static_cast<const Held*>(a_owner.get())->contents : 0;
	}

	std::uint64_t GpuResources::Leases() { return g_leases.load(std::memory_order_relaxed); }

	namespace
	{
		// A geometry the mirror still records keeps its buffers' leases across a world's end.
		[[maybe_unused]] const bool g_leaseHolders = Snapshot::Holders::Register({ .name = "DCLF.GpuResources.Leases", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Any, .count = [] { return Snapshot::Holders::Count{ .items = GpuResources::Leases() }; }, .holds = "a lease on an engine D3D11 buffer (its com_ptr)" });
	}
}
