#pragma once

// The native device and its resources as Vulkan handles. On D3D12 an ID3D12Resource goes where the VkImage or VkBuffer does.
// volk brings the Vulkan headers and must be the first of them in every file.

#include <cstdint>

#include <volk.h>

/** @brief For profilers and vendor SDKs. */
struct NativeVulkanDeviceInfo
{
	PFN_vkGetInstanceProcAddr getInstanceProcAddr;
	VkInstance instance;
	std::uint32_t instanceApiVersion;
	VkPhysicalDevice physicalDevice;
	VkDevice device;
	VkQueue graphicsQueue;
	std::uint32_t graphicsQueueFamily;
	bool mutableDescriptors;  // the GPU has VK_EXT_mutable_descriptor_type
};

enum class NativeResourceKind : std::uint32_t
{
	None,
	Buffer,
	Image,
};

struct NativeBufferInfo
{
	std::uint64_t buffer;  // the ID3D12Resource* on D3D12. A D3D11 buffer can be a range of a shared one
	VkDeviceSize offset;
	VkDeviceSize size;
	VkDeviceAddress address;  // of the range's first byte
	VkBufferUsageFlags usage;
};

struct NativeImageInfo
{
	VkImage image;  // the ID3D12Resource* on D3D12, so ask Backend before any Vulkan call
	VkImageType type;
	VkFormat format;
	VkImageCreateFlags flags;
	VkExtent3D extent;
	std::uint32_t mipLevels;
	std::uint32_t arrayLayers;
	VkSampleCountFlagBits samples;
	VkImageUsageFlags usage;
	VkImageLayout layout;      // between uses
	VkImageViewType viewType;  // the SRV's, or the whole image for a texture
	VkFormat viewFormat;
	VkComponentMapping components;
	VkImageSubresourceRange subresourceRange;
};

/** @brief What is behind a D3D11 buffer, texture or SRV (Native::DescribeResource). */
struct NativeResourceInfo
{
	NativeResourceKind kind;
	NativeBufferInfo buffer;
	NativeImageInfo image;
};

/** @brief An image to put under a D3D11 texture (Native::WrapTexture). */
struct NativeTextureWrap
{
	std::uint32_t dimension;  // D3D11_RESOURCE_DIMENSION_TEXTURE2D or _TEXTURE3D
	std::uint32_t width;
	std::uint32_t height;
	std::uint32_t depthOrArraySize;  // six per cube
	std::uint32_t mipLevels;
	std::uint32_t format;  // typed: views of another format need VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT on the image
	std::uint32_t sampleCount;
	std::uint32_t bindFlags;  // D3D11_BIND_*
	std::uint32_t miscFlags;  // only D3D11_RESOURCE_MISC_TEXTURECUBE
	VkImage image;
};
