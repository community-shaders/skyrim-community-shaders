#pragma once

// Memory write validation in native mode (BasicRHI::MemCheck, docs/development/render-graph.md "Memory write validation").
// ORG_MEMCHECK turns it on; builds without CS_ORG_MEMCHECK only log that the switch does nothing.

#include <cstdint>
#include <string>
#include <string_view>

namespace rhi
{
	class Device;
}

namespace RenderGraph::Memcheck
{
	/**
	 * @brief Installs the layer on the native Vulkan device when ORG_MEMCHECK asks for it. Call it right after the device is
	 * made, before anything copies the device.
	 */
	void Install(rhi::Device& a_device);

	/** @brief Logs that ORG_MEMCHECK is set on a backend the layer does not support yet. */
	void Unsupported(std::string_view a_backend);

	/** @brief The test command org.memcheck=<frames>: content checks for that many presents. False with a reason when it can't. */
	bool Arm(std::uint32_t a_frames, std::string& a_error);
}
