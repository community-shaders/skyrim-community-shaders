#pragma once

#include <cstdint>
#include <memory>

// Separate from FrameAnchors.h so that Frame/Declare.h can carry it.
namespace FrameAnchors
{
	/** @brief Why a client's work does not draw at a placement now. */
	enum class Reason : std::uint8_t
	{
		None,          // it draws, or the stage is open
		NoGraph,       // no render graph, or the caller does not own rendering
		Unregistered,  // the client has no registration (a declared client whose key is empty)
		NoStage,       // no stage of this frame holds the client there, or the stage is closed
		Passed,        // every stage holding the client there ended this frame
		Absent,        // the stage that owns the work has no schedule yet; it lags until the first
		Behind,        // the stage runs an older schedule or build, and one with the client is on its way
		Off,           // its declared predicate has it off this frame
		Missing,       // the stage runs a build without the client and none with it is coming: it would never draw
	};

	const char* ReasonName(Reason a_reason);

	/** @brief Where a client's work goes now, or a stage's state. */
	struct Placement
	{
		std::uint32_t stage = UINT32_MAX;  // a SegmentId value, UINT32_MAX for none
		std::uint64_t generation = 0;      // the scheduled registration's ClientDesc::generation
		bool draws = false;                // the frame's schedule of that stage has the client on
		Reason reason = Reason::NoStage;
		bool built = false;                 // the stage's built graph holds the client
		std::shared_ptr<const void> state;  // the scheduled registration's ClientDesc::state, while it draws

		/** @brief A run of the anchor taps the stage now, or the stage owns the work and has no schedule yet. */
		bool InStage() const { return stage != UINT32_MAX && reason != Reason::Passed; }

		/** @brief Whether the work may lag rather than never draw. */
		bool MayLag() const { return reason != Reason::Missing && reason != Reason::Unregistered; }
	};
}
