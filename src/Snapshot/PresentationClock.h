#pragma once

#include "Simulation/Publication.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Presented.h"

#include <array>
#include <cstdint>
#include <string>

/**
* @brief The presentation clocks.
*
* Each source of motion is shown one of its own periods late, between two completed samples. There is one clock per source:
* Main (the main-thread passes: the camera's position, the player, the mount, the first-person skeleton) and Lane (the simulation
* lane's steps: everything else). A clock is fed (source time, arrival time) once per new sample, on the render thread:
* - Main: the snapshot's capture time (CameraSample::timeNs) and the time it was published.
* - Lane: the step's lane time (Simulation::Publication::Step::time) and the time of the first adopted snapshot that carried it.
* Source time maps to wall time by an offset that follows arrivals slowly. Each render takes the presentation time now - D, with
* D = the clock's period plus a margin from its arrival jitter (an async lane tail can seal late). D rises fast and falls slowly.
* Without the lane both clocks use the main clock's D, so the world and the player stay on one delay.
*
* Everything resets on HistoryBreak (CameraCut, Teleport, LoadStarted, FirstAfterLoad), while the game does not run
* (FrameSnapshot::gameRan) and on non-world frames: the frame is then inactive (alpha 1, the newest sample) and the epoch steps, so
* consumers drop the samples they hold.
*
* The Motion Interpolation setting (Advanced, Simulation Lane card; on by default) turns it on or off natively. CS_MOTION_INTERP, when
* set, overrides the setting. Each capture takes the setting into its snapshot (FrameSnapshot::motionInterp), and a render follows
* the snapshot it adopted, so a change never lands mid-frame.
*/
namespace Snapshot::PresentationClock
{
	using Clock = Simulation::Publication::Clock;
	inline constexpr std::size_t kClocks = 2;

	/** @brief Presentation interpolation can run: the native renderer, multithreaded (not in lockstep). Any thread. */
	bool Available();

	/** @brief The Motion Interpolation setting as saved (true by default). Any thread. */
	bool Setting();
	/** @brief Stores the setting. Any thread; the next capture takes it. */
	void SetSetting(bool a_on);
	/** @brief CS_MOTION_INTERP is set: it wins over the setting at every capture (the saved setting is kept). Any thread. */
	bool Overridden();
	/** @brief The value captures take: CS_MOTION_INTERP when set, else the setting. Any thread. */
	bool Effective();

	/**
	* @brief Game thread, at each capture: Available() and the setting, kept as the newest capture's value. The capture stores it in its
	* snapshot.
	*/
	bool LatchCapture();
	/**
	* @brief The newest capture's value (LatchCapture), for the game half's readers (culling guards). Any thread. Render-side consumers
	* read Frame::enabled instead, which follows the adopted snapshot.
	*/
	bool Enabled();

	/**
	* @brief One render's presentation values. A value: copy it into a job that blends on another thread. Times are each clock's source
	* seconds (MainTime, LaneTime).
	*/
	struct Frame
	{
		bool enabled = false;                 // the adopted snapshot has interpolation on (FrameSnapshot::motionInterp)
		bool active = false;                  // blending holds: enabled, a world frame, not paused, no history break
		std::uint64_t epoch = 0;              // steps at every reset: samples held from an older epoch are dropped
		std::array<double, kClocks> present{};  // the presentation time on each clock
		std::array<double, kClocks> newest{};   // each clock's newest sample time
		std::array<double, kClocks> previous{}; // the sample before it (equal to newest with one sample)
		std::uint64_t snapshot = 0;             // the adopted snapshot's id
		double gameTime = 0.0;                  // game seconds at the presentation time on the main clock (GameTime)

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

	/**
	* @brief Game time at this render's presentation time: the snapshots' game seconds (FrameSnapshot::gameTime) lerped on the main clock
	* between the snapshots around it, never past a_snapshot's. It never runs back within an epoch. a_snapshot's own game time when the
	* frame is inactive (paused, a break, Motion Interpolation off) or BeginRender did not take a_snapshot. Render owner.
	*/
	double GameTime(const FrameSnapshot& a_snapshot);

	/** @brief Where a consumer's clock of visible motion stands (StepGameTime). */
	struct GameClock
	{
		double at = 0.0;
		bool started = false;
	};

	/**
	* @brief The game seconds GameTime moved since a_clock's last step, 0 at the first: a wind clock moves every render between two game
	* updates, as the camera and the actors do, and sums to the game's seconds. Render owner.
	*/
	double StepGameTime(GameClock& a_clock, const FrameSnapshot& a_snapshot);

	/**
	* @brief A time-driven value (a wind timer, a texture scroll) at this render's game time: a_value is its value in the frame's ticket,
	* taken at game time a_ticketTime (the ticket's snapshot's FrameSnapshot::gameTime). a_track holds the tickets' values on the game-time
	* axis, so the value moves every render between them and never passes the newest. The newest when the frame is inactive. Render
	* owner.
	*/
	template <class T, class Traits, std::size_t N>
	T AtGameTime(Presented<T, Traits, N>& a_track, double a_ticketTime, const T& a_value)
	{
		a_track.Push(a_ticketTime, a_value);
		const auto& frame = Current();
		T out = a_value;
		a_track.Evaluate(frame.gameTime, frame.active, out);
		return out;
	}

	/** @brief The alpha the camera's position blend used this render (1 without a blend), for the measurement columns. Render owner. */
	void NoteCameraAlpha(float a_alpha);
	float CameraAlpha();

	/** @brief The clocks' state, for the log and the Debug section. Any thread. */
	struct Stats
	{
		double periodMs = 0.0, marginMs = 0.0, delayMs = 0.0;
		float alpha = 1.0f;  // the newest sample pair's alpha at the last render (1 while inactive)
		std::uint64_t samples = 0, anchors = 0, lateRenders = 0;
	};
	Stats GetStats(Clock a_clock);
	std::uint64_t Resets();
	/** @brief The last render's frame was active (blending). Any thread. */
	bool Active();
	std::string StatsLine();

	/** @brief What each blend holds entries for, for the Debug section. */
	enum class Held : std::uint8_t
	{
		Rows,               // DCLF's row blend entries
		Palettes,           // DCLF's palette block blend entries
		Lights,             // Light Limit Fix's light and actor keys
		Grass,              // Grass Collision's actor keys
		TextureTransforms,  // texture transform values lerped by the last upload
		Count
	};
	/** @brief The owner of a blend notes how many entries it holds. Any thread. */
	void NoteHeld(Held a_kind, std::uint64_t a_count);
	/** @brief The last count noted for a_kind. Any thread. */
	std::uint64_t HeldCount(Held a_kind);
}
