#pragma once

// Which geometry slots draw each D3D11 buffer, so a buffer's move finds its slots without a scan.

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

struct ID3D11Buffer;

namespace SceneRenderer::Scene
{
	class BufferSlots
	{
	public:
		void Add(std::uint32_t a_slot, ID3D11Buffer* a_vertices, ID3D11Buffer* a_indices)
		{
			for (auto* buffer : { a_vertices, a_indices })
				if (buffer)
					Insert(slots[buffer], a_slot);
		}

		/** @brief With the buffers a_slot was added under. */
		void Remove(std::uint32_t a_slot, ID3D11Buffer* a_vertices, ID3D11Buffer* a_indices)
		{
			for (auto* buffer : { a_vertices, a_indices })
				if (const auto it = slots.find(buffer); it != slots.end() && Erase(it->second, a_slot))
					slots.erase(it);
		}

		/** @brief The slots that draw any of a_buffers, sorted and each once, into a_out. */
		void Under(std::span<ID3D11Buffer* const> a_buffers, std::vector<std::uint32_t>& a_out) const
		{
			a_out.clear();
			for (auto* buffer : a_buffers)
				if (const auto it = slots.find(buffer); it != slots.end()) {
					a_out.push_back(it->second.first);
					a_out.insert(a_out.end(), it->second.more.begin(), it->second.more.end());
				}
			std::sort(a_out.begin(), a_out.end());
			a_out.erase(std::unique(a_out.begin(), a_out.end()), a_out.end());
		}

		void Clear() { slots.clear(); }

	private:
		// Nearly every buffer has one slot, so the first needs no allocation. The ranges of one index buffer are the exception.
		struct Slots
		{
			std::uint32_t first = kNone;
			std::vector<std::uint32_t> more;
		};
		static constexpr std::uint32_t kNone = ~0u;

		static void Insert(Slots& a_slots, std::uint32_t a_slot)
		{
			if (a_slots.first == kNone)
				a_slots.first = a_slot;
			else
				a_slots.more.push_back(a_slot);
		}
		/** @brief True when none is left. */
		static bool Erase(Slots& a_slots, std::uint32_t a_slot)
		{
			if (a_slots.first == a_slot) {
				if (a_slots.more.empty())
					return true;
				a_slots.first = a_slots.more.back();
				a_slots.more.pop_back();
			} else if (const auto it = std::find(a_slots.more.begin(), a_slots.more.end(), a_slot); it != a_slots.more.end()) {
				*it = a_slots.more.back();
				a_slots.more.pop_back();
			}
			return false;
		}

		ankerl::unordered_dense::map<ID3D11Buffer*, Slots> slots;
	};

	/**
	 * @brief Leases the buffers of a_slots again and writes their new place into the slots' records and imports. The old leases go to
	 * a_retire, since publications still out name the old place. a_moved(slot) is called for each slot written.
	 */
	template <class Registry, class Records, class Imports, class Retire, class Moved>
	void FollowMovedSlots(Registry& a_buffers, std::span<const std::uint32_t> a_slots, Records& a_records, Imports& a_imports, Retire&& a_retire, Moved&& a_moved)
	{
		for (const std::uint32_t slot : a_slots) {
			auto& record = a_records[slot];
			auto& import = a_imports[slot];
			if (!record.vertexAddress || !import.vertexOwner || !import.indexOwner)
				continue;  // the next walk resolves it
			auto vertex = a_buffers.Acquire(record.vertexBuffer);
			auto index = vertex ? a_buffers.Acquire(record.indexBuffer) : std::nullopt;
			// Without new leases the old ones stay. A move only copies, so the old place keeps the right contents, at the cost of its memory.
			if (!vertex || !index || !vertex->buffer.ref || !index->buffer.ref)
				continue;
			if (vertex->generation == import.vertexGeneration && index->generation == import.indexGeneration)
				continue;
			record.vertexAddress = vertex->buffer.address;
			record.vertexRef = vertex->buffer.ref;
			record.vertexBytes = vertex->buffer.size;
			record.indexAddress = index->buffer.address;
			record.indexRef = index->buffer.ref;
			record.indexBytes = index->buffer.size;
			record.indexContents = index->contents;  // the same after a move, so the index pool copies only after a write
			a_retire(std::exchange(import.vertexOwner, std::move(vertex->owner)));
			a_retire(std::exchange(import.indexOwner, std::move(index->owner)));
			import.vertexGeneration = vertex->generation;
			import.indexGeneration = index->generation;
			a_moved(slot);
		}
	}
}
