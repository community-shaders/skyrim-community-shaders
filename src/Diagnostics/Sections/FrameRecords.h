#pragma once

// What frame/ and frame/b/ share: the request for one frame's submissions, and its files. Includers must include <rhi_interop_vulkan.h> first.

#include "SectionsInternal.h"

#include <OpenRenderGraph/Capture.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics::Sections
{
	/** @brief Cancels the running one, which ReleaseFrameCapture then ends. Render thread. */
	void DropFrameCapture();

	/** @brief An epoch's name for a reader. Any thread. */
	std::string EpochName(std::uint32_t a_epoch);
	/** @brief The request for one frame's submissions, with Community Shaders' keys. */
	org::capture::Request FrameRequest(const Capture::Keys& a_keys, std::uint64_t a_renderFrame);
	/** @brief The manifest's line for a taken frame. */
	std::string FrameNote(const org::capture::FrameRecord& a_record);
	void WriteFiles(Capture::Writer& a_writer, const std::vector<org::capture::FrameRecord::File>& a_files, std::string_view a_folder, std::string_view a_section);
	/** @brief The frame of frame/, null once its files are written. Render thread. */
	std::shared_ptr<const org::capture::FrameRecord> PlayedFrame();
}
