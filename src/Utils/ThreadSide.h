#pragma once

#include <source_location>
#include <string_view>

/**
* @brief Cheap checks for CS state that one side of native's split frame owns. Native runs the
* game update on the game thread and its render half on the render thread at the same time, so state one side writes and the
* other reads without a hand-off races. Each check logs once per call site when it fails, and does nothing in guest, before the
* render thread starts or while it is parked (then one thread runs both sides).
*/
namespace ThreadSide
{
	/** @brief For render-side state: logs once if called on another thread while the render thread renders. a_what names it. */
	void ExpectRender(std::string_view a_what, std::source_location a_where = std::source_location::current());

	/** @brief For game-side state: logs once if called on the render thread. a_what names it. */
	void ExpectGame(std::string_view a_what, std::source_location a_where = std::source_location::current());

	/** @brief Whether the calling thread runs native's game side while the render thread renders: render-side state is not its own. */
	bool GameSideOfRunningSplit();
}
