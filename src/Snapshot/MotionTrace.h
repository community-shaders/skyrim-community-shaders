#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <chrono>
#include <cstdint>
#include <string>

/**
* @brief The diagnostic capture's record of how even motion is: a row per game update (when it ran, how long it worked, the game time
* it stepped, the simulation step it carried, where the player and the camera stood) and a row per render (the snapshot it drew, both
* presentation clocks, the drawn eye), and first-person rows (OnFirstPerson). Off, each call costs one relaxed load.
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
		std::string renders;      // motion/renders.csv
		std::string firstPerson;  // motion/firstperson.csv: ms, kind, id, then x forward, y up, z right
		std::uint64_t updatesDropped = 0, rendersDropped = 0, firstPersonDropped = 0;
	};
	/** @brief Stops recording and returns it. Any thread. */
	Trace End();
	/** @brief Whether a recording runs. Any thread. */
	bool Recording();

	/** @brief Game thread: the update-rate cap held the update back this long. Counted into the next update's row. */
	void OnPaced(std::chrono::steady_clock::duration a_wait);
	/** @brief Game thread: a game update's snapshot is published, with the player's position at its capture. */
	void OnPublish(const FrameSnapshot& a_snapshot, const RE::NiPoint3& a_player);
	/** @brief Render owner: a render drew a_snapshot from a_eye, after PresentationClock::BeginRender. */
	void OnRender(const FrameSnapshot& a_snapshot, bool a_historyBreak, const RE::NiPoint3& a_eye);

	/** @brief What a first-person row records (motion/firstperson.csv's kind column). */
	enum class FirstPersonKind : std::uint8_t
	{
		Eye,     // game thread: an update's first-person eye, from its world camera (id: the snapshot)
		Sample,  // a member's sample as the blend took it, from its sample's first-person anchor (id: the member's slot)
		Member,  // a render's member as the blend placed it, from the render's first-person anchor (id: the slot): its screen place
		View,    // a render's first-person view eye, from the drawn camera (id: 0)
	};
	/** @brief One first-person point in its anchor's space, R^T (p - e): x forward, y up, z right (NiCamera's axes). Any thread. */
	void OnFirstPerson(FirstPersonKind a_kind, std::uint64_t a_id, const float (&a_point)[3]);

#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline void Begin() {}
	inline Trace End() { return {}; }
	inline bool Recording() { return false; }
	inline void OnPaced(std::chrono::steady_clock::duration) {}
	inline void OnPublish(const FrameSnapshot&, const RE::NiPoint3&) {}
	inline void OnRender(const FrameSnapshot&, bool, const RE::NiPoint3&) {}
	inline void OnFirstPerson(FirstPersonKind, std::uint64_t, const float (&)[3]) {}
#endif
}
