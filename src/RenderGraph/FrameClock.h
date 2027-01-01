#pragma once

#include <ORGModuleServices/Async/FrameClock.h>

#include <cstdint>

class RenderGraphRuntime;

namespace RenderGraph
{
	/**
	* @brief The one frame clock. RenderGraphRuntime moves it, any thread reads it.
	* - beginFrame moves at each Renderer::Begin, before the frame driver's OnBegin. 0 before the first.
	* - slot is beginFrame's frame slot, which selects the published copy and the latch regions.
	* - presentSerial is the present the render thread's work goes to. It starts at 1 and moves at each sealed present.
	* - gpuCompleted is the newest beginFrame that the GPU has finished with every frame before it. 0 before the first.
	*/
	class FrameClock
	{
	public:
		/** @brief The frames the graph's work may run behind the render thread. */
		static constexpr std::uint32_t kSlots = 4;

		using Reading = org::async::FrameClock::Reading;

		static std::uint64_t BeginFrame() { return clock.BeginFrame(); }
		static std::uint32_t Slot() { return clock.Slot(); }
		static std::uint32_t SlotOf(std::uint64_t a_frame) { return static_cast<std::uint32_t>(a_frame % kSlots); }
		static std::uint64_t PresentSerial() { return clock.PresentSerial(); }
		static std::uint64_t GpuCompleted() { return clock.GpuCompleted(); }

		/** @brief Each is read on its own, so they may straddle a move on another thread. */
		static Reading Read() { return clock.Read(); }

	private:
		friend class ::RenderGraphRuntime;

		static inline org::async::FrameClock clock{ kSlots };
	};
}
