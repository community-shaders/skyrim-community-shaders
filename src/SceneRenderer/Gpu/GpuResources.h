#pragma once

#include <optional>
#include <span>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <source_location>
#include <vector>

#include <winrt/base.h>

#include "SceneRenderer/Gpu/MovedBuffers.h"
#include "RenderGraph/BufferRef.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Utils/Resolved.h"

struct DxvkOrgInteropTrackedResource;

namespace org
{
	class Range;
}

namespace RenderGraph::Engine::Buffers
{
	struct Direct;
}

namespace SceneRenderer
{
	/**
	 * @brief The game's D3D11 buffers as the render graph sees them.
	 *
	 * A buffer is described once through DXVK, which makes it stable, and handed out as a lease that holds a reference on it.
	 * An entry lives exactly as long as some lease does. Buffers the game can map cannot be made stable and are not remembered.
	 *
	 * There is one instance per thread domain, and each is its maps' only user, so there is no lock. Scene() is the scene pass's
	 * thread and Frame() is the render thread. Leases may be released on any thread.
	 *
	 * Each description is taken under a reference on the buffer, because the key is the game's pointer and a successor may reuse it.
	 * With pinless imports DXVK may move a buffer. Each import is registered with Relocation::DxvkSource, which hands the lease's owner
	 * the old storage and tells the instance. The entry goes at the next BeginFrame, and the next Acquire imports the new storage.
	 * The engine's static geometry lies in the geometry pool instead. Its lease holds the range the bytes lie in, and BeginFrame reads
	 * from the pool which objects have another range or other bytes now.
	 */
	class GpuResources
	{
	public:
		struct Buffer
		{
			std::uint64_t vkBuffer = 0;  // VkBuffer or ID3D12Resource; 0 for a buffer of the graph's, whose ref is made from it
			std::uint64_t offset = 0;  // offset of the D3D11 buffer within vkBuffer
			std::uint64_t size = 0;
			std::uint64_t address = 0;   // device address of the first byte
			RenderGraph::BufferRef ref;  // null if none
		};
		struct LeasedBuffer
		{
			Buffer buffer;
			std::uint64_t generation = 0;  // unique on successful import, including pointer reuse
			std::uint64_t contents = 0;  // names the bytes: the same after the pool moves them, another after a write. Unique as generation is
			std::shared_ptr<const void> owner;  // pins the D3D11 buffer and its range, and keeps the entry
		};

		/** @brief Totals since the instance started. */
		struct Stats
		{
			std::uint32_t cached = 0;
			std::uint32_t rejected = 0;
			std::uint64_t resolvedTotal = 0;
			std::uint64_t prefetchBatches = 0, prefetched = 0;
			double resolveMsTotal = 0.0;
			double resolveMsMax = 0.0;
			// Prefetched descriptions taken by Acquire, and those whose buffer the game had released by then.
			std::uint64_t prefetchTaken = 0, prefetchReleased = 0;
			// Prefetch batches the owner ran itself or waited for, and the time it waited.
			std::uint64_t prefetchRunByOwner = 0, prefetchWaited = 0;
			double prefetchWaitMs = 0.0;
			// Entries a move superseded, and of those, imports a move superseded before they registered.
			std::uint64_t relocated = 0, supersededAtImport = 0;
		};

		/** @brief The scene work's instance, used on the pass's thread. */
		static GpuResources& Scene();
		/** @brief The render thread's instance, for tree LOD meshes. */
		static GpuResources& Frame();

		/** @brief Any thread. Whether resolution is possible, which needs the render graph on DXVK's device. */
		bool Enabled() const;

		/** @brief A lease on the buffer's Vulkan view, resolving it if needed. nullopt if it cannot be made stable. */
		std::optional<LeasedBuffer> Acquire(ID3D11Buffer* a_buffer, std::source_location a_where = std::source_location::current());

		struct MeshLease
		{
			LeasedBuffer vertex, index;
		};
		/**
		 * @brief Leases on both of a mesh's buffers, with refs a shader can read. Only the start waits, for the graph to come up.
		 * A buffer that cannot be leased after that never can: the game's static buffers do not change what they are.
		 */
		Util::Resolved<MeshLease> LeaseMesh(ID3D11Buffer* a_vertex, ID3D11Buffer* a_index);
		/**
		 * @brief Describes many buffers in one sync with DXVK's worker, on the preparation pool. Returns at once and Acquire finishes it.
		 * Results are kept through the next BeginFrame. Repeats and buffers already held cost nothing.
		 */
		void Prefetch(std::span<ID3D11Buffer* const> a_buffers);

		/** @brief Call before leases are taken. Drops prefetched descriptions and removes entries whose last lease went. */
		void BeginFrame();

		/**
		 * @brief The owner's thread, after BeginFrame. The buffers moved or written since a_cursor last read, for users that keep refs, or
		 * something made from the bytes, across frames to acquire again. False: the log no longer reaches back that far, so the user checks everything it keeps.
		 */
		bool MovedSince(MovedBuffers::Cursor& a_cursor, std::vector<ID3D11Buffer*>& a_moved) const { return moves.Read(a_cursor, a_moved); }

		/** @brief The memory a lease keeps. a_owner must be a LeasedBuffer's. Any thread. */
		static Buffer PlaceOf(const std::shared_ptr<const void>& a_owner);
		/** @brief Static geometry: the pool's range a lease keeps. Null for any other buffer. a_owner must be a LeasedBuffer's. Any thread. */
		static std::shared_ptr<const org::Range> RangeOf(const std::shared_ptr<const void>& a_owner);
		/** @brief The lease's LeasedBuffer::contents. a_owner must be a LeasedBuffer's. Any thread. */
		static std::uint64_t ContentsOf(const std::shared_ptr<const void>& a_owner);

		/** @brief Any thread. The counters as the owner last wrote them. */
		Stats GetStats() const;

		/** @brief The owner's thread. Releases everything. */
		void Clear();

	private:
		// A lease's owner. Its last release ends the import, then lets the old storages go (its registration holds them).
		struct Held
		{
			winrt::com_ptr<ID3D11Buffer> reference;
			Buffer place;
			std::shared_ptr<const org::Range> range;  // static geometry's
			std::uint64_t contents = 0;               // LeasedBuffer::contents
			bool tracked = false;
			std::shared_ptr<const void> refKeep;
			std::shared_ptr<const void> registration;
			~Held();
		};
		struct Entry
		{
			Buffer buffer;
			std::uint64_t generation = 0;
			std::uint64_t contents = 0;
			std::weak_ptr<Held> owner;
			bool graphMade = false;  // one of the engine's buffers on the graph, whose passes are checked where its ref is made
		};
		// Keys whose last lease went, pushed by whichever thread released it and drained by BeginFrame.
		using Released = RenderGraph::Frame::EventQueue<ID3D11Buffer*, 1024>;
		// Imports a move superseded, pushed on the committing thread and drained by BeginFrame. The generation tells a new import at
		// the same key apart.
		struct MovedImport
		{
			ID3D11Buffer* buffer = nullptr;
			std::uint64_t generation = 0;
		};
		using Moved = RenderGraph::Frame::EventQueue<MovedImport, 1024>;
		// Written by the owner alone with relaxed load and store, read by any thread.
		struct Counters
		{
			std::atomic<std::uint32_t> cached{ 0 }, rejected{ 0 };
			std::atomic<std::uint64_t> resolvedTotal{ 0 }, prefetchBatches{ 0 }, prefetched{ 0 }, prefetchTaken{ 0 }, prefetchReleased{ 0 };
			std::atomic<std::uint64_t> prefetchRunByOwner{ 0 }, prefetchWaited{ 0 };
			std::atomic<std::uint64_t> relocated{ 0 }, supersededAtImport{ 0 };
			std::atomic<double> resolveMsTotal{ 0.0 }, resolveMsMax{ 0.0 }, prefetchWaitMs{ 0.0 };
		};

		/** @brief A new entry for a resolved buffer, held by a_reference, and its first lease. */
		LeasedBuffer Insert(ID3D11Buffer* a_buffer, winrt::com_ptr<ID3D11Buffer> a_reference, const Buffer& a_resolved,
			const DxvkOrgInteropTrackedResource* a_tracked, RenderGraph::Engine::Buffers::Direct* a_direct = nullptr);
		/** @brief Called by BeginFrame. Each superseded entry goes. Its leases still read the old storage, which their owner holds. */
		void TakeMoved();
		/** @brief TakeMoved's, for static geometry. */
		void TakeRangeMoves();
		using Entries = ankerl::unordered_dense::map<ID3D11Buffer*, Entry>;
		void Erase(Entries::iterator a_entry);
		void NoteResolve(double a_ms, std::uint64_t a_buffers);
		Entries entries;
		// The static geometry among the entries, by contents, as the pool names what it moved.
		ankerl::unordered_dense::map<std::uint64_t, ID3D11Buffer*> geometry;
		std::uint64_t rangeMoves = 0;  // what of the pool's moves was read
		struct Batch;
		/** @brief The owner's thread. Runs the batch itself if no worker took it, otherwise waits for it. */
		void Finish(Batch& a_batch);
		// Kept until the BeginFrame after next, so the current pass and the one before can use them.
		struct Prefetched
		{
			std::shared_ptr<Batch> batch;
			std::uint32_t index = 0;
		};
		ankerl::unordered_dense::map<ID3D11Buffer*, Prefetched> prefetched, prefetchedBefore;
		std::shared_ptr<Released> released = std::make_shared<Released>();
		std::shared_ptr<Moved> moved = std::make_shared<Moved>();
		MovedBuffers moves;
		Counters counters;
	};
}
