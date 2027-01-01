#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace SceneRenderer::Api
{
	std::uint32_t FrameRowSetProducer::TextureTransformBuffer() const { return globals ? globals->material.vanilla.textureTransformBuffer : 0u; }
}

namespace SceneRenderer::Extensions
{
	std::uint32_t FrameRowSetIndex(Api::FrameRowSetId a_pool) { return FrameValues::Get().RowSetIndex(a_pool); }

	void PostFrameRowSetRows(std::vector<std::uint32_t>& a_out)
	{
		const auto pools = RegisteredRowSets();
		a_out.assign(pools.size(), 0u);
		for (std::size_t i = 0; i < pools.size(); ++i)
			if (pools[i].postRows)
				a_out[i] = pools[i].postRows();
	}

	namespace
	{
		/** @brief By registration. The row sets are all registered before the first frame. */
		std::span<std::atomic<std::uint32_t>> RowSetRooms()
		{
			static std::vector<std::atomic<std::uint32_t>> rooms(RegisteredRowSets().size());
			return rooms;
		}
	}

	void AdoptFrameRowSetRows(std::span<const std::uint32_t> a_rows)
	{
		const auto rooms = RowSetRooms();
		for (std::size_t i = 0; i < rooms.size() && i < a_rows.size(); ++i)
			rooms[i].store(a_rows[i], std::memory_order_release);
	}

	std::uint32_t FrameRowSetRoom(Api::FrameRowSetId a_pool)
	{
		const auto rooms = RowSetRooms();
		return a_pool.index < rooms.size() ? rooms[a_pool.index].load(std::memory_order_acquire) : 0u;
	}
}
