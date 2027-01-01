#pragma once

/** @brief The VRAM attribution window. */
namespace RenderGraphMemory
{
	/** @brief UI thread. */
	void OpenWindow();
	/** @brief UI thread, inside an ImGui frame. */
	void DrawWindow();
}
