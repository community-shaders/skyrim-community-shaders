#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief The memory of the side device's textures and buffers, by who made them. The kernel counts it for the process, and BasicRHI does not see
 * it: D3D11On12 and DXVK allocate it themselves.
 *
 * Each object carries private data that takes it off the list when the object is destroyed. The sizes come from the descriptions, so the
 * runtime's own blocks and padding are not in them.
 */
namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideMemory
{
	struct Item
	{
		std::string owner;   // an owner path: "Other plugins/<dll>", or CS's
		std::string detail;  // extent, mips and format, or the kind of buffer
		std::uint64_t bytes = 0;
		bool texture = true;
		bool deviceLocal = true;
	};

	/** @brief Lists an object another plugin made. a_caller is an address in the plugin. Small buffers are left out. Any thread. */
	void NotePlugin(const void* a_caller, ID3D11Resource* a_resource);

	/** @brief Lists an object of CS's own under a_owner, a static string. Any thread. */
	void NoteOwn(const char* a_owner, ID3D11Resource* a_resource);

	/** @brief The objects alive now. Any thread. */
	std::vector<Item> Live();
}
