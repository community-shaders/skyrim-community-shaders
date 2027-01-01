#include "Features/PhysicalSky/CloudTexture.h"

#include "RenderGraph/Native/Native.h"

#include <Resources/ExternalTextureResource.h>

CloudFile MakeCloudFile(winrt::com_ptr<ID3D11ShaderResourceView> a_view)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC view{};
	a_view->GetDesc(&view);
	winrt::com_ptr<ID3D11Resource> resource;
	a_view->GetResource(resource.put());

	auto file = std::make_shared<CloudFileTexture>();
	file->dimension = view.ViewDimension;
	file->format = view.Format;
	if (const auto volume = resource.try_as<ID3D11Texture3D>()) {
		D3D11_TEXTURE3D_DESC desc{};
		volume->GetDesc(&desc);
		file->width = desc.Width;
		file->height = desc.Height;
		file->mips = desc.MipLevels;
	} else if (const auto flat = resource.try_as<ID3D11Texture2D>()) {
		D3D11_TEXTURE2D_DESC desc{};
		flat->GetDesc(&desc);
		file->width = desc.Width;
		file->height = desc.Height;
		file->mips = desc.MipLevels;
	}

	struct Owned
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		std::shared_ptr<org::ExternalTextureResource> resource;
	};
	auto owned = std::make_shared<Owned>(std::move(a_view), RenderGraph::Engine::Native::ImmutableTextureOf(resource.get(), view.Format));
	if (!owned->resource)
		return nullptr;
	auto* graph = owned->resource.get();
	file->texture = FrameAnchors::Texture(std::shared_ptr<org::Resource>(std::move(owned), graph));
	return file;
}
