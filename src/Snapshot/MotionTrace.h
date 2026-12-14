#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <chrono>
#include <cstdint>
#include <string>

/**
* @brief The diagnostic capture's record of how even motion is: a row per game update (when it ran, how long it worked, the game time
* it stepped, the simulation step it carried, where the player and the camera stood) and a row per render (the snapshot it drew, both
* presentation clocks, the drawn eye). Off, each call costs one relaxed load.
*
* Compiled out with CS_DCLF_DIAGNOSTICS off: every call is empty.
*
* Uneven updates with even renders are the game thread's. Even updates whose shown_rate leaves 1 are the presentation clock's.
*/
namespace Snapshot::MotionTrace
{
#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline constexpr bool kBuilt = false;
#else
	inline constexpr bool kBuilt = true;
#endif

	/** @brief Starts recording, dropping an earlier recording. Any thread. */
	void Begin();

	/** @brief The recording as CSV text. */
	struct Trace
	{
		std::string updates;  // motion/updates.csv
		std::string renders;  // motion/renders.csv
		std::uint64_t updatesDropped = 0, rendersDropped = 0;
	};
	/** @brief Stops recording and returns it. Any thread. */
	Trace End();

	/** @brief Game thread: the update-rate cap held the update back this long. Counted into the next update's row. */
	void OnPaced(std::chrono::steady_clock::duration a_wait);
	/** @brief Game thread: a game update's snapshot is published, with the player's position at its capture. */
	void OnPublish(const FrameSnapshot& a_snapshot, const RE::NiPoint3& a_player);
	/** @brief Render owner: a render drew a_snapshot from a_eye, after PresentationClock::BeginRender. */
	void OnRender(const FrameSnapshot& a_snapshot, bool a_historyBreak, const RE::NiPoint3& a_eye);

#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline void Begin() {}
	inline Trace End() { return {}; }
	inline void OnPaced(std::chrono::steady_clock::duration) {}
	inline void OnPublish(const FrameSnapshot&, const RE::NiPoint3&) {}
	inline void OnRender(const FrameSnapshot&, bool, const RE::NiPoint3&) {}
#endif
}
