#pragma once

// The buffers whose place or bytes changed under a registry's imports, for every user that keeps refs across frames. Each user reads
// with a cursor of its own.

#include <ORGModuleServices/Async/KeptState.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

struct ID3D11Buffer;

namespace SceneRenderer
{
	/** @brief The log. Its registry's thread only. */
	class MovedBuffers
	{
	public:
		using Cursor = org::async::LogCursor;

		void Note(ID3D11Buffer* a_buffer) { log.Push(a_buffer); }
		/** @brief Before a frame's notes, so a user that read the frame before still reads them all. */
		void Trim() { log.Trim(kKept); }
		void Invalidate() { log.Invalidate(); }

		/**
		 * @brief The moves since a_cursor last read, sorted and each once, into a_moved. False when the log no longer reaches back
		 * that far, or on the first read: the user then checks everything it keeps.
		 */
		bool Read(Cursor& a_cursor, std::vector<ID3D11Buffer*>& a_moved) const
		{
			a_moved.clear();
			const bool reached = a_cursor.Continues(log, 0);
			if (reached) {
				const auto unread = a_cursor.Unread(log);
				a_moved.assign(unread.begin(), unread.end());
				if (a_moved.size() > 1) {
					std::sort(a_moved.begin(), a_moved.end());
					a_moved.erase(std::unique(a_moved.begin(), a_moved.end()), a_moved.end());
				}
			}
			a_cursor.Restart(0);
			a_cursor.Advance(log);
			return reached;
		}

	private:
		static constexpr std::size_t kKept = 1u << 14;
		org::async::EventLog<ID3D11Buffer*> log;
	};

	/**
	 * @brief Leases the moved buffers of a mirror's meshes again and rewrites their rows' refs. Their slots go on a_changed, the old
	 * leases on a_retired: the rows already on the GPU name the old memory until the new ones are sent. A mesh that cannot be leased
	 * again keeps what it has, which stays right, since a move only copies. Returns the meshes that changed.
	 */
	template <class Registry, class Meshes>
	std::size_t FollowMovedMeshes(Registry& a_buffers, MovedBuffers::Cursor& a_cursor, Meshes& a_meshes, std::vector<std::uint32_t>& a_changed,
		std::vector<std::shared_ptr<const void>>& a_retired)
	{
		std::vector<ID3D11Buffer*> moved;
		const bool reached = a_buffers.MovedSince(a_cursor, moved);
		if (reached && moved.empty())
			return 0;
		const auto named = [&](ID3D11Buffer* a_buffer) { return !reached || std::binary_search(moved.begin(), moved.end(), a_buffer); };
		std::size_t changed = 0;
		for (auto& [key, mesh] : a_meshes) {
			if (!mesh.resolved || (!named(mesh.source.vertexBuffer.get()) && !named(mesh.source.indexBuffer.get())))
				continue;
			auto vertex = a_buffers.Acquire(mesh.source.vertexBuffer.get());
			auto index = vertex ? a_buffers.Acquire(mesh.source.indexBuffer.get()) : std::nullopt;
			if (!vertex || !index || !vertex->buffer.ref || !index->buffer.ref || (vertex->owner == mesh.vertexOwner && index->owner == mesh.indexOwner))
				continue;
			a_retired.push_back(std::exchange(mesh.vertexOwner, std::move(vertex->owner)));
			a_retired.push_back(std::exchange(mesh.indexOwner, std::move(index->owner)));
			mesh.row.vertexRef = vertex->buffer.ref;
			mesh.row.indexRef = index->buffer.ref;
			a_changed.push_back(mesh.slot);
			++changed;
		}
		return changed;
	}
}
