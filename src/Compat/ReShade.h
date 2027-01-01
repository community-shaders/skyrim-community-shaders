#pragma once

// ReShade in the game folder as a stand-in for a DirectX DLL (dxgi.dll and the like). Its own Vulkan install is a layer that only the
// Vulkan loader loads, and needs nothing from CS.
//
// With DirectX 12 the stand-in is the right install. With Vulkan it has nothing of CS's to draw on, but it still wraps the D3D12 device
// that NVIDIA's Vulkan driver makes for its presents. As dxgi.dll it stops watching Windows' own dxgi.dll at the first DXGI call of the
// game. The driver then makes its swap chain with a factory ReShade doesn't know and a queue that is ReShade's wrapper, and the first
// presents crash inside D3D12. ReShade does watch Windows' dxgi.dll when something loads it by its path before that first call.

namespace Compat::ReShade
{
	/**
	 * @brief Finds a DirectX ReShade. In Vulkan mode it makes ReShade stay idle, or stops the game with a message when it can't.
	 * At plugin load, after GraphicsAPI::ApplyAtBoot and before anything of CS's calls DXGI.
	 */
	void CheckAtLoad();

	/** @brief Whether a DirectX ReShade is loaded and CS draws with DirectX 12. Any thread, after CheckAtLoad. */
	bool WrapsD3D12();

	/** @brief The file name of the ReShade that stays idle because CS draws with Vulkan, or empty. Any thread, after CheckAtLoad. */
	const std::string& IdleFile();
}
