#pragma once

#include "Features/CameraLatencyFix/InputTap.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>

/**
* @brief Camera Latency Fix's late look (native only; notes: docs/development/plans/rel-camfix.md).
*
* Each render rotates the snapshot's main camera by the look input the snapshot does not hold yet: the input tap's counts since the
* poll the snapshot's camera was latched at (UpdateChain), times the game's own gains. The game consumes the same counts at its next
* updates, so the next snapshot lands where the render side already is. Nothing is written back to the game.
*
* The game half captures a LookCamera block: whether the game drives the camera from look input now, the latched counts, the gains,
* the pitch limits and third person's orbit pivot. The render side reads only that block, the snapshot and the tap.
* A residual monitor compares each new snapshot's camera with the one predicted from the previous snapshot and the counts between
* their latches; a steady mismatch (a camera mod that reshapes look input) turns the correction off.
*/
namespace CameraLatency::LateLook
{
	/**
	* @brief The largest game-driven turn the presentation blend spreads over a main pass (radians, heading and elevation together). A
	* capture that turns further by itself starts a new run and is drawn at once.
	*/
	inline constexpr float kMaxGameTurnBlend = 0.2f;

	/** @brief Why a snapshot carries no correction. */
	enum class LookLock : std::uint8_t
	{
		None,      // the game drives the camera from look input
		Off,       // the setting is off
		NotWorld,  // not a world frame, or paused
		Menu,      // a menu or CS's UI owns the mouse (MenuOwnsLook), or the console or dialogue is open
		Chain,     // PlayerCharacter::Update did not run in this update or the one before (latch unknown)
		Camera,    // a camera state that does not follow look input (vanity, furniture, killcam, free camera, transitions)
		Input,     // the player's controls or looking are disabled (scenes, dialogue, scripts)
		Count
	};

	/** @brief The camera's look state at the capture. A snapshot block; values only. */
	struct LookCamera
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::LookCamera;

		LookLock lock = LookLock::Off;
		bool thirdPerson = false;
		bool follows = false;                                   // the camera follows look input, whatever the late look setting
		bool mounted = false;                                   // the player rides: look input turns the mount
		bool freeRotation = false;                              // third person's free rotation: the camera state applies look input itself
		bool orbit = false;                                     // third person: rotate around the pivot, not the eye
		bool pitchUpBlocked = false, pitchDownBlocked = false;  // the last pitch input in that direction moved nothing: the game's limit
		InputTap::TapCounts consumed{};                         // the counts the snapshot's camera holds: x for yaw, y for pitch
		float yawPerCount = 0.0f;                               // radians of heading a count of x (positive turns right)
		float pitchPerCount = 0.0f;                             // radians of elevation a count of y (learned from the game; 0 until known)
		float yaw = 0.0f, elevation = 0.0f;                     // the snapshot camera's, for the residual monitor
		float maxCorrection = 0.0f;                             // radians, for yaw and pitch each
		bool autoDisable = true;
		std::array<float, 3> pivot{};
		// The game-driven turn: the heading and elevation change the look input did not supply (the game turning the player, the
		// chase camera, a scripted angle). Summed over the captures of one run, so the presentation blend can spread it over a main
		// pass while look input stays immediate. Filled while the camera follows look input, whatever the late look setting. Run 0:
		// unknown at this capture.
		std::uint64_t gameTurnRun = 0;
		std::array<double, 2> gameTurn{};      // radians of heading and elevation, summed since the run started
		std::array<double, 2> gameTurnStep{};  // this capture's part: gameTurn minus the previous capture's
		std::uint64_t gameTurnPrevious = 0;    // the previous capture's snapshot id when it is in this run, else 0

		bool operator==(const LookCamera&) const = default;
	};

	/** @brief The game's look gains from its settings. Game thread. */
	struct LookGains
	{
		float sensitivity = 0.0125f, xScale = 0.02f, yScale = 0.85f, freeRotationSpeed = 3.0f, horseMult = 1.0f;
		bool invertY = false;
		bool mounted = false;
	};
	LookGains ReadGains();

	/** @brief Registers the capture. Native only, at load. */
	void Install();

	/**
	* @brief The game's poll dispatched its events: the gamepad's look, as the counts that would turn as far, is consumed now. Game
	* poll, after PlayerControls set the look vector.
	*/
	void OnPollDispatched(RE::InputEvent* const* a_events);

	/**
	* @brief The game's poll dispatched its events, or CS's UI took them (a_uiTook: the dispatch got none). Decides who owns the mouse:
	* the camera while the game applied the poll's mouse counts to look (PlayerControls set a look vector), a menu while it did not or
	* CS's UI took them. A poll without mouse counts leaves the camera the owner only while the open menus and input contexts are the
	* ones it last had the mouse under. Counts a menu owned are dropped from the input tap, so no render turns by them, before or after
	* the menu closes. Game poll, before the "look" test command's counts.
	*/
	void OnPollLookOwner(bool a_uiTook);

	/** @brief Whether a menu or CS's UI owns the mouse: the last poll's owner, or CS's UI taking input now. Any thread. */
	bool MenuOwnsLook();

	/**
	* @brief The "look" test command's counts at a poll: added to the look vector as LookHandler and PlayerControls would set it for
	* that mouse motion, and consumed through the tap so the render side sees them as the game does. Game poll, after the dispatch.
	*/
	void ApplyTestLook(std::int32_t a_x, std::int32_t a_y);

	/**
	* @brief a_rotation turned by a_elevation radians about its own right axis, then by a_yaw radians about world up (positive turns
	* right and up). The camera's heading and elevation change by exactly those amounts while it has no roll.
	*/
	RE::NiMatrix3 Turn(const RE::NiMatrix3& a_rotation, float a_yaw, float a_elevation);

	/**
	* @brief The drawn main camera for this render: a_view (a_snapshot's main camera, placed by the presentation blend) turned by the
	* unconsumed input. Third person orbits a_pivot when given (the blended pivot, which goes with a_view's blended position), else the
	* block's. Returns false (a_out untouched) when there is nothing to correct. Render owner, once a render frame.
	*/
	bool Correct(const Snapshot::FrameSnapshot& a_snapshot, bool a_historyBreak, const Snapshot::CameraView& a_view, Snapshot::CameraView& a_out,
		const RE::NiPoint3* a_pivot = nullptr);

	/**
	* @brief The angle the game half's culls widen their frustum by on every side (radians): late look's limit while it is on, at least
	* the game-driven turn (heading and elevation) the presentation blend may draw behind the snapshot while that runs, 0 otherwise.
	* Game thread.
	*/
	float GuardAngle();

	/** @brief Turns an automatic disable back off. Any thread (the Debug section's button). */
	void ClearAutoDisable();

	/** @brief Late look's counters for the Debug section. Any thread. */
	struct LateLookStats
	{
		std::uint64_t renders = 0, corrected = 0, historyResets = 0;
		std::array<std::uint64_t, static_cast<std::size_t>(LookLock::Count)> locked{};
		double meanCorrectionDeg = 0.0, maxCorrectionDeg = 0.0;
		std::uint64_t residualUpdates = 0;
		double meanResidualDeg = 0.0, maxResidualDeg = 0.0;
		double windowRatio = 0.0;  // the last window's residual over predicted turn
		bool autoDisabled = false;
		float pitchPerCount = 0.0f;
	};
	LateLookStats GetStats();
}
