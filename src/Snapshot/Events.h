#pragma once

#include <cstdint>

// Free of engine types, for the CPU test of the merging (tests/DrawcallLimitFixCPU/SnapshotEventsTests.cpp).
namespace Snapshot
{
	struct Events
	{
		bool breaksHistory = false;     // a camera cut, a teleport, or a loading screen's start or end since the previous snapshot
		std::uint32_t gameUpdates = 1;  // the game updates this snapshot stands for: 0 for a frame-only one, more with replaced snapshots folded in
		float gameDelta = 0.0f;         // the game time they advanced

		void MergeOlder(const Events& a_older)
		{
			breaksHistory |= a_older.breaksHistory;
			gameUpdates += a_older.gameUpdates;
			gameDelta += a_older.gameDelta;
		}
	};
}
