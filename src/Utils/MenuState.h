#pragma once

#include <cstdint>

/**
* @brief Which engine menus are on the UI's menu stack, readable from any thread. A MenuOpenCloseEvent sink writes one atomic flag
* per menu, seeded from the live UI on the main thread when the sink is added.
*
* UI::IsMenuOpen copies a GPtr<IMenu> out of the UI's menu map without a lock. The UI's message processing replaces and clears
* those entries, so off the main thread the copy's AddRef can land on a freed menu, or its Release can destroy the menu on the
* wrong thread. Code that may run off the main thread (the loading-screen loop, the render thread, the ImGui frame, loader and
* job threads) reads these flags instead.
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
	* @brief Any thread. Whether a_menu is on the menu stack, from its flag. False until Watch ran; such reads are counted
	* (UnwatchedReads).
	*/
	bool Open(Menu a_menu) noexcept;

	/** @brief Any thread. How many Open calls came before Watch added the sink. */
	std::uint64_t UnwatchedReads() noexcept;
}
