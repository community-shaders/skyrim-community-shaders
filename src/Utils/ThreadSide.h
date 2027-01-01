#pragma once

#include <cstdint>
#include <source_location>
#include <string_view>

/**
* @brief Cheap checks for CS state that the game thread or the render thread owns. A failed check logs once per call site. They do nothing
* before the render thread starts or while it is parked, when one thread runs both sides.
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
	* @brief Called where a CPU wait on DCLF's frame jobs is about to block. On the thread that renders it delays the whole frame, so it is
	* counted, and logged as an error once per call site. a_what names what is waited for.
	*/
	void ReportRenderWait(std::string_view a_what, std::source_location a_where = std::source_location::current());

	/** @brief The waits ReportRenderWait counted since the last take. */
	std::uint32_t TakeRenderWaits();
}
