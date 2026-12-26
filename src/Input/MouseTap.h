#pragma once

/** @brief Serves the game's mouse read from the input thread, so the game never acquires its DirectInput mouse. */
namespace Input::MouseTap
{
	/** @brief Hooks the mouse poll's device read and starts the input thread. Leaves the game's own read alone when the call is not the engine's or the thread can't start. */
	void Install();
}
