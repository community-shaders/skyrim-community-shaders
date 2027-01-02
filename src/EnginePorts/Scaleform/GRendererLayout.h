#pragma once

#include <cstddef>
#include <cstdint>

namespace RE
{
	class GTexture;
}

/** @brief The layouts of GFx 3.3's GRendererD3D1x styles, the same on SE 1.5.97 and AE 1.6.1170. */
namespace RenderGraph::Engine::Scaleform::Layout
{
	/** @brief GRenderer::VertexFormat as this build numbers it, sequential rather than CommonLib's flags. */
	enum VertexFormat : std::int32_t
	{
		kVertexNone = 0,
		kVertexXY16i = 1,
		kVertexXY32f = 2,
		kVertexXY16iC32 = 3,
		kVertexXY16iCF32 = 4,
	};

	/** @brief GRenderer::FillTexture. */
	struct FillTexture
	{
		RE::GTexture* texture;
		float matrix[6];           // GMatrix2D: m00 m01 m02 / m10 m11 m12
		std::uint32_t wrapMode;    // 0 repeat, 1 clamp
		std::uint32_t sampleMode;  // 0 point, 1 linear
	};
	static_assert(sizeof(FillTexture) == 0x28);

	/** @brief The renderer's fill (and line) style. */
	struct FillStyle
	{
		std::int32_t mode;         // 0 off, 1 colour, 2 bitmap, 3 gouraud
		std::int32_t gouraudType;  // GRenderer::GouraudFillType
		std::uint32_t color;       // BGRA, with the colour transform applied
		float cxform[8];           // the colour transform when the style was set
		std::uint8_t cxformAdds;   // whether an add exceeds 1
		std::uint8_t padding[3];
		FillTexture textures[2];
	};
	static_assert(sizeof(FillStyle) == 0x80);
	static_assert(offsetof(FillStyle, cxform) == 0xC && offsetof(FillStyle, textures) == 0x30);
}
