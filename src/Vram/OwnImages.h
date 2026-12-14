#pragma once

#include <rhi.h>

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief The images CS makes with a memory allocation of their own (a committed resource), outside ORG's tracked resources: the
 * exported textures of GraphResources and the guest's engine textures. Native mode's are Native::OwnImages. Without this list the
 * VRAM attribution knows only that the device allocated them.
 */
namespace Vram
{
	struct OwnImage
	{
		std::string name;
		std::string detail;  // extent, mips and format
		std::uint64_t bytes = 0;
	};

	/** @brief Device::CreateCommittedResource for an image, listed under its debug name until a_out and what took it over let go. Any thread. */
	rhi::Result CreateOwnImage(rhi::Device a_device, const rhi::ResourceDesc& a_desc, rhi::ResourcePtr& a_out);

	/** @brief Those alive now. Any thread. */
	std::vector<OwnImage> OwnImages();
}
