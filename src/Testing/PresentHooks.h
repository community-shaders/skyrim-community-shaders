#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The test command "presenthook": a plugin's hooks on the swap chain's Present, set by cs-test's lab helper (!CSTestLab.dll,
 * lab/plugin/src/PresentHook.h), whose code is another module's.
 *
 * A stretch of the run is counted from "start" to "check". With CS_NATIVE_PRESENT_HOOKS on, each hook must have run once in each game
 * update, on the main thread, and each render must have presented once. With the switch at 0 each hook must have run once at each
 * real present, on the thread that made it. Native modes only. Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::PresentHooks
{
	/**
	 * @brief Main thread. "set": sets the hooks. "sleep=<ms>": the first hook sleeps that long in each call from now on. "start": a new
	 * stretch. "check": ends it. The first stretch without a sleep is the reference: one with a sleep must present as often.
	 */
	bool Command(const std::string& a_arg, std::string& a_error);

	/** @brief Main thread, each game update (Testing::OnGameUpdate). */
	void OnGameUpdate();
}
