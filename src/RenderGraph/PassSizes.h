#pragma once

#include "RenderGraph/Frame/SizeHistory.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

/**
* @brief What each graph pass was given when it was recorded: render areas, viewports, scissors, group counts, copies and push
* constants, with the render and display size of that moment.
*
* Most recordings are kept across frames, so they are noted whenever they are made (a revision, a build or a pass that starts or stops
* running, never each frame). A recording made for one frame is noted only while a capture watches. The header stays free of ORG includes.
*/
namespace RenderGraph::PassSizes
{
	struct Command
	{
		enum class Kind : std::uint8_t
		{
			Area,  // a render pass's area
			Viewport,
			Scissor,
			Dispatch,  // group counts
			Copy,
			Indirect,  // counts in a buffer: the host-written block and offset when known
		};
		Kind kind = Kind::Area;
		bool draw = false;                  // Indirect: a draw's counts
		std::int32_t x = 0, y = 0;          // the area's corner
		std::uint32_t a = 0, b = 0, c = 0;  // width and height, or the three group counts
		std::uint32_t offset = 0;           // Indirect: the counts' place in block
		std::string block;                  // Indirect: the block's name, empty when the GPU or another host buffer holds the counts
		bool operator==(const Command&) const = default;
	};

	struct Note
	{
		std::string pass;
		bool kept = true;                          // submitted again for later frames, so it may be older than the frame's sizes
		bool ran = true;                           // it ran while watched. Always true for a pass that cannot skip a frame by itself
		std::uint64_t frame = 0;                   // when it was recorded
		Frame::SizeHistory::Size render, display;  // the newest sizes then
		std::vector<Command> commands;
		std::vector<std::vector<std::uint32_t>> constants;  // push blocks as given
		bool cut = false;                                   // the pass recorded more than is kept
	};

	/** @brief Starts noting. Once, before the graphs record. */
	void Install();

	/** @brief Whether recordings made for one frame are noted, and which passes run. Starting drops the last watch's. Any thread. */
	void Watch(bool a_on);

	/**
	 * @brief Every pass's recordings, the newest of each kind of content first, at most kVariants a pass. A pass keeps one recording
	 * per frame kind and size it met, so an older one may still be the one in use. Any thread.
	 */
	inline constexpr std::size_t kVariants = 4;
	std::vector<Note> Take();
}
