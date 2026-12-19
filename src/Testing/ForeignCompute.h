#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The test command "foreigncompute": a plugin's compute work read back on the CPU, as a GPU physics plugin does it, made
 * from code outside CS and the game so ForeignDraws routes it to the side device in native mode.
 *
 * Each game update while it runs, it first polls its staging buffers without waiting (Map READ with DO_NOT_WAIT), then dispatches
 * a shader that adds one to a counter and copies the counter to the next staging buffer. Each dispatch must run once and before
 * its copy, so the counter read back advances by one per update, a few updates late. A dispatch held for the next present runs
 * after its copy, and one that never runs leaves the counter behind the dispatch count.
 * Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignCompute
{
	/** @brief Main thread: dispatches in each of the next a_updates game updates. */
	void Start(std::uint32_t a_updates);

	/** @brief Main thread, each game update (Testing::OnGameUpdate): the poll, the dispatch and the copy, while it runs. */
	void OnGameUpdate();

	/**
	 * @brief Logs the dispatches, the results read and how far the counter moved between results. False with a_error when the
	 * counter fell behind the dispatches or a result skipped values.
	 */
	bool Check(std::string& a_error);
}
