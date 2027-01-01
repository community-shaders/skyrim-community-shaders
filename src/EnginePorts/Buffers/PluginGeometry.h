#pragma once

#include <d3d11.h>

#include <cstdint>
#include <memory>

namespace org
{
	class RangeItem;
}

/**
* @brief Vertex and index buffers another plugin made for a mesh and keeps writing: ones it maps, and ones it fills after making them.
* The scene draws such a buffer from a copy in the geometry pool, as it draws every mesh.
*
* A plugin's map gets ordinary memory of ours in place of the buffer's. When it unmaps, the bytes go to the plugin's buffer, for its own
* draws, and to the pool copy, through the graph's uploads. So a draw sees the mesh before a rewrite or after it, never half of one, and
* nobody waits. The pool copy is made when the scene first asks for the buffer. Most such buffers are an overlay's and get none.
*
* A buffer that is made with its contents and is never mapped has its pool copy from the start (EngineBuffers.cpp).
*/
namespace RenderGraph::Engine::Buffers::PluginGeometry
{
	/** @brief Whether a_desc is a vertex or index buffer whose bytes only the CPU sends. */
	bool Followed(const D3D11_BUFFER_DESC& a_desc);

	/** @brief A plugin made a_buffer, a followed one it can map, with a_contents (or null). Before the plugin has it. */
	void Created(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const void* a_contents);

	/** @brief A plugin's map for writing succeeded. Points a_mapped at our memory when a_resource is a followed buffer. Any thread. */
	void Mapped(ID3D11Resource* a_resource, D3D11_MAP a_type, D3D11_MAPPED_SUBRESOURCE& a_mapped);

	/** @brief The plugin is done writing a_resource, which is still mapped. Any thread. */
	void Unmapping(ID3D11Resource* a_resource);

	/** @brief A plugin updates a_size bytes at a_offset of its a_buffer, which has no pool copy. Any thread. */
	void Updated(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size);

	/** @brief The scene wants a_buffer's pool copy, made at the first call. Null when it is not followed or was never written. Any thread. */
	std::shared_ptr<org::RangeItem> Want(ID3D11Buffer* a_buffer);

	/** @brief Moves when a buffer without a pool copy gets its first contents, so that Want can succeed where it returned null. Any thread. */
	std::uint64_t FirstWrites();
}
