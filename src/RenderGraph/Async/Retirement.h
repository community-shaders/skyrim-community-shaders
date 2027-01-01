#pragma once

#include <cstdint>
#include <memory>

namespace org::services
{
	class RetirementClock;
}

namespace RenderGraph::Frame::Retirement
{
	/**
	 * @brief The one retirement clock, which every pooled lease is bound against. A point is a count of the graph host's submissions, and
	 * the host's retired callback moves the clock once that many are complete on every queue. Point 0 means nothing.
	 * Never use host frame numbers: an async epoch's ticket is numbered when prepared, not when submitted.
	 */
	const std::shared_ptr<org::services::RetirementClock>& Clock();

	/** @brief The point that retires once everything submitted so far is done, or 0 without a graph host. A frame takes it after its last
	*  submission. Submitting thread. */
	std::uint64_t SubmittedPoint();

	/** @brief The graph host's retired callback: every submission up to a_submissions is complete. Any thread. */
	void NoteGraphSubmissionsRetired(std::uint64_t a_submissions);

	/** @brief a_wake runs at each retired callback, on its thread, which every submission's completion passes through: it may only wake a lane.
	*  One wake a process: another one is fatal, the same one again is not. */
	void SetRetiredWake(void (*a_wake)());
}
