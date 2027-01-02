#pragma once

#include <array>
#include <cstdint>

/**
 * @brief What the game's input polls read and who got it, for the diagnostic capture: totals since the start, and the devices at the last poll.
 * Only counts and the gamepad's state, never which key was pressed.
 */
namespace Input::PollRecord
{
	enum class Device : std::uint8_t
	{
		Keyboard,
		Mouse,
		Gamepad,
		Other,  // the on-screen keyboard
		Count
	};

	/** @brief RE::INPUT_EVENT_TYPE's, in its order. */
	enum class Event : std::uint8_t
	{
		Button,
		MouseMove,
		Char,
		Thumbstick,
		DeviceConnect,
		Kinect,
		Count
	};

	/** @brief Events by Event. */
	using Events = std::array<std::uint64_t, static_cast<std::size_t>(Event::Count)>;

	struct DeviceEvents
	{
		Events made{};               // by the game's poll
		Events held{};               // kept from the game: a menu or an editor of Community Shaders had the input
		Events reached{};            // seen by our own listener, which stands behind the game's: none before it stopped them
		std::uint64_t unmapped = 0;  // events the control map had no action for, in the contexts active then
		std::int64_t lastMade = 0;   // QueryPerformanceCounter. 0: never
		std::int64_t lastReached = 0;
	};

	enum class PadKind : std::uint8_t
	{
		None,  // the game found no gamepad
		XInput,
		PlayStation,  // the game's own support for it
		Replaced      // another plugin's device object
	};

	/** @brief The game's gamepad object, as its last poll left it. */
	struct Pad
	{
		PadKind kind = PadKind::None;
		bool connected = false;
		std::int32_t user = -1;  // the XInput slot
		// Only for XInput.
		std::uint16_t buttons = 0;  // XINPUT_GAMEPAD's bits
		float leftTrigger = 0.0f, rightTrigger = 0.0f;
		float leftX = 0.0f, leftY = 0.0f, rightX = 0.0f, rightY = 0.0f;
	};

	struct Mouse
	{
		bool present = false;
		bool background = false;  // bBackgroundMouse as the device took it
		std::int32_t x = 0, y = 0, wheel = 0;
		std::uint8_t buttons = 0;  // a bit each
	};

	struct Value
	{
		std::uint64_t polls = 0, pollsWithEvents = 0, pollsHeld = 0;
		std::uint64_t pollsOffMainThread = 0;  // by the game's "Poll controls" job
		std::int64_t lastPoll = 0;
		std::array<DeviceEvents, static_cast<std::size_t>(Device::Count)> devices{};

		Pad pad;
		Mouse mouse;
		bool keyboardPresent = false;
		bool gamepadEnabled = false;  // bGamepadEnable as the game has it now
		bool gamepadUsed = false;     // what the game's menus and controls are told
		std::uint64_t gamepadUsedChanges = 0;

		// The control map, and who may act on the events.
		static constexpr std::size_t kMaxContexts = 16;
		std::array<std::int32_t, kMaxContexts> contexts{};  // the last one goes first
		std::uint32_t contextCount = 0;
		// Contexts that controlmap.txt has no group for. AE 1.6.1130 added one, and with an older file the game crashes as a gamepad connects.
		std::uint32_t missingContexts = 0;
		std::uint32_t enabledControls = 0;
		std::int32_t textEntry = 0;
		bool ignoresKeyboardAndMouse = false;
		std::uint32_t gamepadLayout = 0;
		std::uint32_t menuHandlers = 0, playerHandlers = 0;
		bool menuRemap = false, playerRemap = false, playerBlocked = false;
	};

	/** @brief At kDataLoaded, when the game's own listeners are in: the listener that counts what reached them joins. */
	void Install();

	/** @brief The game's poll, before its events go out: a_events is its list, and a_held says that all but the gamepad's are kept from the game. */
	void OnPoll(const RE::InputEvent* a_events, bool a_held);

	/** @brief Any thread. */
	Value Read();

	/** @brief The engine's BSInputDeviceManager::IsGamepadEnabled. */
	std::uintptr_t GamepadUsedFunction();
}
