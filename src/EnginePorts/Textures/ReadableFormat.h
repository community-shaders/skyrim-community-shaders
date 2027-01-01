#pragma once

#include <dxgiformat.h>

namespace RenderGraph::Engine::Textures
{
	/** @brief The format that a_format's texels are converted to where they can't be read as they are, or DXGI_FORMAT_UNKNOWN for none. */
	constexpr DXGI_FORMAT ReadableFormatOf(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		// The X of BGRX becomes an alpha of 1, as D3D11 reads it. The packed formats share a red and a blue between two texels.
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B4G4R4A4_UNORM:
		case DXGI_FORMAT_B5G6R5_UNORM:
		case DXGI_FORMAT_B5G5R5A1_UNORM:
		case DXGI_FORMAT_R8G8_B8G8_UNORM:
		case DXGI_FORMAT_G8R8_G8B8_UNORM:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
		case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32B32_FLOAT:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		default:
			return DXGI_FORMAT_UNKNOWN;
		}
	}

	/** @brief The formats BasicRHI lacks, since Vulkan's kin of them have no mips. Every device gets them converted. */
	constexpr bool IsPackedFormat(DXGI_FORMAT a_format) { return a_format == DXGI_FORMAT_R8G8_B8G8_UNORM || a_format == DXGI_FORMAT_G8R8_G8B8_UNORM; }
}
