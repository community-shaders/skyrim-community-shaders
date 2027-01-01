#pragma once

// What the render thread's mirrors of engine instances (grass, tree LOD) share: table slots that are marked when they change, and the meshes
// the instances draw, with leases on their buffers. One thread only. The buffers are GpuResources, or a test's.

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace SceneRenderer
{
	/** @brief Slots of a table, reused when free, and those whose rows changed since the last Take, each once. */
	class MarkedSlots
	{
	public:
		/** @brief Not marked. A slot past the ones there were is the old Size(). */
		std::uint32_t Acquire()
		{
			if (!free.empty()) {
				const std::uint32_t slot = free.back();
				free.pop_back();
				return slot;
			}
			marked.push_back(0);
			return Size() - 1;
		}
		/** @brief Marks it, so that its row is cleared. */
		void Release(std::uint32_t a_slot)
		{
			free.push_back(a_slot);
			Mark(a_slot);
		}
		void Mark(std::uint32_t a_slot)
		{
			if (a_slot < Size() && !std::exchange(marked[a_slot], std::uint8_t(1)))
				changed.push_back(a_slot);
		}
		void MarkAll()
		{
			for (std::uint32_t slot = 0; slot < Size(); ++slot)
				Mark(slot);
		}
		/** @brief Appends the marked slots to a_out. */
		void Take(std::vector<std::uint32_t>& a_out)
		{
			for (const std::uint32_t slot : changed)
				marked[slot] = 0;
			a_out.insert(a_out.end(), changed.begin(), changed.end());
			changed.clear();
		}
		/** @brief The high-water mark. */
		std::uint32_t Size() const { return static_cast<std::uint32_t>(marked.size()); }
		bool HasFree() const { return !free.empty(); }

	private:
		std::vector<std::uint32_t> free, changed;
		std::vector<std::uint8_t> marked;
	};

	/** @brief Source has key, vertexBuffer and indexBuffer, held. Row has vertexRef and indexRef. */
	template <class Source, class Row>
	struct LeasedMesh
	{
		std::uint32_t slot = 0;
		std::uint32_t users = 0;
		Source source;
		Row row;
		std::shared_ptr<const void> vertexOwner, indexOwner;  // the leases
		std::uint64_t vertexContents = 0, indexContents = 0;  // the leases'
		bool resolved = false, failed = false;
	};

	/** @brief Mesh is a LeasedMesh, or derives from one. */
	template <class Mesh>
	class LeasedMeshes
	{
	public:
		/** @brief Counts a user of a_source's mesh, and calls a_made(mesh) for a new one. Returns its key, null without one. */
		template <class Source, class Made = std::identity>
		const void* Add(Source&& a_source, Made&& a_made = {})
		{
			if (!a_source.key)
				return nullptr;
			auto [it, inserted] = meshes.try_emplace(a_source.key);
			auto& mesh = it->second;
			if (inserted) {
				mesh.slot = slots.Acquire();
				keys.resize(slots.Size());
				keys[mesh.slot] = a_source.key;
				mesh.source = std::forward<Source>(a_source);
				(void)a_made(mesh);
				slots.Mark(mesh.slot);
			}
			++mesh.users;
			return it->first;
		}

		/** @brief Takes a user away. The mesh when it was the last one, without its leases, which wait in TakeRetired. */
		std::optional<Mesh> Remove(const void* a_key)
		{
			const auto it = a_key ? meshes.find(a_key) : meshes.end();
			if (it == meshes.end() || --it->second.users)
				return std::nullopt;
			auto mesh = std::move(it->second);
			meshes.erase(it);
			// The leases must outlive the frames in flight.
			for (auto* owner : { &mesh.vertexOwner, &mesh.indexOwner })
				if (*owner)
					retired.push_back(std::exchange(*owner, nullptr));
			keys[mesh.slot] = nullptr;
			slots.Release(mesh.slot);
			return mesh;
		}

		/** @brief Null when there is none. */
		const Mesh* Find(const void* a_key) const
		{
			const auto it = a_key ? meshes.find(a_key) : meshes.end();
			return it != meshes.end() ? &it->second : nullptr;
		}
		/** @brief Null when the slot is free. */
		const Mesh* In(std::uint32_t a_slot) const { return Find(a_slot < keys.size() ? keys[a_slot] : nullptr); }
		const auto& All() const { return meshes; }
		std::uint32_t Slots() const { return slots.Size(); }

		void MarkAll() { slots.MarkAll(); }

		/**
		 * @brief Leases the moved buffers again and rewrites their rows' refs. The old leases retire, since the rows on the GPU name the old memory
		 * until the new ones are sent. A mesh that cannot be leased again keeps what it has. Returns the meshes that changed.
		 */
		template <class Buffers>
		std::size_t FollowMoves(Buffers&& a_buffers)
		{
			std::vector<std::uint64_t> moved;
			const bool reached = a_buffers.MovedSince(moves, moved);
			if (reached && moved.empty())
				return 0;
			std::ranges::sort(moved);
			const auto named = [&](std::uint64_t a_contents) { return !reached || std::ranges::binary_search(moved, a_contents); };
			std::size_t changed = 0;
			for (auto& [key, mesh] : meshes) {
				if (!mesh.resolved || (!named(mesh.vertexContents) && !named(mesh.indexContents)))
					continue;
				auto vertex = a_buffers.Acquire(mesh.source.vertexBuffer.get());
				auto index = vertex ? a_buffers.Acquire(mesh.source.indexBuffer.get()) : std::nullopt;
				if (!vertex || !index || !vertex->buffer.ref || !index->buffer.ref)
					continue;
				// Leased after the move or the write. Two places never have the same ref while the old one is leased.
				if (vertex->contents == mesh.vertexContents && index->contents == mesh.indexContents && vertex->buffer.ref == mesh.row.vertexRef &&
					index->buffer.ref == mesh.row.indexRef)
					continue;
				retired.push_back(std::exchange(mesh.vertexOwner, std::move(vertex->owner)));
				retired.push_back(std::exchange(mesh.indexOwner, std::move(index->owner)));
				mesh.row.vertexRef = vertex->buffer.ref;
				mesh.row.indexRef = index->buffer.ref;
				mesh.vertexContents = vertex->contents;
				mesh.indexContents = index->contents;
				slots.Mark(mesh.slot);
				++changed;
			}
			return changed;
		}

		/**
		 * @brief Appends the marked slots to a_changed, and leases their meshes that have no lease yet. One that must wait stays marked, and its row
		 * is still sent, because the one on the GPU can be the slot's last mesh's. a_fill(mesh) fills a leased mesh's row beside its refs. False: the
		 * mesh gets no lease, and a_fill set failed. a_refused(mesh, why) hears of one that can never be leased.
		 * Returns whether a mesh became resolved or failed.
		 */
		template <class Buffers, class Fill, class Refused>
		bool Settle(Buffers&& a_buffers, std::vector<std::uint32_t>& a_changed, Fill&& a_fill, Refused&& a_refused)
		{
			const std::size_t first = a_changed.size();
			slots.Take(a_changed);
			bool settled = false;
			for (std::size_t i = first; i < a_changed.size(); ++i) {
				const auto it = keys[a_changed[i]] ? meshes.find(keys[a_changed[i]]) : meshes.end();
				if (it == meshes.end() || it->second.resolved || it->second.failed)
					continue;
				auto& mesh = it->second;
				typename std::remove_cvref_t<Buffers>::MeshLease lease;
				const auto outcome = a_buffers.LeaseMesh(mesh.source.vertexBuffer.get(), mesh.source.indexBuffer.get()).Take(lease);
				if (outcome.Waits()) {
					slots.Mark(mesh.slot);
					continue;
				}
				if (!outcome.Ready()) {
					mesh.failed = true;
					a_refused(mesh, outcome.why);
				} else if (a_fill(mesh)) {
					mesh.row.vertexRef = lease.vertex.buffer.ref;
					mesh.row.indexRef = lease.index.buffer.ref;
					mesh.vertexContents = lease.vertex.contents;
					mesh.indexContents = lease.index.contents;
					mesh.vertexOwner = std::move(lease.vertex.owner);
					mesh.indexOwner = std::move(lease.index.owner);
					mesh.resolved = true;
				}
				settled |= mesh.resolved || mesh.failed;
			}
			return settled;
		}

		/** @brief Leases no row names any more. The next execution holds them until it retires. */
		std::vector<std::shared_ptr<const void>> TakeRetired() { return std::exchange(retired, {}); }
		std::size_t RetiredCount() const { return retired.size(); }

	private:
		ankerl::unordered_dense::map<const void*, Mesh> meshes;
		std::vector<const void*> keys;  // by slot, null when free
		MarkedSlots slots;
		std::vector<std::shared_ptr<const void>> retired;
		std::uint64_t moves = 0;  // MovedSince's cursor
	};
}
