#pragma once

#include "RenderGraph/BufferRef.h"

#include <cstdint>
#include <memory>
#include <optional>

struct ID3D11Buffer;
struct ID3D11Device;

namespace org
{
	class Range;
	class RenderPassBuilder;
}

/**
* @brief The engine's vertex and index buffers as ORG buffers, in graph mode (Engine::GraphMode).
*
* Static geometry buffers, from the engine's eight VB/IB creators, are objects in the runtime's range pool
* (RenderGraphRuntime::GeometryPool), and the engine's fields get D3D11 buffers that stand for them. The D3D11 buffer holds the
* object. Who reads the bytes holds the range Resolve gives.
* Another plugin's own static vertex or index buffer gets a copy in the pool, so a mesh that plugin gave its buffer to can be drawn.
* The dynamic ring is an ORG upload ring of persistently mapped chunks. A full chunk is retired through ReleaseAfterD3D11
* instead of the engine's event query, so nothing spins. Each chunk is a version of one late-bound buffer, and every pass
* that reads the ring declares it. Buffers made before the graph runs stay D3D11. A failure once it runs is fatal.
*/
namespace RenderGraph::Engine::Buffers
{
	void InstallGameHooks();

	/** @brief After InitD3D. Detours the device's CreateBuffer when requested. */
	void InstallDeviceHooks(ID3D11Device* a_device);

	/** @brief After Present, on the presenting thread. Releases the ended frame's full ring chunks. */
	void EndFrame();

	struct Direct
	{
		std::uint64_t size = 0;
		std::uint64_t address = 0;   // 0 without a graph host
		BufferRef ref;               // null without a graph host
		// For static geometry. contents names the bytes wherever they lie, and the ref and address are right as long as range is held.
		std::uint64_t contents = 0;
		std::shared_ptr<const org::Range> range;
	};

	/** @brief Direct::contents of a static geometry buffer, 0 for any other. a_buffer must stay alive during the call. Any thread. */
	std::uint64_t ContentsOf(ID3D11Buffer* a_buffer);

	/** @brief Nullopt for a plain D3D11 buffer or outside graph mode. a_buffer must stay alive during the call. Any thread. */
	std::optional<Direct> Resolve(ID3D11Buffer* a_buffer);

	/**
	* @brief Any thread. Writes a_size bytes at a_offset of a static geometry buffer, as another plugin's UpdateSubresource asks (a body
	* morph uploaded straight to the GPU). The bytes are staged now and reach the object's current range in the next graph submission's
	* upload pass, before any draw of it. The object gets a new contents number once the GPU has them, so what was made from its bytes is
	* made again. False when a_buffer is not a geometry pool object or the write falls outside it.
	*/
	bool WriteGeometry(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size);

	/**
	* @brief A static vertex or index buffer of CS's own in the geometry pool, as the engine's are. Any thread: the bytes are staged now,
	* and the next graph submission copies them before its own work. Null while the graph has no pool.
	*/
	winrt::com_ptr<ID3D11Buffer> CreateOwnGeometry(bool a_index, const void* a_data, std::uint32_t a_bytes);

	/** @brief Like Resolve, without making a ref. Any thread. */
	bool Owns(ID3D11Buffer* a_buffer);

	/** @brief Every pass that reads a ring ref from Resolve must call this at build. */
	void DeclareRingRead(org::RenderPassBuilder& a_builder);

	struct Stats
	{
		std::uint64_t created = 0, createdBytes = 0;
		std::uint64_t fallbacks = 0;
		std::uint32_t ringChunks = 0;
		bool ringActive = false;
	};
	Stats GetStats();
}
