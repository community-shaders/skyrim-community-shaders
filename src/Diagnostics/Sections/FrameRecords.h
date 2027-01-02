#pragma once

// Shared by frame/ and frame/b/.

#include "SectionsInternal.h"

#include <OpenRenderGraph/Capture.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics::Sections
{
	/** @brief Takes one frame. Render thread. */
	class FrameTake
	{
	public:
		/** @brief The next frame is the taken one. */
		void Begin(const Capture::Keys& a_keys);
		/** @brief Every Present. True once there is a record, or a failure that says why not. a_last: the last call. */
		bool Poll(bool a_last);
		void Cancel();
		bool Running() const { return running; }

		std::shared_ptr<const org::capture::FrameRecord> record;
		std::string failure;

	private:
		bool running = false;
	};

	/** @brief Any thread. */
	std::string EpochName(std::uint32_t a_epoch);
	/** @brief The manifest's line for a taken frame. */
	std::string FrameNote(const org::capture::FrameRecord& a_record);
	void WriteFiles(Capture::Writer& a_writer, const std::vector<org::capture::FrameRecord::File>& a_files, std::string_view a_folder, std::string_view a_section);
	/** @brief The frame of frame/, null once its files are written. Render thread. */
	std::shared_ptr<const org::capture::FrameRecord> PlayedFrame();
}
