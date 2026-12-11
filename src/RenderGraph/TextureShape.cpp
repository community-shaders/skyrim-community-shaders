// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/TextureShape.h"

#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/DxvkOrgInterop.h"

#include <algorithm>

namespace RenderGraph
{
	TextureShape TextureShape::Of(const D3D11_TEXTURE1D_DESC& a_desc)
	{
		return { D3D11_RESOURCE_DIMENSION_TEXTURE1D, a_desc.Width, 1u, a_desc.ArraySize, a_desc.MipLevels, 1u, a_desc.Format, a_desc.Usage, a_desc.BindFlags,
			a_desc.CPUAccessFlags, a_desc.MiscFlags };
	}

	TextureShape TextureShape::Of(const D3D11_TEXTURE2D_DESC& a_desc)
	{
		return { D3D11_RESOURCE_DIMENSION_TEXTURE2D, a_desc.Width, a_desc.Height, a_desc.ArraySize, a_desc.MipLevels, a_desc.SampleDesc.Count, a_desc.Format,
			a_desc.Usage, a_desc.BindFlags, a_desc.CPUAccessFlags, a_desc.MiscFlags };
	}

	TextureShape TextureShape::Of(const D3D11_TEXTURE3D_DESC& a_desc)
	{
		return { D3D11_RESOURCE_DIMENSION_TEXTURE3D, a_desc.Width, a_desc.Height, a_desc.Depth, a_desc.MipLevels, 1u, a_desc.Format, a_desc.Usage,
			a_desc.BindFlags, a_desc.CPUAccessFlags, a_desc.MiscFlags };
	}

	TextureShape TextureShape::Of(const DxvkOrgInteropTextureWrap& a_wrap)
	{
		return { static_cast<D3D11_RESOURCE_DIMENSION>(a_wrap.dimension), a_wrap.width, a_wrap.height, (std::max)(a_wrap.depthOrArraySize, 1u),
			(std::max)(a_wrap.mipLevels, 1u), (std::max)(a_wrap.sampleCount, 1u), static_cast<DXGI_FORMAT>(a_wrap.format), D3D11_USAGE_DEFAULT, a_wrap.bindFlags, 0,
			a_wrap.miscFlags };
	}

	UINT TextureShape::MipCount() const
	{
		return mips ? mips : DxgiFormats::FullMipCount(width, Is1D() ? 1u : height, Depth());
	}

	org::TextureDescription DescribeTexture(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, const TextureViews& a_views, ImageEntries a_entries)
	{
		const bool cube = a_shape.IsCube();
		const UINT slices = a_shape.Slices();
		const UINT mips = a_shape.MipCount();
		org::TextureDescription desc{};
		desc.contentLifetime = a_lifetime;
		desc.type = a_shape.Is3D() ? rhi::ResourceType::Texture3D : rhi::ResourceType::Texture2D;
		desc.format = a_views.image;
		desc.channels = a_views.channels;
		desc.isCubemap = cube;
		desc.arraySize = cube ? (std::max)(slices / 6, 1u) : slices;
		desc.isArray = a_shape.array || slices > (cube ? 6u : 1u);
		desc.depth = a_shape.Depth();
		desc.sampleCount = static_cast<std::uint8_t>((std::max)(a_shape.samples, 1u));
		desc.hasSRV = a_views.srv.has_value();
		desc.srvFormat = a_views.srv.value_or(rhi::Format::Unknown);
		desc.hasUAV = a_views.uav.has_value();
		desc.uavFormat = a_views.uav.value_or(rhi::Format::Unknown);
		desc.hasNonShaderVisibleUAV = desc.hasUAV;
		desc.hasRTV = a_views.rtv.has_value();
		desc.rtvFormat = a_views.rtv.value_or(rhi::Format::Unknown);
		desc.hasDSV = a_views.dsv.has_value();
		desc.dsvFormat = a_views.dsv.value_or(rhi::Format::Unknown);
		for (UINT slice = 0; slice < (a_entries == ImageEntries::PerMip ? 1u : slices); ++slice)
			for (UINT mip = 0; mip < mips; ++mip)
				desc.imageDimensions.push_back({ (std::max)(a_shape.width >> mip, 1u), (std::max)(a_shape.height >> mip, 1u), 0, 0 });
		return desc;
	}

	rhi::ResourceDesc ImageDescOf(rhi::ContentLifetime a_lifetime, const TextureShape& a_shape, rhi::Format a_format, const char* a_name)
	{
		rhi::ResourceDesc desc{};
		desc.contentLifetime = a_lifetime;
		desc.type = a_shape.Is3D() ? rhi::ResourceType::Texture3D : a_shape.Is1D() ? rhi::ResourceType::Texture1D : rhi::ResourceType::Texture2D;
		desc.heapType = rhi::HeapType::DeviceLocal;
		std::uint32_t flags = rhi::RF_None;
		if (a_shape.bindFlags & D3D11_BIND_RENDER_TARGET)
			flags |= rhi::RF_AllowRenderTarget;
		if (a_shape.bindFlags & D3D11_BIND_DEPTH_STENCIL)
			flags |= rhi::RF_AllowDepthStencil;
		if (a_shape.bindFlags & D3D11_BIND_UNORDERED_ACCESS)
			flags |= rhi::RF_AllowUnorderedAccess;
		if (a_shape.IsCube())
			flags |= rhi::RF_TextureCubeCompatible;
		desc.resourceFlags = static_cast<rhi::ResourceFlags>(flags);
		desc.debugName = a_name;
		desc.texture.format = a_format;
		desc.texture.width = a_shape.width;
		desc.texture.height = a_shape.height;
		desc.texture.depthOrLayers = static_cast<std::uint16_t>(a_shape.Is3D() ? a_shape.Depth() : a_shape.Slices());
		desc.texture.mipLevels = static_cast<std::uint16_t>(a_shape.MipCount());
		desc.texture.sampleCount = (std::max)(a_shape.samples, 1u);
		return desc;
	}

	DxvkOrgInteropTextureWrap WrapOf(const TextureShape& a_shape)
	{
		DxvkOrgInteropTextureWrap wrap{};
		wrap.dimension = static_cast<std::uint32_t>(a_shape.dimension);
		wrap.width = a_shape.width;
		wrap.height = a_shape.height;
		wrap.depthOrArraySize = (std::max)(a_shape.depthOrArraySize, 1u);
		wrap.mipLevels = a_shape.MipCount();
		wrap.format = static_cast<std::uint32_t>(a_shape.format);
		wrap.sampleCount = (std::max)(a_shape.samples, 1u);
		wrap.bindFlags = a_shape.bindFlags;
		wrap.miscFlags = a_shape.miscFlags;
		return wrap;
	}
}
