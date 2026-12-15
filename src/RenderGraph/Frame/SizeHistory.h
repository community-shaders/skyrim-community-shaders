#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
* @brief The session's changes of render size, dynamic ratios, upscaler, quality, display size and frame generation, always kept.
*
* A value a pass kept from an earlier size can show long after the change, so the diagnostic capture compares what it finds against
* every size the session used. Fed by the frame variables' writes (Frame/Variables.cpp). Any thread.
*/
namespace RenderGraph::Frame::SizeHistory
{
	struct Size
	{
		std::uint32_t width = 0, height = 0;
		bool operator==(const Size&) const = default;
		explicit operator bool() const { return width && height; }
	};

	struct Change
	{
		std::uint64_t frame = 0;  // State::frameCount at the write
		double seconds = 0.0;     // since the first change
		std::string variable;     // the frame variable's name
		std::string change;       // "old -> new"
		std::string writer;
	};

	/** @brief Whether changes of this frame variable are kept. */
	bool Tracks(std::string_view a_variable);

	/** @brief A tracked variable changed. The first changes and the newest ones are kept. */
	void Note(std::string_view a_variable, std::string a_change, std::string_view a_writer);

	/** @brief The render or the display size is a_size from now on. Called before its Note. */
	void NoteSize(bool a_display, Size a_size);

	/** @brief The newest sizes. Lock free. */
	Size Render();
	Size Display();

	struct History
	{
		Size render, display;
		std::vector<Size> renderSizes;  // every distinct render size of the session in order of first use, the current one included
		std::vector<Change> changes;
		std::uint64_t dropped = 0;  // changes between the first and the newest ones that were let go
	};
	History Take();
}
