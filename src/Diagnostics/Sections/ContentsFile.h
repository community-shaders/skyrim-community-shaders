#pragma once

#include <OpenRenderGraph/Capture.h>

#include <cstdint>
#include <vector>

namespace Diagnostics::Sections
{
	/** @brief contents.jsonl and contents.bin as the capture's zip has them. */
	struct ContentsFiles
	{
		std::vector<org::capture::FrameRecord::File> files;
		std::uint32_t repeats = 0;    // copies with the bytes of another
		std::uint32_t elsewhere = 0;  // copies that are other files of the capture
	};

	/**
	 * @brief The files of a_record in the layout that the zip compresses best; tools/capture/frame.py undoes it. The same bytes are stored
	 * once. A texture is stored as differences to the row above, split by the bytes' place in the texel ("packed" has the bytes of a row and
	 * of a texel). A copy that is another file of the capture becomes a row of kind "elsewhere".
	 */
	ContentsFiles PackContents(const org::capture::ContentsRecord& a_record);
}
