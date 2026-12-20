#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDescription.h"

#include <cstdint>

/**
* @brief Memory that only exists while something uses it. A use is one bit of the frame variable Vars::MemoryDemands, and the
* textures declared with ExistsFor are one texel while its bit is off.
*
* The user calls Want in every frame it needs the memory, and holds its work until Held. Held turns on with the revision
* that has the full-size textures. Those are new, so they hold their birth value or nothing. The memory stays through short
* pauses, and goes after a long one or at a loading screen.
*/
namespace RenderGraph::Frame::MemoryDemand
{
	enum class Use : std::uint8_t
	{
		Lightning,  // Physical Sky's lightning masks and channels
		Clouds,     // Physical Sky's full-resolution volumetric cloud targets
		Book,       // the book menu's page targets and their depth-stencil
		LocalMap,   // the local map's two targets
		Count
	};

	/** @brief Any thread. a_use needs its memory in this frame and the next ones. */
	void Want(Use a_use);

	/** @brief Render thread. Whether this frame's revision has a_use's memory. */
	bool Held(Use a_use);

	/** @brief Whether a revision's values give a_use its memory. For a client whose key follows the memory. */
	bool Has(const Inputs& a_inputs, Use a_use);

	/** @brief a_existence, and only while a_use has its memory. */
	Existence ExistsFor(Use a_use, Existence a_existence);

	/** @brief The frame driver's, at each Begin: lets go of memory that was not wanted for a while. */
	void OnBegin(Kind a_kind);
}
