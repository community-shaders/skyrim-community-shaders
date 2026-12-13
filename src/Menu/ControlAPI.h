#pragma once

#include <cstdint>

namespace CSMenuAPI
{
	inline constexpr std::uint32_t kRevision = 1;
	inline constexpr char kExportName[] = "CS_GetMenuAPI";

	/** @brief Shader windows and effects with native hotkeys. */
	enum class Action : std::uint32_t
	{
		MainMenu = 0,
		Editor = 1,
		Overlay = 2,
		Effects = 3,
		Effects11 = 4,
		Effects11Editor = 5
	};

	/** @brief Last state published by the render thread. */
	enum class State : std::uint32_t
	{
		Unavailable,
		Inactive,
		Active
	};

	/** @brief Revision 1 interface. All calls are safe from a plugin thread. */
	struct Interface
	{
		/** @brief Queries whether the window is open or the effect is enabled. */
		State (*GetState)(Action action);
		/** @brief Queues a change for the render thread; the normal UI guards still apply. */
		bool (*RequestActive)(Action action, bool active);
		/** @brief Queries the runtime hotkey gate, not whether a key is bound. */
		bool (*IsHotkeyEnabled)(Action action);
		/** @brief Enables or disables native input without changing the saved binding. */
		bool (*SetHotkeyEnabled)(Action action, bool enabled);
	};

	/** @brief Look up kExportName in the loaded shader DLL and request kRevision. */
	using GetInterface = const Interface* (*)(std::uint32_t revision);
}
