#pragma once

#include <Render/FrameArena.h>
#include <Render/RunRef.h>
#include <Render/RunSlots.h>

#include <cstdint>
#include <memory>
#include <string_view>

namespace RenderGraph
{
	/** @brief An oversize region of the runtime's frame arena, with a chunk to itself. */
	using Staging = std::shared_ptr<const org::FrameArena::Region>;

	/**
	 * @brief A staging region of at least a_bytes for a client's per-run CPU data. It starts at its chunk's first byte and is not zeroed.
	 * The recording that reads it must be its last holder (`a_recording.Retain(frame)`), so it comes back once the GPU is done with it.
	 * Acquire it before submitting any batch that reads it: a submitted batch cannot read memory made later. Fatal when it cannot be made.
	 * Any thread.
	 */
	Staging AcquireStaging(std::string_view a_area, std::uint64_t a_bytes);

	/** @brief Every live RunSlots, so a stage's commit can move its staging run's values onto the run it submits. */
	using RunSlotsRegistry = org::RunSlotsRegistry;

	/** @brief One value per run, stored by a client's commit and taken by the pass that records that run. */
	template <class T>
	using RunSlots = org::RunSlots<T>;
}
