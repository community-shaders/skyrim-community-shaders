#pragma once

// Imports native images in the layout they rest in. The graph's ledgers carry an image's layout between executions, which needs exactly
// one graph resource per image. Raw imports of an image resting in GENERAL are shared in that layout.

#include "RenderGraph/BufferRef.h"
#include "RenderGraph/Native/NativeInterop.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>

#include <rhi.h>

namespace org
{
	class ExternalTextureResource;
	class Resource;
	struct TextureDescription;
	class VersionedTexture;
}

namespace RenderGraph
{
	/** @brief Nothing for a layout the graph has no equivalent of. */
	std::optional<rhi::ResourceLayout> HomeLayoutOf(VkImageLayout a_layout);
	/** @brief HomeLayoutOf's inverse. */
	VkImageLayout RestingLayoutOf(rhi::ResourceLayout a_home);

	/** @brief Null when the layout has no equivalent or the import fails. */
	rhi::ResourcePtr ImportRawImage(rhi::Device a_device, const NativeImageInfo& a_image, const char* a_name);

	/** @brief D3D12 only. Null on failure. */
	rhi::ResourcePtr ImportD3D12Resource(rhi::Device a_device, void* a_resource, const char* a_name);

	/** @brief Imports an image as a graph texture whose home state is its resting layout. It is registered in ImageRegistry, so a second live
	*  graph resource of the image is fatal; the caller retires it before the image can go. */
	std::shared_ptr<org::ExternalTextureResource> ImportGraphTexture(rhi::Device a_device, const NativeImageInfo& a_image,
		org::TextureDescription a_desc, const char* a_name);

	/** @brief A shader ref into a native buffer, whose import is shared and kept by a_keep. a_address, the ref's device address (0 when
	*  unknown), tells a reused handle from the buffer imported before. */
	BufferRef ImportBufferRef(rhi::Device a_device, std::uint64_t a_buffer, std::uint64_t a_offset, std::uint64_t a_bytes, std::uint64_t a_address,
		std::shared_ptr<const void>& a_keep, std::source_location a_where = std::source_location::current());
}
