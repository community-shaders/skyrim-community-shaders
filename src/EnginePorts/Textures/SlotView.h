#pragma once

#include <d3d11.h>

#include <optional>

namespace RenderGraph::Engine::Textures
{
	/** @brief The part of a texture that a game shader reads through a view. Its slots are 2D textures and cubes. */
	struct SlotView
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};  // a 2D or cube view of those slices alone, with the view's format and mips
		UINT firstSlice = 0;
		UINT slices = 1;
	};

	/** @brief Of an array the first slice it shows, and of a cube array the first cube. None for a view that no game slot can read. */
	inline std::optional<SlotView> SlotViewOf(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_view)
	{
		SlotView out;
		out.desc.Format = a_view.Format;
		switch (a_view.ViewDimension) {
		case D3D11_SRV_DIMENSION_TEXTURE2D:
			out.desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			out.desc.Texture2D = a_view.Texture2D;
			return out;
		case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
			out.desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			out.desc.Texture2D = { a_view.Texture2DArray.MostDetailedMip, a_view.Texture2DArray.MipLevels };
			out.firstSlice = a_view.Texture2DArray.FirstArraySlice;
			return out;
		case D3D11_SRV_DIMENSION_TEXTURECUBE:
			out.desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			out.desc.TextureCube = a_view.TextureCube;
			out.slices = 6;
			return out;
		case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
			out.desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			out.desc.TextureCube = { a_view.TextureCubeArray.MostDetailedMip, a_view.TextureCubeArray.MipLevels };
			out.firstSlice = a_view.TextureCubeArray.First2DArrayFace;
			out.slices = 6;
			return out;
		default:
			return std::nullopt;
		}
	}
}
