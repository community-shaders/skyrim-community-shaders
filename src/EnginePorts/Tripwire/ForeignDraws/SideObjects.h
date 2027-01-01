#pragma once

#include <d3d11.h>

/**
 * @brief What other plugins' own objects, which live on the side device, answer to GetDevice.
 *
 * A plugin that took the side device from its own texture would bind on that device's immediate context, past its thread's list, and hand it
 * engine handles. So the GetDevice slot of the side device's classes is patched and gives plugins the engine's device handle.
 *
 * On D3D12 every D3D11 device in the process shares the classes, so only an answer that is the side device is replaced. CS, the game, the
 * side device's modules and other system code (Direct2D, video, drivers) keep it. So does IDXGIDeviceSubObject::GetDevice.
 */
namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideObjects
{
	/** @brief Patches the class of a_object, an object of a_side, once. A handle or null is left alone. Any thread. */
	void Adopt(ID3D11Device* a_side, ID3D11DeviceChild* a_object);
}
