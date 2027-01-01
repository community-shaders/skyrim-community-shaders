#pragma once

#include <cstdint>
#include <vector>

/**
* @brief The render and display sizes of the session. A pass can keep a value from an earlier size, so the diagnostic capture compares
* what it finds against the sizes used. When each was in use is in the capture's history/events.tsv. Any thread.
*/
namespace RenderGraph::Frame::SizeHistory
{
	struct Size
	{
		std::uint32_t width = 0, height = 0;
		bool operator==(const Size&) const = default;
		explicit operator bool() const { return width && height; }
	};

	void NoteRender(Size a_size);
	void NoteDisplay(Size a_size);

	/** @brief The newest one. Lock free. */
	Size Render();
	Size Display();

	struct History
	{
		Size render, display;
		std::vector<Size> renderSizes, displaySizes;  // the first 64 distinct ones of the session, in order of first use
	};
	History Take();
}
