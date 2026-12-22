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
	 * @brief The files of a_record in the layout that the zip compresses best. The same bytes are stored once. A texture's bytes are
	 * stored as differences to the row above, split by their place in the texel, with a last row that is cut short as it is. "packed" in
	 * the copy's row has the bytes of a row and of a texel, and tools/capture/frame.py puts them back. A copy that another file of the capture shows becomes a row of kind "elsewhere".
	 */
	ContentsFiles PackContents(const org::capture::ContentsRecord& a_record);
}
