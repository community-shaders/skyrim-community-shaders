#pragma once

#include <cstddef>
#include <cstdint>

struct IDirectInputDevice8A;

/**
 * @brief The input thread.
 *
 * One thread reads the mouse at the device's own rate and publishes running totals that any thread reads without blocking. The mouse
 * comes from Raw Input on a message-only window (RIDEV_INPUTSINK, never RIDEV_NOLEGACY). Counts and buttons count only while a window
 * of this process is in the foreground.
 *
 * DirectInput's mouse registers Raw Input for itself when it is acquired, and a process has one Raw Input target per device class,
 * so the two cannot both read. The game's mouse read is therefore served from these totals (MouseTap), and the game never acquires
 * the mouse. Its exclusive mode would also hide the Windows cursor, which HardwareCursor shows. If another registrant keeps taking the
 * mouse, or the registration fails, the thread reads the DirectInput mouse itself at 1 kHz instead.
 *
 * While the game's window is in the foreground with its cursor hidden (or CS's menu showing one) and the game not paused, the thread
 * confines the cursor to the window, as DirectInput's exclusive mode does.
 *
 * The Use Hardware Cursor setting picks the source: off, the thread reads the DirectInput mouse at 1 kHz, as in the fallback. Turning
 * it back on takes the Raw Input registration again.
 */
namespace Input::Thread
{
	/** @brief The buttons a Sample holds: left, right, middle and the two side buttons, in DirectInput's order. */
	inline constexpr std::size_t kButtonCount = 5;

	/** @brief Where the mouse counts come from. */
	enum class Source : std::uint8_t
	{
		None,         // nothing is read yet: the thread is not running, or has not been told the setting
		RawInput,     // Raw Input on the thread's window
		DirectInput,  // the game's DirectInput mouse, read by the thread at 1 kHz: the fallback, or the setting
	};

	/** @brief The published state. Totals only grow; readers take differences. */
	struct Sample
	{
		std::int64_t x = 0, y = 0;  // mouse counts, x right and y down
		std::int64_t wheel = 0;     // wheel, in DirectInput's units (120 a notch), up positive
		std::uint8_t buttons = 0;   // mouse buttons down, bit i for button i
		bool foreground = false;    // a window of this process is in the foreground
		Source source = Source::None;
	};

	/** @brief Starts the thread. At load, once. False when Windows can't create it; the game must then keep its own mouse read. */
	bool Start();

	/** @brief Whether the thread runs. Any thread. */
	bool Running();

	/** @brief The newest published state. Any thread; never blocks. */
	Sample Read();

	/**
	 * @brief The mouse source the user picked: Raw Input (true) or DirectInput read by the thread. The thread reads nothing before the
	 * first call, and switches at its next wake. Game poll, after ServeMouseDevice.
	 */
	void SetRawInput(bool a_rawInput);

	/**
	 * @brief The game's DirectInput mouse, for the fallback. Game poll, each read. Acquires it for the thread while the thread
	 * reads with DirectInput.
	 *
	 * The poll makes every Acquire, Unacquire and Release, and the thread only reads: DirectInput hands the acquires of all devices to
	 * one hook thread and can lose the answer when two threads acquire at once, and the engine's keyboard is acquired from the poll.
	 * The thread has its own reference to the device, because the engine releases it and makes another each time the window is activated.
	 */
	void ServeMouseDevice(IDirectInputDevice8A* a_device);

	/**
	 * @brief What the game allows for the cursor, from its poll: a_window is the game's window, a_clipAllowed is false while the game is
	 * paused or uses the OS cursor in the background (bBackgroundMouse). Game poll.
	 */
	void SetGameState(HWND a_window, bool a_clipAllowed);

	/** @brief CS's menu shows the Windows cursor: it stays confined to the window as the game's hidden cursor is. Any thread. */
	void SetMenuCursor(bool a_shown);
}
