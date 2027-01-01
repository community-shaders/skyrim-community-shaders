#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <source_location>
#include <vector>

#include "RenderGraph/BufferRef.h"
#include "Utils/Resolved.h"

struct ID3D11Buffer;

namespace org
{
	class Range;
}

namespace SceneRenderer
{
	/**
	 * @brief The game's buffers as the render graph sees them, handed out as leases. Any thread. A lease keeps the buffer and the place of its
	 * bytes. Static geometry lies in the geometry pool, which may move it: who keeps a place across frames asks MovedSince.
	 */
	struct GpuResources
	{
		struct Buffer
		{
			std::uint64_t vkBuffer = 0;  // VkBuffer or ID3D12Resource. 0 for a graph buffer
			std::uint64_t offset = 0;    // of the game's buffer within vkBuffer
			std::uint64_t size = 0;
			std::uint64_t address = 0;  // of the first byte
			RenderGraph::BufferRef ref;
		};
		struct LeasedBuffer
		{
			Buffer buffer;
			std::uint64_t contents = 0;         // names the bytes, never 0: kept when the pool moves them, new after a write
			std::shared_ptr<const void> owner;  // pins the game's buffer and its range
		};

		static bool Enabled();

		/** @brief nullopt for a buffer that cannot be described, such as one the game can map. */
		static std::optional<LeasedBuffer> Acquire(ID3D11Buffer* a_buffer, std::source_location a_where = std::source_location::current());
		/** @brief The same without a lock, for the engine's draws on the frame's thread only. Its contents numbers are its own. */
		static std::optional<LeasedBuffer> AcquireForDraw(ID3D11Buffer* a_buffer, std::source_location a_where = std::source_location::current());

		struct MeshLease
		{
			LeasedBuffer vertex, index;
		};
		/** @brief Both of a mesh's buffers. Waits only until the graph is up: a buffer that cannot be leased after that never can. */
		static Util::Resolved<MeshLease> LeaseMesh(ID3D11Buffer* a_vertex, ID3D11Buffer* a_index);

		/**
		 * @brief The contents that moved or were written since a_cursor, which starts at 0. Written ones are named by the number they had. False when
		 * the pool's log no longer reaches back that far: check everything kept.
		 */
		static bool MovedSince(std::uint64_t& a_cursor, std::vector<std::uint64_t>& a_moved);

		/** @brief For a LeasedBuffer's owner. */
		static Buffer PlaceOf(const std::shared_ptr<const void>& a_owner);
		/** @brief The same: static geometry's range, null for any other buffer. */
		static std::shared_ptr<const org::Range> RangeOf(const std::shared_ptr<const void>& a_owner);
		/** @brief The same: LeasedBuffer::contents. */
		static std::uint64_t ContentsOf(const std::shared_ptr<const void>& a_owner);

		/** @brief How many leases are out. */
		static std::uint64_t Leases();
	};
}
