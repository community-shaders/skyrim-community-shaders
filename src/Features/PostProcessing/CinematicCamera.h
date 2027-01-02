#pragma once

// Cinematic Camera — Community Shaders / Post Processing
//
// A CPU-side controller that unifies the physical camera parameters (filmback,
// lens, focus, exposure) consumed by the post processing effects. It owns no
// shaders and adds no passes: each effect reads the per-frame immutable
// PhysicalCameraState and adapts it to its own existing settings (where it
// fills its constants). The controller has no knowledge of individual features,
// and shaders have no knowledge of the controller.
//
// The controller is also the only writer of PlayerCamera::worldFOV. It applies
// the FOV implied by focal length + filmback when its projection parameters
// change (never per frame), detects external FOV writers, and restores the
// pre-existing value conditionally on disable/suspend.

#define TDM_API_COMMONLIB
#include "TDM/TrueDirectionalMovementAPI.h"
#include "Utils/Setting.h"

#include <optional>

struct PhysicalLens;

namespace CinematicCamera
{
	// Reference velocity scale of the Motion Blur Medium preset, calibrated to
	// a 180 deg shutter (see the Motion Blur adapter).
	constexpr float kMotionBlurReferenceScale = 300.0f;

	// Saturation-based ISO: Lmax = 78 / (100 * q) * 2^EV100 cd/m^2, with q = 0.65.
	// https://google.github.io/filament/Filament.html#imagingpipeline/physicallybasedcamera/exposure
	constexpr float kExposureCalibration = 1.2f;

	enum class FilmbackPreset : int
	{
		FullFrame = 0,  // 36 x 24 mm
		Super35 = 1,    // 24.89 x 18.66 mm
		APSC = 2,       // 23.6 x 15.7 mm
		Custom = 3,
	};

	enum class GateFit : int
	{
		Horizontal = 0,  // sensor width maps to the horizontal FOV
		Vertical = 1,    // sensor height maps to the vertical FOV
	};

	enum class FocusMode : int
	{
		Manual = 0,
		ScreenPoint = 1,
		Target = 2,
	};

	enum class ExposureMode : int
	{
		AutoISO = 0,
		Manual = 1,
	};

	struct FilmbackSettings
	{
		int Preset = (int)FilmbackPreset::FullFrame;
		float SensorWidthMM = 36.0f;
		float SensorHeightMM = 24.0f;
		int GateFit = (int)GateFit::Horizontal;

		bool operator==(const FilmbackSettings&) const = default;
	};

	struct LensSettings
	{
		float FocalLengthMM = 50.0f;
		float FNumber = 2.8f;
		int ApertureBladeCount = 6;
		float ApertureBladeRotationDeg = 0.0f;
		float ApertureRoundness = 0.5f;

		bool operator==(const LensSettings&) const = default;
	};

	struct FocusSettings
	{
		int Mode = (int)FocusMode::ScreenPoint;
		float ManualDistanceM = 10.0f;
		float2 ScreenPointUV = float2(0.5f, 0.5f);
		float TransitionSpeed = 0.5f;

		bool operator==(const FocusSettings&) const = default;
	};

	struct ExposureSettings
	{
		int Mode = (int)ExposureMode::AutoISO;
		float ISO = 100.0f;
		float MinISO = 25.0f;
		float MaxISO = 12800.0f;
		float FrameRate = 24.0f;
		float ShutterAngleDeg = 180.0f;
		float ExposureCompensationEV = 0.0f;

		bool operator==(const ExposureSettings&) const = default;
	};

	// The controller's update reads them adopted on the game thread. The menu edits the groups through Raw() and raises them once per draw.
	struct CameraSettings
	{
		CS::Setting<bool> Enabled = false;
		CS::Setting<FilmbackSettings> Filmback;
		CS::Setting<LensSettings> Lens;
		CS::Setting<FocusSettings> Focus;
		CS::Setting<ExposureSettings> Exposure;
	};

	// Immutable per-frame physical camera state. The only contract between the
	// controller and the effect adapters.
	struct PhysicalCameraState
	{
		bool Valid = false;

		// Filmback (mm).
		float SensorWidthMM = 36.0f;
		float SensorHeightMM = 24.0f;
		// Horizontal sensor extent matching the game FOV under the gate fit:
		// Horizontal -> SensorWidthMM, Vertical -> SensorHeightMM * aspect.
		float EffectiveSensorWidthMM = 36.0f;

		// Lens.
		float FocalLengthMM = 50.0f;
		float FNumber = 2.8f;
		int ApertureBladeCount = 6;
		float ApertureBladeRotationDeg = 0.0f;  // degrees
		float ApertureRoundness = 0.5f;
		float EntrancePupilMM = 17.857f;

		// Focus.
		FocusMode Mode = FocusMode::ScreenPoint;
		float ManualDistanceM = 10.0f;
		float2 ScreenPointUV = float2(0.5f, 0.5f);
		float TransitionSpeed = 0.5f;

		// Exposure.
		ExposureMode Exposure = ExposureMode::AutoISO;
		float ISO = 100.0f;
		float MinISO = 25.0f;
		float MaxISO = 12800.0f;
		float ExposureCompensationEV = 0.0f;
		float ShutterAngleDeg = 180.0f;
		float ShutterTimeS = 1.0f / 48.0f;
		float EV100 = 8.5573427f;

		// Projection (degrees).
		float HorizontalFOVDeg = 39.6f;
		float VerticalFOVDeg = 27.0f;

		bool operator==(const PhysicalCameraState&) const = default;
	};

	// CPU-side focus target resolution shared by the Cinematic Camera focus
	// modes and DoF's own target focus. Target priority is preserved from the
	// original DoF implementation: console selection, TDM lock, dialogue speaker.
	struct FocusResolver
	{
		TDM_API::IVTDM2* g_TDM = nullptr;

		void RequestTDM()
		{
			g_TDM = reinterpret_cast<TDM_API::IVTDM2*>(TDM_API::RequestPluginAPI(TDM_API::InterfaceVersion::V2));
		}

		bool GetTargetLockEnabled();
		bool GetInDialogue();
		/** @brief A reference's focus point: an actor's head, else its position. Game thread (the snapshot capture). */
		RE::NiPoint3 GetReferenceFocusPosition(RE::TESObjectREFR* a_ref);

		/** @brief A focus point as the render frame's drawn camera sees it. */
		struct Seen
		{
			bool projected = false;  // it is on screen, at coord
			float2 coord = { 0.5f, 0.5f };
			float distance = 0.0f;  // game units from the camera
		};
		/** @brief Null without a point or a drawn camera. Render owner. */
		static std::optional<Seen> See(const std::optional<RE::NiPoint3>& a_point);

		/** @brief Where a frame focuses: on the surface at uv, or at a fixed distance. */
		struct Focus
		{
			bool automatic = false;
			float2 uv = { 0.5f, 0.5f };
			float manualM = 10.0f;

			/** @brief Focuses on the point: on the surface there while it is on screen, else at its distance. */
			void On(const Seen& a_seen);
		};
		/**
		* @brief The Cinematic Camera's focus. a_target is its Target mode's point and a_player RaceMenu's, which wins. A point that is not
		* seen changes nothing. Render owner.
		*/
		static Focus Resolve(const PhysicalCameraState& a_camera, const std::optional<RE::NiPoint3>& a_target, const std::optional<RE::NiPoint3>& a_player);

		// Target selection with the existing priority: console pick (when
		// allowed), TDM lock, dialogue speaker. Updates a_currentRef for UI.
		RE::TESObjectREFR* FindTarget(bool a_allowConsoleSelection, uint& a_currentRef);

		// The Target focus mode's point. When the target is lost, the last valid point is held. Game thread (the capture).
		std::optional<RE::NiPoint3> ResolveTarget(bool a_allowConsoleSelection, uint& a_currentRef);

	private:
		std::optional<RE::NiPoint3> lastPoint;
	};

	struct Controller
	{
		CameraSettings settings;

		FocusResolver focusResolver;

		Controller();

		// Per-frame published state (null to effects while !stateValid).
		PhysicalCameraState activeState{};
		bool stateValid = false;
		uint stateRevision = 0;

		enum class FovState
		{
			Inactive,
			Applied,
			ExternallyModified,
			Suspended,
			Unavailable,
			Invalid
		};
		FovState fovState = FovState::Inactive;

		void LoadSettings(json& o_json);
		void SaveSettings(json& o_json);
		void RestoreDefaultSettings();

		// Per-frame update, on the game thread. `runnable` is false while Post Processing cannot run (bypassed, Effects11 owns the tonemap,
		// main/loading menu open).
		void Update(bool runnable, float viewportAspect);

		// Game thread. The render side reads Post Processing's snapshot block.
		[[nodiscard]] const PhysicalCameraState* GetState() const { return stateValid ? &activeState : nullptr; }

		[[nodiscard]] const char* GetFilmbackPresetName() const;
		[[nodiscard]] static const char* GetFovStateText(FovState a_state);

		// Filmback / Lens / Focus / Exposure parameter page with readouts.
		void DrawSettings(PhysicalLens* physicalLens = nullptr);

	private:
		[[nodiscard]] PhysicalCameraState BuildState(float viewportAspect) const;
		void RaiseEdits();
		void ApplyFOV(float viewportAspect);
		void ValidateSettings();

		float restoreFOV = 0.0f;
		float lastAppliedFOV = 0.0f;
		float lastAppliedAspect = 0.0f;
		bool fovWritePending = true;
	};
}
