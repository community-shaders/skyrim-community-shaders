#pragma once

#include <OpenRenderGraph/Capture.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace Diagnostics::Sections
{
	/** @brief The mesh section's file with the object picture. */
	inline constexpr std::string_view kObjectPictureFile = "mesh/object-picture.bin";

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
	 * of a texel). A copy that is another file of the capture becomes a row of kind "elsewhere": the object
	 * picture, when a_hasObjectPicture says that the mesh section wrote it.
	 */
	ContentsFiles PackContents(const org::capture::ContentsRecord& a_record, bool a_hasObjectPicture);
}
