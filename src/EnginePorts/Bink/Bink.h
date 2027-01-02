#pragma once

/**
 * @brief Bink video drawn by the render graph. Skyrim's Bink converts each frame on the CPU into BGRA 256x256 tiles, one engine quad per tile. A tick
 * on the thread that owns rendering decodes into a staging buffer, and the Present anchor copies it into one graph texture and draws the tiles. One
 * client registered at Setup serves every movie. Ticks on other threads draw nothing and are logged as an error.
 */
namespace RenderGraph::Engine::Bink
{
	/** @brief At plugin load, before the render graph initializes. Also reserves the Present anchor. */
	void InstallHooks();
}
