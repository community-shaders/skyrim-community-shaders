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
}

/**
* @brief The engine's vertex and index buffers as ORG buffers.
*
* Static geometry from the engine's eight VB/IB creators lives in the runtime's range pool, and the engine's fields get D3D11 buffers that
* hold the pool's objects. Who reads the bytes holds the range Resolve gives. Another plugin's own vertex or index buffer gets a copy in
* the pool, so a mesh it is given to can be drawn (PluginGeometry.h).
* Buffers made before the graph runs stay D3D11, as does the ring the engine draws dynamic shapes from. A failure once the graph runs is
* fatal.
*/
namespace RenderGraph::Engine::Buffers
{
	void InstallGameHooks();

	/** @brief A TriShape that a plugin's own code (a_caller) releases. On its thread, before the release: the mesh is still alive. */
	using PluginReleaseHandler = void (*)(const void* a_triShape, const void* a_caller);
	/** @brief Any thread. The game's own releases and CS's don't reach it. */
	void SetPluginReleaseHandler(PluginReleaseHandler a_handler);

	/** @brief After InitD3D. */
	void InstallDeviceHooks(ID3D11Device* a_device);

	/** @brief What a static geometry buffer was made with. A capture checks the GPU's bytes against it. */
	struct Origin
	{
		std::uint64_t checksum = 0;  // of the bytes the engine gave
		std::uint32_t bytes = 0;     // of them: a range is rounded up
		std::uint32_t frame = 0;     // when it was made
		std::uintptr_t maker = 0;    // the code that asked for it: the caller of the engine's creator, or of the device
	};
	std::uint64_t Checksum(const void* a_data, std::size_t a_bytes);
	/** @brief Of static geometry's range, and valid as long as that. org::Range::Origin tells how often it was moved, and whether a plugin wrote into it. */
	const Origin* OriginOf(const org::Range* a_range);

	struct Direct
	{
		std::uint64_t size = 0;
		// contents names the bytes wherever they lie. The ref and address are right as long as range is held.
		std::uint64_t address = 0;
		BufferRef ref;
		std::uint64_t contents = 0;
		std::shared_ptr<const org::Range> range;
	};

	/** @brief Direct::contents of a static geometry buffer, else 0. a_buffer must stay alive during the call. Any thread. */
	std::uint64_t ContentsOf(ID3D11Buffer* a_buffer);

	/** @brief Nullopt for a buffer that is not in the geometry pool. a_buffer must stay alive during the call. Any thread. */
	std::optional<Direct> Resolve(ID3D11Buffer* a_buffer);

	/**
	* @brief Any thread. Writes into a static geometry buffer, as another plugin's UpdateSubresource asks. The bytes are staged now and reach
	* the object before any draw in the next graph submission, and it then gets a new contents number, so what was made from its bytes is made
	* again. False when a_buffer is not a geometry pool object or the write falls outside it.
	*/
	bool WriteGeometry(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size);

	/** @brief A static buffer of CS's own in the geometry pool, staged now for the next graph submission. Any thread. Null while there is no pool. */
	winrt::com_ptr<ID3D11Buffer> CreateOwnGeometry(bool a_index, const void* a_data, std::uint32_t a_bytes);
}
