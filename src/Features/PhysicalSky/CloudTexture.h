#pragma once

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

/** @brief A generated cloud map. The graph drops a map that no one holds. */
using CloudMap2D = std::shared_ptr<const GraphResources::Texture2D>;
using CloudMap3D = std::shared_ptr<const GraphResources::Texture3D>;

/** @brief A texture read from a file. It never changes. */
struct CloudFileTexture
{
	FrameAnchors::Texture texture;  // each copy keeps the memory
	D3D11_SRV_DIMENSION dimension = D3D11_SRV_DIMENSION_UNKNOWN;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	std::uint32_t width = 0, height = 0, mips = 0;
};
using CloudFile = std::shared_ptr<const CloudFileTexture>;

/** @brief On a worker, since it waits for the upload. Null when the graph cannot take the texture. */
CloudFile MakeCloudFile(winrt::com_ptr<ID3D11ShaderResourceView> a_view);

/** @brief A generated map or a file texture, which it holds. An empty one reads zero. */
struct CloudTexture
{
	std::shared_ptr<const GraphResources::Resource> map;
	CloudFile file;

	CloudTexture() = default;
	CloudTexture(std::nullptr_t) {}
	CloudTexture(CloudMap2D a_map) :
		map(std::move(a_map)) {}
	CloudTexture(CloudMap3D a_map) :
		map(std::move(a_map)) {}
	CloudTexture(CloudFile a_file) :
		file(std::move(a_file)) {}

	explicit operator bool() const { return map || file; }
	bool operator==(const CloudTexture&) const = default;
};
