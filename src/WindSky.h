#pragma once

#include "Snapshot/FrameSnapshot.h"
#include "Wind.h"

namespace Wind
{
	/** @brief The sky's wind and the two weathers' wind data, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::Wind;

		SkyState sky;
		bool operator==(const Block&) const = default;
	};

	/** @brief Registered with Snapshot::RegisterCapture. Game thread. */
	void Capture(Snapshot::Builder& a_builder);
}
