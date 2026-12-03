#pragma once

#include "Simulation/Publication.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>
#include <string>

/**
* @brief The presentation clocks (presentation interpolation, phase 2; docs/development/plans/presentation-interpolation.md).
*
* Each source of motion is shown one of its own periods late, between two completed samples. There is one clock per source:
* Main (the main-thread passes: the camera's position, the player, the mount, the first-person skeleton) and Lane (the simulation
* lane's steps: everything else). A clock is fed (source time, arrival time) once per new sample, on the render thread:
* - Main: the snapshot's capture time (CameraSample::timeNs) and the time it was published.
* - Lane: the step's lane time (Simulation::Publication::Step::time) and the time of the first adopted snapshot that carried it.
* Source time maps to wall time by an offset that follows arrivals slowly. Each render takes the presentation time now - D, with
* D = the clock's period plus a margin from its arrival jitter (an async lane tail can seal late). D rises fast and falls slowly.
* In lockstep, or without the lane, both clocks use the main clock's D, so the world and the player stay on one delay.
*
* Everything resets on HistoryBreak (CameraCut, Teleport, LoadStarted, FirstAfterLoad), on pause and on non-world frames: the frame
* is then inactive (alpha 1, the newest sample) and the epoch steps, so consumers drop the samples they hold.
*
* CS_MOTION_INTERP=0 turns it off (native only; on by default).
*/
namespace Snapshot::PresentationClock
{
	using Clock = Simulation::Publication::Clock;
	inline constexpr std::size_t kClocks = 2;

	/** @brief Presentation interpolation runs: native, CS_MOTION_INTERP not 0. Any thread. */
	bool Enabled();

	/**
	* @brief One render's presentation values. A value: copy it into a job that blends on another thread. Times are each clock's source
	* seconds (MainTime, LaneTime).
	*/
	struct Frame
	{
		bool active = false;                  // blending holds: enabled, a world frame, not paused, no history break
		std::uint64_t epoch = 0;              // steps at every reset: samples held from an older epoch are dropped
		std::array<double, kClocks> present{};  // the presentation time on each clock
		std::array<double, kClocks> newest{};   // each clock's newest sample time
		std::array<double, kClocks> previous{}; // the sample before it (equal to newest with one sample)

		/**
		* @brief Alpha for a sample pair on a_clock: 0 at a_from, 1 at a_to, clamped. A late a_to (the next sample has not arrived)
		* holds at 1. 1 when inactive or a_to <= a_from.
		*/
		float Alpha(Clock a_clock, double a_from, double a_to) const;
		/** @brief Alpha of a_clock's newest sample pair. */
		float NewestAlpha(Clock a_clock) const { return Alpha(a_clock, previous[static_cast<std::size_t>(a_clock)], newest[static_cast<std::size_t>(a_clock)]); }
	};

	/** @brief The source time of a snapshot's main-pass samples (its camera and its Main records): the capture's steady-clock seconds. */
	double MainTime(const FrameSnapshot& a_snapshot);
	/** @brief The source time of a camera sample on the main clock. */
	double MainTime(const CameraSample& a_sample);
	/** @brief The source time of a step's Lane records: the lane's own time. */
	double LaneTime(const Simulation::Publication::Step& a_step);

	/**
	* @brief Render owner, once a render frame before any consumer (FrameCamera's TakeDrawn calls it): feeds the clocks the adopted
	* snapshot's new samples, resets them on a break, a pause or a non-world frame, and fixes this render's presentation times.
	*/
	void BeginRender(const FrameSnapshot& a_snapshot, bool a_historyBreak);

	/** @brief This render's values (BeginRender's). Render owner. */
	const Frame& Current();

	/** @brief The alpha the camera's position blend used this render (1 without a blend), for the measurement columns. Render owner. */
	void NoteCameraAlpha(float a_alpha);
	float CameraAlpha();

	/** @brief The clocks' state, for the log and the Debug section. Any thread. */
	struct Stats
	{
		double periodMs = 0.0, marginMs = 0.0, delayMs = 0.0;
		std::uint64_t samples = 0, anchors = 0, lateRenders = 0;
	};
	Stats GetStats(Clock a_clock);
	std::uint64_t Resets();
	std::string StatsLine();
}
