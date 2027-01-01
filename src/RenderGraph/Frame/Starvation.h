#pragma once

#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/FrameClock.h"

#include <ORGModuleServices/Async/StarvationWatch.h>

#include <cstdint>
#include <string_view>

namespace RenderGraph::Frame
{
	/**
	* @brief Work that is asked for again and again with no new input never lands: a schedule bug, not a wait. Past kStarvedAfter misses since
	* the last input, a miss is a TapError::Starved, and the count starts again. One thread owns a watch.
	*/
	class StarvationWatch : public org::async::StarvationWatch
	{
	public:
		static constexpr std::uint64_t kStarvedAfter = 4 * FrameClock::kSlots;

		/** @brief a_what names the watched work in the tap error. */
		explicit StarvationWatch(std::string_view a_what);

		/** @brief Returns whether this miss was the tap error. */
		bool NoteMiss(std::string_view a_why, SegmentId a_segment = SegmentId::Count)
		{
			return org::async::StarvationWatch::NoteMiss(a_why, static_cast<std::uint64_t>(a_segment));
		}
	};
}
