#pragma once

#include <cstdint>
#include <functional>

/**
 * @brief The shader stages a start compiles before the first world, and how many are left. The engine loads its shaders before the
 * render graph has a compiler, so the requests wait in one queue until Open. They run one after another on a background worker and
 * never wait for a compile. The scene renderer's build pump compiles the stages.
 */
namespace StartupStages
{
	/** @brief Any thread. a_ask requests stages, and calls Begin for each one it starts. It counts as one stage until it ran. */
	void Queue(std::function<void()> a_ask);

	/** @brief Any thread. A stage's compile starts, or ended. */
	void Begin();
	void End();

	/** @brief Any thread. The queued asks may run. */
	void Open();
	/** @brief Holds the asks back until Open. False while one still runs. Never waits. */
	bool Close();
	/** @brief The game closes: drops the asks that did not run. */
	void Stop();

	struct Progress
	{
		std::uint64_t done = 0, total = 0;  // stages since the game started, and the asks that did not run yet
		bool busy = false;
		double milliseconds = 0;  // how long the last batch took, or takes so far
	};
	/** @brief Any thread. */
	Progress GetProgress();
}
