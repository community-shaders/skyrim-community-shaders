#pragma once

#include "SceneRenderer/Render/Resources/TableSizes.h"

#include <atomic>
#include <cstdint>

namespace SceneRenderer::Draws
{
	/**
	 * @brief The pose groups the scene's set must hold. The depth phases also count the groups that found no room, so one frame's count
	 * (CountReadback) gives the whole demand.
	 */
	class FoliageDemand
	{
	public:
		/** @brief Render thread. The pose groups a colour run counted, once per run. */
		void Note(std::uint32_t a_wanted);

		/** @brief Any thread. The snapshot builder looks again when they move (VolatileInputs). */
		std::uint32_t Groups() const { return groups.load(std::memory_order_relaxed); }

	private:
		TableSizes::PoseDemand demand;  // render thread
		std::atomic<std::uint32_t> groups{ TableSizes::kPoseGroupStep };
	};
}
