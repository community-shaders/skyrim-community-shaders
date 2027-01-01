#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Util::Spirv
{
	/**
	 * @brief The module without the Flat decoration on inputs that are PerVertexKHR too. DXC writes both for GetAttributeAtVertex, and AMD's
	 * Vulkan driver then loads the first vertex's value alone: the other two read as garbage.
	 */
	std::vector<uint32_t> PerVertexWithoutFlat(std::span<const uint32_t> a_module);
}
