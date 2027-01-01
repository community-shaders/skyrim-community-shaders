#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDescription.h"

#include <cstdint>

/**
* @brief Memory that only exists while something uses it: textures declared with ExistsFor are one texel while their use is off.
* The user calls Want in every frame it needs the memory, and holds its work until Held. The textures are then new, so they hold their
* birth value. The memory stays through short pauses, and goes after a long one or at a loading screen.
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

	/** @brief This frame and the next ones need the memory. Any thread. */
	void Want(Use a_use);

	/** @brief Whether this frame's revision has the memory. Render thread. */
	bool Held(Use a_use);

	/** @brief Whether a revision's values give the memory, for a client whose key follows it. */
	bool Has(const Inputs& a_inputs, Use a_use);

	Existence ExistsFor(Use a_use, Existence a_existence);

	/** @brief At each Begin: lets go of memory that was not wanted for a while. */
	void OnBegin(Kind a_kind);
}
