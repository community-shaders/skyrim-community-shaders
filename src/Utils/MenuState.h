#pragma once

#include <cstdint>

/**
* @brief Which engine menus are on the UI's menu stack, readable from any thread. A MenuOpenCloseEvent sink writes one atomic flag
* per menu, seeded from the live UI on the main thread when the sink is added.
*
* UI::IsMenuOpen copies a GPtr<IMenu> out of the UI's menu map without a lock, so off the main thread it can touch a freed menu or
* destroy one on the wrong thread.
*/
namespace Util::MenuState
{
	/** @brief The menus the flags follow. Add a menu here, and to the name table in MenuState.cpp, before reading it off-thread. */
	enum class Menu : std::uint8_t
	{
		Main,
		Loading,
		Map,
		Stats,
		Console,
		Cursor,
		Dialogue,
		RaceSex,
		Inventory,
		Magic,
		Tween,
		Journal,
		Container,
		Barter,
		Gift,
		Lockpicking,
		Book,
		SleepWait,
		LevelUp,
		Favorites,
		Training,
		Crafting,
		MessageBoxMenu,
		kCount
	};

	/**
	* @brief Any thread. On the main thread, once the UI exists, adds the sink and seeds every flag from the live UI; other threads
	* and later calls do nothing. Returns whether the flags are watched.
	*/
	bool Watch();

	/**
	* @brief Any thread. Whether a_menu is on the menu stack, from its flag. False until Watch ran.
	*/
	bool Open(Menu a_menu) noexcept;

	/** @brief Any thread. How often a_menu has opened since Watch ran, so a reader can tell one opening from the next. */
	std::uint32_t Openings(Menu a_menu) noexcept;
}
