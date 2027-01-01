#pragma once

#include <d3d11.h>

#include <Resources/TextureDescription.h>
#include <rhi.h>

#include <cstdint>
#include <optional>

struct NativeTextureWrap;

namespace RenderGraph
{
	/** @brief A texture as D3D11 describes it. Graph descriptions, images and D3D11 wraps are built from it. */
	struct TextureShape
	{
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		UINT width = 1;
		UINT height = 1;
		UINT depthOrArraySize = 1;  // six per cube
		UINT mips = 1;              // 0: the whole chain, as in D3D11
		UINT samples = 1;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
		UINT bindFlags = 0;
		UINT cpuAccess = 0;
		UINT miscFlags = 0;
		bool array = false;  // array views even with one slice

		static TextureShape Of(const D3D11_TEXTURE1D_DESC& a_desc);
		static TextureShape Of(const D3D11_TEXTURE2D_DESC& a_desc);
		static TextureShape Of(const D3D11_TEXTURE3D_DESC& a_desc);
		/** @brief No CPU access. Zero sizes, mips and samples read as one. */
		static TextureShape Of(const NativeTextureWrap& a_wrap);

		bool Is1D() const { return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D; }
		bool Is3D() const { return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D; }
		bool IsCube() const { return (miscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0; }
		bool IsDepth() const { return (bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0; }
		UINT Depth() const { return Is3D() ? depthOrArraySize : 1u; }
		UINT Slices() const { return Is3D() ? 1u : (depthOrArraySize ? depthOrArraySize : 1u); }
		UINT MipCount() const;
	};

	/** @brief A view is present when its format is set. */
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

	/** @brief Never aliased, in Undefined. */
	org::TextureDescription DescribeTexture(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, const TextureViews& a_views, ImageEntries a_entries);

	/** @brief A device-local image that allows the views its bind flags name. a_name must outlive the call. */
	rhi::ResourceDesc ImageDescOf(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, rhi::Format a_format, const char* a_name);

	NativeTextureWrap WrapOf(const TextureShape& a_shape);
}
