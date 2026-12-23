#pragma once

#include <string>

/**
 * @brief The test command "foreignapi": native mode's D3D11 device and context as another plugin sees them, called from code outside
 * CS and the game (Testing/ForeignCall.h).
 *
 * - Every kind of engine object, and every kind of object the plugin makes, answers GetDevice with the engine's device.
 * - Each state getter answers what the plugin's setter bound, null and empty values included.
 * - A plugin that saves the whole context state, changes all of it and restores it gets the same state back.
 * - The multithread interface is there, and later device and context interfaces are refused.
 *
 * Each failed check is logged with the call's name. Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignApi
{
	/** @brief Main thread: runs every check once. */
	void Run();

	/** @brief Whether Run finished without a failed check; else false with a_error naming the calls. Any thread. */
	bool Check(std::string& a_error);
}
