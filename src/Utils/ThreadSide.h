#pragma once

#include <cstdint>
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

	/**
	* @brief Called where a CPU wait on DCLF's frame jobs is about to block, never on the path that finds them done. On the thread
	* that renders (native's render thread, or the main thread while there is none) such a wait delays the whole frame, so it is
	* counted, and logged as an error once per call site. Other threads, such as the submission thread and DXVK's CS thread, may
	* wait. a_what names what is waited for.
	*/
	void RefuseRenderWait(std::string_view a_what, std::source_location a_where = std::source_location::current());

	/** @brief The waits RefuseRenderWait counted since the last take. */
	std::uint32_t TakeRenderWaits();
}
