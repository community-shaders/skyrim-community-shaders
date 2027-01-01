#pragma once

#include <string_view>

namespace rhi
{
	class Device;
}

namespace RenderGraph
{
	/**
	 * @brief Stops the game when the render graph's device lacks a feature that nothing stands in for. The message names the GPU, the mode
	 * and each missing feature, and says how to switch modes. Call right after the device is created.
	 */
	void RequireDeviceFeatures(const rhi::Device& a_device);

	/** @brief Stops the game when the graphics mode could not create its device, with the same advice. */
	[[noreturn]] void DeviceCreationFailed(std::string_view a_gpu, std::string_view a_why);
}
