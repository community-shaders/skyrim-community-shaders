#pragma once

#include <winrt/base.h>

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <vector>

namespace RE
{
	class BSLensFlareRenderData;
}

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief BSLensFlareSpriteRenderData +0x10: tint, width, height, position, angular fade, opacity, flags. */
	struct LensFlareSpriteValues
	{
		std::array<float, 3> tint{};
		float width = 0.0f, height = 0.0f, position = 0.0f, angularFade = 0.0f, opacity = 0.0f;
		std::uint32_t flags = 0;  // 1: turns with its angle from the centre; 2: pixel row 0's w is 1

		bool operator==(const LensFlareSpriteValues&) const = default;
	};
	static_assert(sizeof(LensFlareSpriteValues) == 0x24);

	struct LensFlareSprite
	{
		LensFlareSpriteValues values{};
		winrt::com_ptr<ID3D11ShaderResourceView> view;  // the raw view, null while its texture has none

		bool operator==(const LensFlareSprite&) const = default;
	};

	/**
	* @brief A lens flare's values from the capture. The engine drops the sprites' textures (SE 25757) when the weather or a light goes, while a
	* frame may still draw them, so the views are held.
	*/
	struct LensFlareData
	{
		const RE::BSLensFlareRenderData* form = nullptr;  // a key: the render side never reads through it
		float fadeDistRadiusScale = 0.0f;
		float colorInfluence = 0.0f;
		std::vector<LensFlareSprite> sprites;  // those with a texture

		bool operator==(const LensFlareData&) const = default;
	};

	/** @brief Game thread, in a capture. */
	LensFlareData ReadLensFlare(const RE::BSLensFlareRenderData& a_form);
}
