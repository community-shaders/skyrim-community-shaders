#pragma once

// The hold after every load: the loading screen stays up until DCLF draws the load's objects, so nothing pops in.
//
// The load coordinator (SE 13214 / AE 13363) ends a load by posting the loading menu's close at +0x211. The hold keeps that message, so
// the menu stays open and keeps the game paused while the world's frames run under it. A load with no loading menu, or a re-entry when
// the map menu opens, holds the presents instead. It ends after two settled frames in a row, or after a stall.
// It also ends early when it hides a menu that waits for the player, when the loading menu or the map closed by itself, and when the game
// pauses under another menu, since a paused world brings nothing more. A message box opens above the kept loading menu, so it ends no hold.
//
// The game side starts holds and the render side's frame end ends them. Neither waits for the other: the hold's state is one word.

#include <cstdint>
#include <string>
#include <string_view>

namespace SceneRenderer::LoadHold
{
	/** @brief Main thread, PostPostLoad. The hooks chain through another plugin's hook; any other change at a site is fatal. */
	void Install();

	/** @brief Any thread. */
	bool Active();
	/** @brief Any thread. Whether a hold is keeping the loading menu open. */
	bool MenuHeld();
	/** @brief Render thread, at Present. Whether to skip the present and keep the previous frame on screen. */
	bool PresentsHeld();

	enum class View : std::uint8_t
	{
		Occlusion,
		Shadow,
		Reflection
	};
	/** @brief Any thread. Notes that DCLF cannot draw a view yet. */
	void NoteHeld(View a_view);

	/**
	 * @brief Any thread. A draw family left out a draw whose program is still building or whose texture still streams in. A hold waits for
	 * it, so a load on an empty shader cache shows the world once the families draw.
	 */
	void NoteLag();

	/**
	 * @brief Render thread. DCLF should draw a_view's views this frame but cannot. A hold waits for them. In a world frame outside a hold
	 * this is a tap error (Uncovered).
	 */
	void NoteUndrawable(View a_view, std::string_view a_why);

	/** @brief Game half, frame start. Starts a hold at the world's first frame under a held menu, and at a map menu that opens. */
	void OnFrameStart();
	/** @brief Render thread, frame end. Ends the hold once settled. */
	void OnFrameEnd();
}
