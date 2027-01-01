#pragma once

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <span>

/**
* @brief The constants of the ORG passes that stand in for the engine's draws, and the engine's own constant buffers.
*
* A pass copies its rows into a region of the frame arena and reads them from there. The regions are freed after Present, so a kept
* recording must read a location from its own latch instead of baking it in. Uploads and the frame end are the render owner's.
*
* The engine's pool buffers (the 146 that CreateConstantBufferPools makes) are answered from CS memory: a Map of one never
* reaches the native context, and their D3D11 buffers are never written.
*/
namespace RenderGraph::Engine::Constants
{
	/** @brief A ByteAddressBuffer at a byte offset. Valid until the frame's end. */
	struct Location
	{
		std::uint32_t srvIndex = 0;
		std::uint32_t offset = 0;
		std::uint32_t size = 0;
		std::uint32_t constantView = 0;  // the heap index of a constant buffer view of the same bytes

		explicit operator bool() const { return size != 0; }
	};

	bool Active();

	/** @brief Copies a_bytes into the frame's upload memory, padded to whole rows (at most 64 KiB). Empty when inactive. Render owner. */
	Location Upload(std::span<const std::byte> a_bytes);

	/** @brief The engine's Map of one of its pool buffers. False for any other resource. The thread that drives the engine's context. */
	bool MapPool(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, D3D11_MAPPED_SUBRESOURCE* a_out);

	/** @brief False when MapPool did not answer the map. */
	bool UnmapPool(ID3D11Resource* a_resource, UINT a_subresource);

	/** @brief After Present, on the presenting thread. */
	void EndFrame();
}
