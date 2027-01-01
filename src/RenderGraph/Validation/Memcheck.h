#pragma once

// Memory write validation (extern/BasicRHI/memcheck): checks that each pass writes only what it declares. extern/BasicRHI/SWITCHES.md has its
// switches. Builds without CS_ORG_MEMCHECK only log that ORG_MEMCHECK does nothing.

#include <cstdint>
#include <string>
#include <string_view>

#include <rhi.h>

namespace RenderGraph::Memcheck
{
	/** @brief Installs the layer when ORG_MEMCHECK asks for it. Right after the device is made, before anything copies it. */
	void Install(rhi::Device& a_device);

	/** @brief Logs that the layer does not support a_backend yet. */
	void Unsupported(std::string_view a_backend);

	/** @brief The test command org.memcheck=<frames>: content checks for that many presents. */
	bool Arm(std::uint32_t a_frames, std::string& a_error);

	/** @brief a_buffer is a feedback buffer (UndeclaredAccess::NoteHostFeedback's contract). Any thread. */
	void DeclareFeedback(const rhi::ResourceHandle& a_buffer);
}
