#pragma once

#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LookHooks.h"
#include "Features/CameraLatencyFix/LookMath.h"
#include "Snapshot/FrameSnapshot.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
* @brief CS applies look input itself: at each update's early poll, Apply turns the camera by the counts the poll consumed and clears the
* game's look vector, so nothing in the game or a camera mod applies the same input again. While the camera does not follow look input
* (menus, scenes, other camera states, a seat, a stagger, a package that walks the player), the game applies its look vector as always.
*
* The snapshot carries a LookCamera block, and each render's Correction is what the game's camera lags CS's angles plus the counts read since.
* FrameCamera turns the drawn camera by it. What the game puts on top of the look (a camera shake, an animation) stays (LookMath.h).
*
* With third person's yaw unlocked (the setting, or True Directional Movement loaded), free rotation is always on: yaw input turns the
* camera alone, and the character's heading is left to the game and its mods.
*/
namespace CameraLatency::LateLook
{
	/** @brief Why a snapshot carries no correction, as bits. */
	enum LockWhy : std::uint32_t
	{
		kWhyNotWorldFrame = 1u << 0,  // loading, main menu
		kWhyPaused = 1u << 1,
		kWhyNoView = 1u << 2,        // the snapshot has no main camera
		kWhyMenuOwnsLook = 1u << 3,  // OnPollLookOwner
		kWhyUiTakesInput = 1u << 4,  // CS's UI swallows the game's input
		kWhyConsoleOrDialogue = 1u << 5,
		kWhyNotApplied = 1u << 6,   // the update's Apply left look input to the game
		kWhyHeadingHeld = 1u << 7,  // look input does not turn the camera's target now, or the target is neither the player nor the mount
		kWhyNoCamera = 1u << 8,     // no PlayerCamera, player, camera state or camera target
		kWhyCameraState = 1u << 9,  // the camera state is neither first nor third person (nor mounted)
		kWhyKillMove = 1u << 10,
		kWhyAnimCam = 1u << 11,          // ThirdPersonState::toggleAnimCam
		kWhyNoControls = 1u << 12,       // no PlayerControls or ControlMap
		kWhyInputBlocked = 1u << 13,     // PlayerControls::blockPlayerInput
		kWhyLookingDisabled = 1u << 14,  // ControlMap
		kWhyZoom = 1u << 15,             // Toggle POV held in third person: look input zooms (PlayerControlsData::fovSlideMode)
		kWhyOff = 1u << 16,              // the Late Look developer option
	};

	inline constexpr std::uint8_t kNoCameraState = 0xFF;

	/** @brief The camera's look state at the capture. A snapshot block. */
	struct LookCamera
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::LookCamera;

		std::uint32_t lockWhy = kWhyOff;            // LockWhy bits. None: CS drives the camera from look input
		std::uint8_t cameraState = kNoCameraState;  // RE::CameraState
		InputTap::TapCounts consumed{};             // the counts CS applied through
		float yawPerCount = 0.0f;                   // radians of heading a count of x (positive turns right)
		float pitchPerCount = 0.0f;                 // radians of elevation a count of y (positive looks up)
		LookMath::Angles look{};                    // the camera's angles by CS's reckoning (TargetAngles)
		LookMath::Angles base{};                    // what the game built the snapshot camera from, before its shake and animation

		bool Follows() const { return lockWhy == 0; }
		bool operator==(const LookCamera&) const = default;
	};

	/** @brief The game's look settings CS's gains come from. Game thread. */
	struct LookGains
	{
		float sensitivity = 0.0125f, xScale = 0.02f, yScale = 0.85f, horseMult = 1.0f, fov = 70.0f;
		float lookingSpeed = 0.1f, defaultFov = 80.0f, freeRotationSpeed = 3.0f;
		// Radians a second a look vector of 1 turns the target or, in free rotation, the camera. ReadGains leaves the default.
		float headingSpeed = 3.14159265f;
		bool invertY = false;
		bool mounted = false;
	};
	LookGains ReadGains();

	/** @brief At load. False, with nothing installed, when the camera shake cannot be hooked. */
	bool Install();

	/** @brief For LookHooks. Any thread, after Install. */
	std::vector<LookHooks::OwnHook> OwnHooks();

	/** @brief The setting is on, or True Directional Movement is loaded. Any thread. */
	bool YawUnlocked();

	/** @brief At Install. Any thread. */
	bool TrueDirectionalMovementLoaded();

	/** @brief Applies the look input the update's poll consumed, or leaves it to the game. Game thread, in PlayerCharacter::Update after the poll. */
	void Apply();

	/** @brief Consumes the gamepad's look as the counts that would turn as far. Game poll, after PlayerControls set the look vector. */
	void OnPollDispatched(RE::InputEvent* const* a_events);

	/**
	* @brief Decides who owns look input once a poll dispatched its events, or CS's UI took them (a_uiTook). The camera owns it when the
	* poll set a look vector, a menu when the poll read counts and set none. Without either, the camera keeps it only while the same menus and
	* input contexts are open as when it last had look input. A menu's counts are dropped from the tap. Game poll.
	*/
	void OnPollLookOwner(bool a_uiTook);

	/**
	* @brief The turn that takes the snapshot's camera to where the look input stands now, or nothing when there is nothing to correct.
	* a_placedElevation is the elevation (radians) the presentation blend turns the camera by. Render owner, once a render frame.
	*/
	std::optional<LookMath::Angles> Correction(const Snapshot::FrameSnapshot& a_snapshot, bool a_historyBreak, float a_placedElevation);

	/** @brief The capture's late-look.txt: the settings, the mouse source and the hooks. Any thread. */
	std::string Report();
}
