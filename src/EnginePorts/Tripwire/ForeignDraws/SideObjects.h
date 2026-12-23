#pragma once

#include <d3d11.h>

/**
 * @brief Native mode: what other plugins' own objects answer to GetDevice.
 *
 * A plugin's objects live on the side device (SideDevice.h), so their GetDevice gives that device. A plugin that takes its device
 * from its own texture would then bind on the side device's immediate context, past its thread's list, and hand engine handles to
 * a device that cannot take them. So the GetDevice slot of the side device's classes is patched, and another plugin gets the
 * engine's device handle there, as from every other object it can reach.
 *
 * A class is patched once, when ForeignDraws first gives a plugin an object of it. On D3D12 the classes are the system d3d11.dll's,
 * which every D3D11 device in the process shares, so only an answer that is the side device is replaced. CS, the game, the side
 * device's own modules and other system code (Direct2D, video, drivers) keep the side device, since they pass it on to D3D11.
 *
 * The answer to IDXGIDeviceSubObject::GetDevice (a texture's IDXGISurface) stays the side device.
 */
namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideObjects
{
	/** @brief Patches the class of a_object, an object of a_side, unless it is patched already. A handle or null is left alone. Any thread. */
	void Adopt(ID3D11Device* a_side, ID3D11DeviceChild* a_object);
}
