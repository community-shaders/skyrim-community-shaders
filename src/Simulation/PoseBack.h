#pragma once

#include <string>

/**
* @brief The NPC pose back copy, B4's measuring slice (read-window-elimination.md 3.3, B4; rw-b4.md).
*
* B4 versions NPC poses: the live skeleton is the front copy that game logic reads, and the simulation lane writes a back copy
* that a sync point copies to front. This slice runs in lockstep (the lane step is the main update), so the engine's behaviour
* is unchanged. It keeps a back copy per NPC (not the player), written at the ends of the engine's two pose writers:
* - the pose write into bone locals (SE 62933 / AE 63856), from the generate (list 3) or, for a graph with its ragdoll in a
*   Havok world, from the step listener's post step (the Havok step, list 4);
* - the per-actor world pass (SE 36951 / AE 37976), run in Non render-safe AI (list 6) from SE 36380 / AE 37371.
* At the sync point (the main thread, after the frame-job wait, SE 34554 / AE 35409) each high actor's back copy is compared
* with the live skeleton and copied over it. A match is a byte-identical copy; a mismatch is counted, named and left alone.
*
* CS_POSE_BACK (cs.pose_back): off (default: no hooks), capture, or redirect.
* - capture: the writers write the live skeleton as today; the back copy is taken after them.
* - redirect: the pose write writes the back copy only (its live bytes are put back after it ran); the world pass's start copies
*   the back locals into the live skeleton. A live local that changed between the two is a foreign writer and is counted.
* CS_POSE_BACK_PROBE=1 (cs.pose_back_probe): at the sync point, the actors' keyframed Havok bodies against their bones' world
* transforms of this update and the last (plan question Q10).
*/
namespace Simulation::PoseBack
{
	/** @brief Whether CS_POSE_BACK is capture or redirect. Any thread. */
	bool On();

	/** @brief At plugin load: the writers' hooks and the sync point, when on. Returns at once when off. */
	void Install();

	/** @brief The counters, cumulative, as log lines. Any thread. */
	std::string StatsLines();
}
