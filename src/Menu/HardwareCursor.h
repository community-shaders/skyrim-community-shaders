#pragma once

#include <array>
#include <cstdint>
#include <vector>

/**
 * @brief The menu's mouse cursor shown by Windows instead of drawn into the frame, so it moves at the mouse's rate and not behind the
 * frames still queued for the display.
 *
 * SetCursor and ShowCursor act on the calling thread's input queue, and the ImGui frame need not run on the window's thread. The
 * frame therefore only publishes the cursor it wants, and the game's window proc applies it.
 *
 * The game acquires its DirectInput mouse exclusively, and Windows shows no cursor then. While the menu wants one, the device is
 * shared instead, and the cursor is confined to the window as the exclusive mode does. The game still reads clicks and the wheel from it.
 */
namespace HardwareCursor
{
	/** @brief A theme's image for one cursor type: RGBA, straight alpha. Empty uses Windows' own cursor of that type. */
	struct Image
	{
		std::vector<std::uint8_t> pixels;
		int width = 0, height = 0;
		ImVec2 hotspot{};
	};
	using Images = std::array<Image, ImGuiMouseCursor_COUNT>;

	/** @brief The theme's images, used from the next Publish. ImGui frame's thread. */
	void SetImages(Images a_images);

	/**
	 * @brief The cursor this frame wants, at a_scale of the images' size in window pixels. False when Windows keeps the cursor hidden
	 * (DirectInput holding the mouse exclusively does that); the caller then draws it. ImGui frame's thread.
	 */
	bool Publish(HWND a_window, ImGuiMouseCursor a_cursor, float a_scale);

	/** @brief The menu wants no cursor: the game's own cursor state comes back. ImGui frame's thread. */
	void Hide();

	/** @brief Shares the game's mouse device while the menu wants a cursor, and gives the engine's exclusive mode back after. The game's input poll. */
	void ServeMouse(RE::BSWin32MouseDevice* a_mouse);

	/** @brief The engine has opened its mouse device again, in its own mode. */
	void OnMouseOpened();

	/** @brief The game's window proc, before the engine's. True when the message was the cursor's and is answered with TRUE. Window thread. */
	bool HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam);
}
