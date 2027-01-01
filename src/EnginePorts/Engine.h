#pragma once

/** @brief CS's startup calls these (Hooks.cpp, State.cpp). Device-time hooks stay where the device is made. */
namespace RenderGraph::Engine
{
	/** @brief Main thread, from Hooks::Install. The install order matters for nested detours. */
	void InstallGameHooks();

	/** @brief State::Setup, after RenderGraphRuntime::Initialize and before the features' SetupResources. */
	void Setup();

	/**
	* @brief State::Setup, after the features' SetupResources, so HDR's UI texture exists. Builds every pending graph before the first frame. Render
	* thread.
	*/
	void PostSetup();
}
