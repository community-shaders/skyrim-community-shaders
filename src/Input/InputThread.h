#pragma once

#include <cstdint>

/**
* @brief The input thread (native only).
*
* One thread reads the mouse and the gamepad at the devices' own rate and publishes running totals that any thread reads without
* blocking. The mouse comes from Raw Input on a message-only window (RIDEV_INPUTSINK, never RIDEV_NOLEGACY). Counts and buttons
* count only while a window of this process is in the foreground. The gamepad is polled with XInput every millisecond while one
* is connected; XInput reads do not consume anything, so the game keeps its own read.
*
* DirectInput's mouse registers Raw Input for itself when it is acquired, and a process has one Raw Input target per device class,
* so the two cannot both read. The game's mouse read is therefore served from these totals (InputTap), and the game never acquires
* the mouse. If another registrant keeps taking the mouse, or the registration fails, the thread reads the DirectInput mouse
* itself at 1 kHz instead.
*
* While the game's window is in the foreground with its cursor hidden (or CS's menu showing one) and the game not paused, the thread
* confines the cursor to the window, as DirectInput's exclusive mode did.
*
* Camera Latency Fix's "Read the Mouse With Raw Input" setting picks the source: off, the thread reads the DirectInput mouse at 1 kHz
* from the start, as in the fallback. Turning it back on takes the Raw Input registration again.
*/
namespace Input::Thread
{
	/** @brief Where the mouse counts come from. */
	enum class Source : std::uint8_t
	{
		None,         // the thread is not running
		RawInput,     // Raw Input on the thread's window
		DirectInput,  // the game's DirectInput mouse, read by the thread at 1 kHz: the fallback, or the setting
	};

	/** @brief The published state. Totals only grow; readers take differences. */
	struct Sample
	{
		std::int64_t x = 0, y = 0;  // mouse counts, x right and y down
		std::int64_t wheel = 0;     // wheel, in DirectInput's units (120 a notch), up positive
		double stickX = 0.0, stickY = 0.0;                    // the right stick now, -1 to 1, y up
		double stickIntegralX = 0.0, stickIntegralY = 0.0;  // the right stick's integral over time (stick-seconds)
		std::int64_t time = 0;                               // QueryPerformanceCounter at the publication
		std::uint8_t buttons = 0;                            // mouse buttons down: bit 0 left, 1 right, 2 middle, 3 and 4 the side buttons
		bool foreground = false;                             // a window of this process is in the foreground
		bool padConnected = false;
		Source source = Source::None;
	};

	/** @brief Starts the thread. Native only, at load, once. */
	void Start();

	/** @brief Whether the thread runs. Any thread. */
	bool Running();

	/** @brief The newest published state. Any thread; never blocks. */
	Sample Read();

	/** @brief The right stick's integral at the QPC time a_time, extended from a_sample with its newest stick value. */
	void StickIntegralAt(const Sample& a_sample, std::int64_t a_time, double& a_x, double& a_y);

	/**
	* @brief The mouse source the user picked: Raw Input (true, the default) or DirectInput read by the thread. The game's poll, after
	* ServeMouseDevice; the thread switches at its next wake.
	*/
	void SetRawInput(bool a_rawInput);

	/**
	* @brief The game's DirectInput mouse, for the fallback. The game's poll, each read. Acquires it for the thread while the thread
	* reads with DirectInput.
	*
	* The poll makes every Acquire, Unacquire and Release, and the thread only reads: DirectInput hands the acquires of all devices to
	* one hook thread and can lose the answer when two threads acquire at once, and the engine's keyboard is acquired from the poll.
	* The thread has its own reference to the device, because the engine releases it and makes another each time the window is activated.
	*/
	void ServeMouseDevice(void* a_device);

	/**
	* @brief What the game allows for the cursor, from its poll: a_window is the game's window, a_allowed is false while the game is
	* paused or uses the OS cursor in the background (bBackgroundMouse). Game poll.
	*/
	void SetGameState(void* a_window, bool a_clipAllowed);

	/** @brief CS's menu shows the Windows cursor: it stays confined to the window as the game's hidden cursor is. Any thread. */
	void SetMenuCursor(bool a_shown);

	/** @brief Test counts added to the totals at the thread's next wake, whether or not the game is in the foreground. Any thread. */
	void Inject(std::int32_t a_x, std::int32_t a_y);

	/** @brief Test counts added continuously, in counts a second, until set to 0. Any thread. */
	void SetInjectRate(double a_x, double a_y);

	/** @brief A test's right stick, -1 to 1 (x right, y up), read in place of any gamepad from the first call on. Any thread. */
	void SetTestStick(double a_x, double a_y);

	/** @brief Counters for the Debug section. Any thread. */
	struct Stats
	{
		Source source = Source::None;
		std::uint64_t reports = 0;          // Raw Input mouse reports read
		std::uint64_t registrationLost = 0;  // checks that found the registration gone or taken
		std::uint64_t fallbackReads = 0;     // DirectInput reads in the fallback
		std::uint64_t padPolls = 0;
		std::uint64_t clips = 0, clipReleases = 0;
		bool clipped = false;
		bool padConnected = false;
		bool bySetting = false;  // DirectInput because the setting asks for it, not the fallback
	};
	Stats GetStats();
}
