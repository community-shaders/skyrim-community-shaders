#pragma once

#include <string_view>

namespace rhi
{
	class Device;
}

namespace RenderGraph
{
	/**
	 * @brief Stops the game when the render graph's device lacks a feature that nothing stands in for
	 * (rhi::Device::MissingRequiredFeatures, with CS's own requirements). The message names the GPU, the graphics mode and each
	 * missing feature, and says how to switch modes. Logs one line when every check passes.
	 * Call once per device, right after it is created or adopted and before any graph work.
	 */
	void RequireDeviceFeatures(const rhi::Device& a_device);

	/**
	 * @brief Stops the game when native mode could not create its device on a_gpu, with a_why and the same advice as
	 * RequireDeviceFeatures.
	 */
	[[noreturn]] void DeviceCreationFailed(std::string_view a_gpu, std::string_view a_why);
}
