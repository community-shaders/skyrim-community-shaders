#pragma once

#include "RenderGraph/FrameClock.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace RenderGraph::Frame
{
	/**
	* @brief For state that moves on as its work is staged, since the same frame reads it: what puts it back when the work is dropped and never
	* runs. State that only later frames read needs none of this: change it in FrameAnchors::AfterSubmit. Render owner.
	*
	* Once a frame: put back what Lost gives, stage the work with Submitted's result for AfterSubmit, and Keep the state from before.
	*/
	template <class T>
	class StagedUndo
	{
	public:
		/** @brief What the newest Keep got, if that was in an earlier frame and its work was not submitted. Given once. */
		std::optional<T> Lost()
		{
			if (!before || frame == FrameClock::BeginFrame())
				return std::nullopt;
			return std::exchange(before, std::nullopt);
		}

		/** @brief Runs once the work staged next is submitted. It must not outlive this object. */
		[[nodiscard]] std::function<void()> Submitted()
		{
			return [this, work = ++newest] {
				if (work == newest)
					before.reset();
			};
		}

		void Keep(T a_before)
		{
			before = std::move(a_before);
			frame = FrameClock::BeginFrame();
		}

	private:
		std::optional<T> before;
		std::uint64_t frame = 0;
		std::uint64_t newest = 0;
	};
}
