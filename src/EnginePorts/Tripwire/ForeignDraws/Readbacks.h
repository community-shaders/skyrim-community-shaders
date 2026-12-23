#pragma once

// Native mode: staging resources another plugin copies into from its recorded lists (ForeignDraws). Such a copy runs at a later
// present, on the render thread, so a map that waits for it could wait for a present that waits for the plugin. The plugin's reads
// are answered without waiting instead. When a list with such a copy ran, the staging resource is copied into one of three of CS's
// own, and a read maps the newest of those the GPU has finished.
//
// A read with D3D11_MAP_FLAG_DO_NOT_WAIT gets DXGI_ERROR_WAS_STILL_DRAWING until the newest copy the plugin recorded is there. A read
// without it gets the last finished contents, which are zeros before the first copy is done. So a plugin that copies and reads once
// reads zeros, and PluginGaps names it. A staging resource the plugin copies into at once, on the side immediate context, is mapped
// as it is.

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>
#include <span>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	class Backend;
}

namespace RenderGraph::Engine::Tripwire::ForeignDraws::Readbacks
{
	struct Readback;

	/** @brief One recorded copy into a staging resource. The list it is in carries it until the list ran or was dropped. */
	struct Write
	{
		std::shared_ptr<Readback> readback;
		std::uint64_t serial = 0;
	};

	/** @brief A copy into a_destination was recorded. The write has no readback when a_destination is not one the CPU reads. Any thread. */
	Write Recorded(SideDevice::Backend& a_side, ID3D11Resource* a_destination);

	/** @brief A plugin wrote a_destination on the side immediate context: its reads map it again. Any thread. */
	void WrittenAtOnce(ID3D11Resource* a_destination);

	/** @brief The list with a_writes ran, or never will: reads stop waiting for them. Any thread. */
	void Done(std::span<const Write> a_writes);

	/**
	 * @brief The present, after the lists ran: copies the staging resources they wrote into CS's own, one copy of each at a time. Lets go
	 * of those only CS still holds. Returns whether it recorded work on the side immediate context, which the caller flushes.
	 */
	bool Collect(SideDevice::Backend& a_side);

	/** @brief A plugin's read of a_resource from a_caller: true with a_result set when it is one of these. Never waits. Any thread. */
	bool Map(SideDevice::Backend& a_side, const void* a_caller, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags,
		D3D11_MAPPED_SUBRESOURCE* a_out, HRESULT& a_result);

	/** @brief True when it closed a map made by Map. Any thread. */
	bool Unmap(SideDevice::Backend& a_side, ID3D11Resource* a_resource, UINT a_subresource);
}
