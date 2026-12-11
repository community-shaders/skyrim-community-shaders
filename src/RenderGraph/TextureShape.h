#pragma once

#include <d3d11.h>

#include <Resources/TextureDescription.h>
#include <rhi.h>

#include <cstdint>
#include <optional>

struct DxvkOrgInteropTextureWrap;

namespace RenderGraph
{
	/**
	* @brief A texture as D3D11 describes it. GraphResources' twins, the engine textures and native's texture requests all describe
	* their textures with it, and build their graph descriptions, images and D3D11 wraps from it (DescribeTexture, ImageDescOf, WrapOf).
	*/
	struct TextureShape
	{
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		UINT width = 1;
		UINT height = 1;
		UINT depthOrArraySize = 1;  // the depth of a 3D texture, the array size of a 1D or 2D one (six per cube)
		UINT mips = 1;              // 0: the whole chain, as in D3D11
		UINT samples = 1;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
		UINT bindFlags = 0;  // D3D11_BIND_*
		UINT cpuAccess = 0;  // D3D11_CPU_ACCESS_*
		UINT miscFlags = 0;  // D3D11_RESOURCE_MISC_*
		bool array = false;  // array views even with one slice

		static TextureShape Of(const D3D11_TEXTURE1D_DESC& a_desc);
		static TextureShape Of(const D3D11_TEXTURE2D_DESC& a_desc);
		static TextureShape Of(const D3D11_TEXTURE3D_DESC& a_desc);
		/** @brief A wrap's texture, with no CPU access. Zero sizes, mips and samples read as one. */
		static TextureShape Of(const DxvkOrgInteropTextureWrap& a_wrap);

		bool Is1D() const { return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D; }
		bool Is3D() const { return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D; }
		bool IsCube() const { return (miscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0; }
		bool IsDepth() const { return (bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0; }
		/** @brief A 3D texture's depth, else 1. */
		UINT Depth() const { return Is3D() ? depthOrArraySize : 1u; }
		/** @brief A 1D or 2D texture's slices (six per cube), at least 1; 1 for a 3D texture. */
		UINT Slices() const { return Is3D() ? 1u : (depthOrArraySize ? depthOrArraySize : 1u); }
		/** @brief The mip count, the whole chain when mips is 0. */
		UINT MipCount() const;
	};

	/** @brief The formats of a texture's graph description. A view is present when its format is set. */
	struct TextureViews
	{
		rhi::Format image = rhi::Format::Unknown;
		std::optional<rhi::Format> srv;
		std::optional<rhi::Format> uav;  // also a CPU-side UAV, so a pass can clear it as D3D11 clears its UAVs
		std::optional<rhi::Format> rtv;
		std::optional<rhi::Format> dsv;
		unsigned short channels = 0;
	};

	/** @brief Which image entries a description lists: a PixelBuffer reads one per slice and mip, an external texture one per mip. */
	enum class ImageEntries : std::uint8_t
	{
		PerSliceAndMip,
		PerMip,
	};

	/** @brief The graph's description of a_shape with a_views, never aliased, in Undefined, whose contents live a_lifetime. */
	org::TextureDescription DescribeTexture(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, const TextureViews& a_views, ImageEntries a_entries);

	/**
	* @brief A device-local BasicRHI image of a_shape in a_format, allowing the views its bind flags name, whose contents live a_lifetime.
	* a_name must outlive the call.
	*/
	rhi::ResourceDesc ImageDescOf(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, rhi::Format a_format, const char* a_name);

	/** @brief What a D3D11 wrap of an image of a_shape describes (DXVK's or native's). */
	DxvkOrgInteropTextureWrap WrapOf(const TextureShape& a_shape);
}
