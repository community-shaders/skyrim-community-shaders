#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <bit>
#include <cstdint>

namespace RenderGraph::DxgiFormats
{
	/** @brief stencilSrv is Unknown without stencil. */
	struct DepthFormats
	{
		DXGI_FORMAT image = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT stencilSrv = DXGI_FORMAT_UNKNOWN;
	};

	/** @brief All Unknown for anything but a typeless depth format. */
	constexpr DepthFormats DepthFormatsOf(DXGI_FORMAT a_typeless) noexcept
	{
		switch (a_typeless) {
		case DXGI_FORMAT_R16_TYPELESS:
			return { a_typeless, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_UNKNOWN };
		case DXGI_FORMAT_R24G8_TYPELESS:
			return { a_typeless, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT };
		case DXGI_FORMAT_R32_TYPELESS:
			return { a_typeless, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN };
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			return { a_typeless, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT };
		default:
			return {};
		}
	}

	/** @brief The formats DepthFormatsOf knows. */
	inline constexpr DXGI_FORMAT kTypelessDepthFormats[] = { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R32_TYPELESS,
		DXGI_FORMAT_R32G8X24_TYPELESS };

	constexpr bool HasStencil(DXGI_FORMAT a_dsvFormat) noexcept
	{
		return a_dsvFormat == DXGI_FORMAT_D24_UNORM_S8_UINT || a_dsvFormat == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	}

	/** @brief The mip count of a full chain down to 1x1x1. */
	constexpr std::uint32_t FullMipCount(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_depth = 1) noexcept
	{
		return static_cast<std::uint32_t>(std::bit_width((std::max)({ a_width, a_height, a_depth, 1u })));
	}
}
