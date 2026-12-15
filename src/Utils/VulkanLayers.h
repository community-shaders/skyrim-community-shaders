#pragma once

namespace Util::VulkanLayers
{
	/**
	 * @brief Find an implicit Vulkan layer in the registry by its manifest's file name, ignoring case.
	 * @return The manifest's full path, or an empty path when no such layer is registered.
	 */
	std::filesystem::path FindImplicitManifest(std::wstring_view a_fileName);

	/**
	 * @brief Leave RTSS's layer out of this session when another program blocks it, as every Vulkan call it hooks would then wait
	 * forever. Call before the process creates its first Vulkan instance. Only the first call does anything.
	 */
	void SkipBlockedRtssLayer();
}  // namespace Util::VulkanLayers
