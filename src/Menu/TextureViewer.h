#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>
#include <string_view>

/**
 * @brief Pictures of graph textures in the menu. Render thread.
 *
 * A client at the Overlay anchor, before ImGui's draws, converts every texture the UI asked for (Image) into a tile of one image,
 * which ImGui then draws. Choosing another texture makes the interface stage's graph again; the view's other values are latched.
 */
namespace TextureViewer
{
	/** @brief Its passes' names start with it. */
	inline constexpr std::string_view kClientId = "cs.texture-viewer";

	struct View
	{
		std::uint32_t mip = 0;
		std::uint32_t slice = 0;                   // an array's slice, a volume's depth slice or a cube's face
		std::uint32_t channel = 0;                 // 0 for RGB, then R, G, B, A
		bool densityWeighted = false;              // G, B and A are stored multiplied by R
		std::array<float, 2> range{ 0.0f, 1.0f };  // shown black and white
		bool smooth = false;                       // filter between texels. Flat textures only, in a format that can be filtered
		float paperWhite = 0.0f;                   // in nits, for an HDR10 picture (PQ, BT.2020). 0 for any other
	};

	/** @brief Before the ImGui client is declared. */
	void Setup();

	/** @brief Each frame before the UI is built, drawn or not. */
	void BeginFrame();

	/** @brief In the UI: a_texture a_width pixels wide. A text stands in until its passes run, or when it cannot be shown. */
	void Image(const FrameAnchors::Texture& a_texture, const View& a_view, float a_width);

	/** @brief In the UI: a list of every graph texture by name, and the chosen one. */
	void DrawPanel();

	/** @brief The image of the tiles, which the ImGui draw pass reads. */
	FrameAnchors::Texture Output();

	bool IsOutput(std::uint64_t a_texture);
}
