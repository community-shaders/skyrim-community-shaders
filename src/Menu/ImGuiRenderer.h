#pragma once

struct ImDrawData;

/**
 * @brief Draws CS's ImGui frames with the render graph's backend (RenderGraph/ImGuiBasicRHI.h) at the Overlay frame anchor, onto the
 * framebuffer or HDR's UI texture. A failure is fatal. Render thread, all of it.
 */
namespace ImGuiRenderer
{
	/** @brief The render graph need not run yet. */
	void Init();

	void Shutdown();

	/** @brief Before ImGui::NewFrame: declares the client and its pipeline, once, on the first frame with the render graph running. */
	void NewFrame();

	/** @brief After ImGui::Render. */
	void RenderDrawData(ImDrawData* a_drawData);

	/** @brief For a font reload. ImGui creates its textures again. */
	void InvalidateTextures();
}
