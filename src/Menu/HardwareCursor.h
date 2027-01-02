#pragma once

#include <array>
#include <cstdint>
#include <vector>

/**
 * @brief The menu's cursor shown by Windows, so it moves at the mouse's rate and not behind the frames queued for the display.
 *
 * SetCursor and ShowCursor act on the calling thread's input queue, so the ImGui frame only publishes the cursor it wants and the
 * game's window proc applies it.
 */
namespace HardwareCursor
{
	/** @brief RGBA with straight alpha. Empty uses Windows' own cursor of that type. */
	struct Image
	{
		std::vector<std::uint8_t> pixels;
		int width = 0, height = 0;
		ImVec2 hotspot{};
	};
	using Images = std::array<Image, ImGuiMouseCursor_COUNT>;

	/** @brief ImGui frame's thread. Used from the next Publish. */
	void SetImages(Images a_images);

	/**
	 * @brief ImGui frame's thread. a_scale: window pixels per image pixel. False when Windows keeps the cursor hidden (DirectInput holding
	 * the mouse exclusively does that); the caller then draws it.
	 */
	bool Publish(HWND a_window, ImGuiMouseCursor a_cursor, float a_scale);

	/** @brief ImGui frame's thread. The game's own cursor state comes back. */
	void Hide();

	/** @brief Window thread, before the engine's window proc. True when the message is answered with TRUE. */
	bool HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam);
}
