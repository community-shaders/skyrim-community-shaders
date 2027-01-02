#pragma once

/**
 * @brief The game's end. Every way out (the window closed, a quit from a menu, the console's qqq) leaves the engine's message loop and
 * then calls Engine::Shutdown.
 *
 * The shutdown frees the scene and the renderer while CS's threads, the driver's and other plugins' hooks still use them, and waiting for
 * all of them could keep the game open for good. So the process ends at the shutdown's entry, once the engine's queued saves, its
 * preferences file and CS's own settings are written.
 *
 * Engine Fixes' bSafeExit replaces WinMain's call of the shutdown and ends the process there. CS's settings are therefore saved
 * already when the window closes and after the update that quits.
 */
namespace GameExit
{
	/** @brief At load: detours Engine::Shutdown. */
	void Install();

	/**
	 * @brief Any thread: runs a_handler as the process ends, from the exit handlers or from here where the process ends without them.
	 * It must take no lock another thread can hold, and must be able to run twice.
	 */
	void OnExit(void (*a_handler)());

	/** @brief Main thread, WM_CLOSE: before Windows destroys the game's window. Nothing is presented after it. */
	void WindowCloses();

	/** @brief Main thread, WM_ENDSESSION: the end that follows is no crash. */
	void WindowsEnds();

	/** @brief Main thread, after an update that ends the message loop. */
	void LoopEnds();
}
