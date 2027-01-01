#pragma once

namespace Util::VulkanLayers
{
	/** @brief The full path of an implicit Vulkan layer's manifest by its file name, ignoring case. Empty when none is registered. */
	std::filesystem::path FindImplicitManifest(std::wstring_view a_fileName);

	/**
	 * @brief Leave RTSS's layer out of this session when another program blocks it, as every Vulkan call it hooks would then wait
	 * forever. Call before the process creates its first Vulkan instance. Only the first call does anything.
	 */
	void SkipBlockedRtssLayer();
}  // namespace Util::VulkanLayers
