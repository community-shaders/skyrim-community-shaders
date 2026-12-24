#pragma once

#include "Features/CameraLatencyFix/InputTap.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>
#include <string>

/**
* @brief Camera Latency Fix's late look (native only).
*
* CS applies look input itself. At each update's early poll (UpdateChain), Apply turns the camera by the input tap's counts the poll
* consumed, with fixed gains: the heading of the camera's target, its pitch, or third person's free rotation. It then clears the
* game's look vector, so neither the movement agent, the camera states nor a camera mod applies the same input again. While the camera
* does not follow look input (menus, scenes, other camera states), the game applies its look vector as it always did.
*
* The game half captures a LookCamera block: whether CS drives the camera, the counts applied through, the gains, and the angles the
* camera stands at by CS's reckoning (the target's heading and pitch, with free rotation). Each render turns the drawn camera to those
* angles plus the counts read since, times the same gains. The engine's own lag behind the heading (first person's 3D root, third
* person's chase) drops out, and so does any doubt about which poll a camera holds.
*
* Third person's yaw unlock (the setting, or True Directional Movement loaded): the camera keeps free rotation always, so yaw input
* turns the camera alone and the character's heading is left to the game and its mods.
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
		None,      // CS drives the camera from look input
		Off,       // the setting is off
		NotWorld,  // not a world frame, or paused
		Menu,      // a menu or CS's UI owns the mouse (MenuOwnsLook), or the console or dialogue is open
		Camera,    // a camera state that does not follow look input (vanity, furniture, killcam, free camera, transitions)
		Input,     // the player's controls or looking are disabled (scenes, dialogue, scripts)
		Count
	};

	/**
	* @brief Every reason a capture found against correcting, as bits: LookCamera::lock names only the first by the order above, so a
	* frame that is both in a menu and in another camera state says so here.
	*/
	enum LockWhy : std::uint16_t
	{
		kWhyNotWorldFrame = 1u << 0,      // not a world frame (loading, main menu)
		kWhyPaused = 1u << 1,             // a menu pauses the game
		kWhyNoView = 1u << 2,             // the snapshot has no main camera
		kWhyMenuOwnsLook = 1u << 3,       // the last poll gave its look input to a menu, not the camera (OnPollLookOwner)
		kWhyUiTakesInput = 1u << 4,       // CS's UI swallows the game's input
		kWhyConsoleOrDialogue = 1u << 5,  // the console or dialogue menu is open
		kWhyNotApplied = 1u << 6,         // the update's Apply left look input to the game (the camera followed only from the capture on)
		kWhyNoCamera = 1u << 8,           // no PlayerCamera, player, camera state or camera target
		kWhyCameraState = 1u << 9,        // the camera state is neither first nor third person (nor mounted)
		kWhyKillMove = 1u << 10,          // the player is in a kill move
		kWhyAnimCam = 1u << 11,           // third person's animation camera (toggleAnimCam)
		kWhyNoControls = 1u << 12,        // no PlayerControls or ControlMap
		kWhyInputBlocked = 1u << 13,      // PlayerControls::blockPlayerInput
		kWhyLookingDisabled = 1u << 14,   // ControlMap's looking controls are disabled
	};

	/** @brief LookCamera::cameraState without a camera state. */
	inline constexpr std::uint8_t kNoCameraState = 0xFF;

	/** @brief The camera's look state at the capture. A snapshot block; values only. */
	struct LookCamera
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::LookCamera;

		LookLock lock = LookLock::Off;
		std::uint16_t lockWhy = 0;                  // LockWhy bits, all the capture found, whatever the setting
		std::uint8_t cameraState = kNoCameraState;  // RE::CameraState of PlayerCamera's current state
		bool thirdPerson = false;
		bool follows = false;                            // CS drives the camera from look input (lock None with the setting on)
		bool mounted = false;                            // the camera's target is the player's mount: look input turns the mount
		bool freeRotation = false;                       // third person's free rotation: look input turns the camera, not its target
		bool yawUnlocked = false;                        // third person's yaw unlock was on (free rotation kept on)
		bool orbit = false;                              // third person: rotate around the pivot, not the eye
		InputTap::TapCounts consumed{};                  // the counts CS applied through: x for yaw, y for pitch
		float yawPerCount = 0.0f;                        // radians of heading a count of x (positive turns right)
		float pitchPerCount = 0.0f;                      // radians of elevation a count of y (positive looks up)
		float yaw = 0.0f, elevation = 0.0f;              // the camera's angles by CS's reckoning: the target's heading and pitch, free rotation added
		float cameraYaw = 0.0f, cameraElevation = 0.0f;  // the snapshot camera's angles, which can lag those
		std::array<float, 3> pivot{};
		// The game-driven turn: the heading and elevation change CS's look application did not make (the game turning the player, a
		// scripted angle, a mod turning the character under free rotation). Summed over the captures of one run, so the presentation
		// blend can spread it over a main pass while look input stays immediate. Run 0: unknown at this capture.
		std::uint64_t gameTurnRun = 0;
		std::array<double, 2> gameTurn{};      // radians of heading and elevation, summed since the run started
		std::array<double, 2> gameTurnStep{};  // this capture's part: gameTurn minus the previous capture's
		std::uint64_t gameTurnPrevious = 0;    // the previous capture's snapshot id when it is in this run, else 0

		bool operator==(const LookCamera&) const = default;
	};

	/** @brief The game's look settings CS's gains come from. Game thread. */
	struct LookGains
	{
		float sensitivity = 0.0125f, xScale = 0.02f, yScale = 0.85f, horseMult = 1.0f, fov = 70.0f;
		bool invertY = false;
		bool mounted = false;
	};
	LookGains ReadGains();

	/** @brief Registers the capture and finds whether True Directional Movement is loaded. Native only, at load. */
	void Install();

	/** @brief Whether third person's yaw is unlocked: the setting, or True Directional Movement is loaded. Any thread. */
	bool YawUnlocked();

	/** @brief Whether True Directional Movement's DLL was loaded at Install. Any thread. */
	bool TrueDirectionalMovementLoaded();

	/**
	* @brief Applies the look input the update's poll consumed: turns the camera's target, its pitch or third person's free rotation by
	* the counts since the last Apply, and clears the game's look vector. Leaves the look vector to the game while the camera does not
	* follow look input. Game thread, in PlayerCharacter::Update after the update's poll.
	*/
	void Apply();

	/**
	* @brief The game's poll dispatched its events: the gamepad's look, as the counts that would turn as far, is consumed now. Game
	* poll, after PlayerControls set the look vector.
	*/
	void OnPollDispatched(RE::InputEvent* const* a_events);

	/**
	* @brief The game's poll dispatched its events, or CS's UI took them (a_uiTook: the dispatch got none). Decides who owns
	* look input: the camera when the game took the poll's mouse counts or right stick as look (PlayerControls set a look vector), a menu
	* when it left mouse counts or CS's UI took them. A poll without either leaves the camera the owner only while the open menus and
	* input contexts are the ones it last had look input under. Counts a menu owned are dropped from the input tap, so neither Apply nor a render turns by them. Game
	* poll, before the "look" test command's counts.
	*/
	void OnPollLookOwner(bool a_uiTook);

	/** @brief Whether a menu or CS's UI owns look input: the last poll's owner, or CS's UI taking input now. Any thread. */
	bool MenuOwnsLook();

	/**
	* @brief The "look" test command's counts at a poll: added to the look vector as LookHandler and PlayerControls would set it for
	* that mouse motion, and consumed through the tap, so Apply and the render side see them as a mouse's. Game poll, after the dispatch.
	*/
	void ApplyTestLook(std::int32_t a_x, std::int32_t a_y);

	/**
	* @brief a_rotation turned by a_elevation radians about its own right axis, then by a_yaw radians about world up (positive turns
	* right and up). The camera's heading and elevation change by exactly those amounts while it has no roll.
	*/
	RE::NiMatrix3 Turn(const RE::NiMatrix3& a_rotation, float a_yaw, float a_elevation);

	/**
	* @brief The drawn main camera for this render: a_view (a_snapshot's main camera, placed by the presentation blend) turned by what
	* the snapshot camera lags CS's angles, plus the counts read since the capture. Third person orbits a_pivot when given (the blended
	* pivot, which goes with a_view's blended position), else the block's. Returns false (a_out untouched) when there is nothing to
	* correct. Render owner, once a render frame.
	*/
	bool Correct(const Snapshot::FrameSnapshot& a_snapshot, bool a_historyBreak, const Snapshot::CameraView& a_view, Snapshot::CameraView& a_out,
		const RE::NiPoint3* a_pivot = nullptr);

	/** @brief Late look's counters for the Debug section. Any thread. */
	struct LateLookStats
	{
		std::uint64_t renders = 0, corrected = 0, historyResets = 0;
		std::array<std::uint64_t, static_cast<std::size_t>(LookLock::Count)> locked{};
		// Renders not corrected for another reason than a lock: no look block in the snapshot, no main camera to turn, nothing to
		// turn, a camera rotation without a right axis.
		std::uint64_t noBlock = 0, noView = 0, noInput = 0, degenerate = 0;
		std::uint64_t pitchAtLimit = 0;  // corrected renders whose elevation was held at the limit
		double meanCorrectionDeg = 0.0, maxCorrectionDeg = 0.0;
		double meanLagDeg = 0.0, maxLagDeg = 0.0;  // how far the snapshot cameras stood from CS's angles (the engine's lag)
		// Game thread: updates whose Apply turned the camera, and those that left look input to the game.
		std::uint64_t applied = 0, leftToGame = 0;
	};
	LateLookStats GetStats();

	/** @brief Logs the counters now, whether or not they changed since the last line. Any thread. */
	void LogStatsNow();

	/**
	* @brief Starts recording a row per render (Correct), per Apply and per new snapshot for the diagnostic capture. Drops any earlier
	* recording. Any thread.
	*/
	void BeginTrace();

	/** @brief The recording as CSV text, one file a table. */
	struct Trace
	{
		std::string renders;  // late-look/renders.csv: what each render turned, or why not
		std::string applies;  // late-look/applies.csv: what each update's Apply turned, or why it left look input to the game
		std::string updates;  // late-look/updates.csv: each new snapshot's look state
		std::uint64_t rendersDropped = 0, appliesDropped = 0, updatesDropped = 0;
	};

	/** @brief Stops recording and returns it. Any thread. */
	Trace EndTrace();

	/** @brief Whether a recording runs. Any thread. */
	bool Recording();

	/**
	* @brief late-look.txt: the settings as adopted, every counter of late look, the early poll, the input thread and the tap, the game's
	* look settings, the last snapshot's look state with its lock reasons and, with a_hooks, LookHooks' scan. Any thread.
	*/
	std::string Report(bool a_hooks);
}
