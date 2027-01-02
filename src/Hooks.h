#pragma once

namespace Hooks
{
	/** @brief Installs all hooks, detours, and memory patches for the rendering pipeline, input handling, and shader management. */
	void Install();

	/** @brief Installs early IAT hooks for D3D11 device/swapchain creation and DXGI factory, before the game initializes Direct3D. */
	void InstallEarlyHooks();

	/** @brief The input poll's call that hands its events to the game, which CS hooks. */
	std::uintptr_t InputDispatchSite();

	/** @brief What CS's hook there calls on to: the game, or a plugin that hooked it first. 0 before Install. */
	std::uintptr_t InputDispatchNext();
}
