#include "CinematicCamera.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "I18n/I18n.h"
#include "PhysicalLens.h"
#include "Util.h"

#include <cmath>
#include <numbers>

namespace CinematicCamera
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::FilmbackSettings,
		Preset,
		SensorWidthMM,
		SensorHeightMM,
		GateFit)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::LensSettings,
		FocalLengthMM,
		FNumber,
		ApertureBladeCount,
		ApertureBladeRotationDeg,
		ApertureRoundness)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::FocusSettings,
		Mode,
		ManualDistanceM,
		ScreenPointUV,
		TransitionSpeed)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::ExposureSettings,
		Mode,
		ISO,
		MinISO,
		MaxISO,
		FrameRate,
		ShutterAngleDeg,
		ExposureCompensationEV)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::CameraSettings,
		Enabled,
		Filmback,
		Lens,
		Focus,
		Exposure)

	// FOV write bounds; matches what the game UI accepts.
	constexpr float kMinFOVDeg = 5.0f;
	constexpr float kMaxFOVDeg = 150.0f;
	// FOV comparisons use a small epsilon so float round-trips through the
	// game never look like an external takeover.
	constexpr float kFovEpsilon = 1e-3f;

	/////////////////////////////////////////////////////////////////////////////////
	// FocusResolver
	/////////////////////////////////////////////////////////////////////////////////

	bool FocusResolver::GetTargetLockEnabled()
	{
		return g_TDM && g_TDM->GetCurrentTarget();
	}

	bool FocusResolver::GetInDialogue()
	{
		const auto* topicManager = CS_ENGINE_READ(UI, RecordTime, RE::MenuTopicManager::GetSingleton());
		return topicManager->speaker || topicManager->lastSpeaker;
	}

	// Thanks Ershin!
	RE::NiPoint3 FocusResolver::GetCameraPos()
	{
		auto player = CS_ENGINE_READ(Player, RecordTime, RE::PlayerCharacter::GetSingleton());
		auto playerCamera = CS_ENGINE_READ(Camera, RecordTime, RE::PlayerCamera::GetSingleton());
		RE::NiPoint3 ret;

		if (playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kFirstPerson] ||
			playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kThirdPerson] ||
			playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kMount]) {
			RE::NiNode* root = playerCamera->cameraRoot.get();
			if (root) {
				ret.x = root->world.translate.x;
				ret.y = root->world.translate.y;
				ret.z = root->world.translate.z;
			}
		} else if (playerCamera->IsInFreeCameraMode()) {
			auto freeCameraState = static_cast<RE::FreeCameraState*>(playerCamera->currentState.get());
			ret = freeCameraState->translation;
		} else {
			RE::NiPoint3 playerPos = player->GetLookingAtLocation();

			ret.z = playerPos.z;
			ret.x = player->GetPositionX();
			ret.y = player->GetPositionY();
		}

		return ret;
	}

	RE::NiPoint3 FocusResolver::GetReferenceFocusPosition(RE::TESObjectREFR* a_ref)
	{
		RE::NiPoint3 targetPosition = a_ref->GetPosition();
		if (a_ref->IsActor()) {
			auto head = a_ref->GetNodeByName("NPC Head [Head]");
			if (head)
				targetPosition = head->world.translate;
		}
		return targetPosition;
	}

	float FocusResolver::GetDistanceToReference(RE::TESObjectREFR* a_ref)
	{
		auto* camera = CS_ENGINE_READ(Camera, RecordTime, RE::Main::WorldRootCamera());
		RE::NiPoint3 cameraPosition = camera ? camera->world.translate : GetCameraPos();
		return cameraPosition.GetDistance(GetReferenceFocusPosition(a_ref));
	}

	bool FocusResolver::GetReferenceFocusCoord(RE::TESObjectREFR* a_ref, float2& a_focusCoord)
	{
		auto* camera = CS_ENGINE_READ(Camera, RecordTime, RE::Main::WorldRootCamera());
		if (!camera)
			return false;

		float screenX = 0.0f;
		float screenY = 0.0f;
		float screenZ = 0.0f;
		if (!camera->WorldPtToScreenPt3(GetReferenceFocusPosition(a_ref), screenX, screenY, screenZ, 1e-5f) ||
			!std::isfinite(screenX) || !std::isfinite(screenY) || screenZ <= 0.0f ||
			screenX < 0.0f || screenX > 1.0f || screenY < 0.0f || screenY > 1.0f) {
			return false;
		}

		// WorldPtToScreenPt3 uses a bottom-left origin; texture UVs use a top-left origin.
		a_focusCoord = float2(screenX, 1.0f - screenY);
		return true;
	}

	bool FocusResolver::DrawnFocus(const RE::NiPoint3& a_point, bool& a_projected, float2& a_coord, float& a_distance)
	{
		const auto& view = Snapshot::FrameCamera::View();
		if (!view.valid)
			return false;
		a_distance = view.position.GetDistance(a_point);
		RE::NiPoint3 screen;
		a_projected = Snapshot::FrameCamera::WorldToScreen(view, a_point, screen, 1e-5f) && std::isfinite(screen.x) && std::isfinite(screen.y) && screen.z > 0.0f &&
		              screen.x >= 0.0f && screen.x <= 1.0f && screen.y >= 0.0f && screen.y <= 1.0f;
		// The port's origin is bottom-left; texture UVs' is top-left.
		if (a_projected)
			a_coord = float2(screen.x, 1.0f - screen.y);
		return true;
	}

	FocusResolver::TargetFocusResult FocusResolver::TargetFocusResult::Drawn() const
	{
		TargetFocusResult drawn = *this;
		float distance = 0.0f;
		if (hasPoint && DrawnFocus(point, drawn.projected, drawn.focusCoord, distance))
			drawn.distanceM = Util::Units::GameUnitsToMeters(distance);
		return drawn;
	}

	RE::TESObjectREFR* FocusResolver::FindTarget(bool a_allowConsoleSelection, uint& a_currentRef)
	{
		RE::TESObjectREFR* target = nullptr;
		const auto consoleRef = RE::Console::GetSelectedRef();
		if (a_allowConsoleSelection) {
			if (consoleRef && !consoleRef->IsDisabled() && !consoleRef->IsDeleted() && consoleRef->Is3DLoaded()) {
				a_currentRef = consoleRef->formID;
				target = consoleRef.get();
			} else {
				a_currentRef = 0;
			}
		}

		if (GetTargetLockEnabled()) {
			target = g_TDM->GetCurrentTarget().get().get();
		}

		if (GetInDialogue()) {
			if (CS_ENGINE_READ(UI, RecordTime, RE::MenuTopicManager::GetSingleton())->speaker) {
				target = CS_ENGINE_READ(UI, RecordTime, RE::MenuTopicManager::GetSingleton())->speaker.get().get();
			} else {
				target = CS_ENGINE_READ(UI, RecordTime, RE::MenuTopicManager::GetSingleton())->lastSpeaker.get().get();
			}
		}

		return target;
	}

	FocusResolver::TargetFocusResult FocusResolver::ResolveTarget(bool a_allowConsoleSelection, uint& a_currentRef)
	{
		TargetFocusResult result;

		RE::TESObjectREFR* target = FindTarget(a_allowConsoleSelection, a_currentRef);
		if (!target) {
			// Target lost: hold the last valid input.
			if (hasValidHistory) {
				result.hasTarget = true;
				result.projected = historyProjected;
				result.focusCoord = historyCoord;
				result.distanceM = historyDistanceM;
				result.hasPoint = historyHasPoint;
				result.point = historyPoint;
			}
			return result;
		}

		const float distanceGameUnits = GetDistanceToReference(target);
		result.hasTarget = true;
		result.distanceM = Util::Units::GameUnitsToMeters(distanceGameUnits);
		result.projected = GetReferenceFocusCoord(target, result.focusCoord);
		result.hasPoint = true;
		result.point = GetReferenceFocusPosition(target);

		hasValidHistory = true;
		historyProjected = result.projected;
		historyCoord = result.focusCoord;
		historyDistanceM = result.distanceM;
		historyHasPoint = true;
		historyPoint = result.point;
		return result;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: serialization
	/////////////////////////////////////////////////////////////////////////////////

	Controller::Controller()
	{
		settings.Enabled.Bind(CS::SettingRegistry::Declare("PostProcessing.CinematicCamera.Enabled"));
		settings.Filmback.Bind(CS::SettingRegistry::Declare("PostProcessing.CinematicCamera.Filmback"));
		settings.Lens.Bind(CS::SettingRegistry::Declare("PostProcessing.CinematicCamera.Lens"));
		settings.Focus.Bind(CS::SettingRegistry::Declare("PostProcessing.CinematicCamera.Focus"));
		settings.Exposure.Bind(CS::SettingRegistry::Declare("PostProcessing.CinematicCamera.Exposure"));
	}

	void Controller::LoadSettings(json& o_json)
	{
		settings = o_json;
		ValidateSettings();
	}

	void Controller::SaveSettings(json& o_json)
	{
		o_json = settings;
	}

	void Controller::RestoreDefaultSettings()
	{
		settings = CameraSettings{};
		ValidateSettings();
	}

	void Controller::RaiseEdits()
	{
		CS::SettingRegistry::RaiseAt(settings.Filmback.Raw());
		CS::SettingRegistry::RaiseAt(settings.Lens.Raw());
		CS::SettingRegistry::RaiseAt(settings.Focus.Raw());
		CS::SettingRegistry::RaiseAt(settings.Exposure.Raw());
	}

	void Controller::ValidateSettings()
	{
		auto fb = settings.Filmback.Get();
		fb.Preset = std::clamp(fb.Preset, (int)FilmbackPreset::FullFrame, (int)FilmbackPreset::Custom);
		fb.GateFit = std::clamp(fb.GateFit, (int)GateFit::Horizontal, (int)GateFit::Vertical);
		// Non-custom presets own the sensor dimensions.
		switch ((FilmbackPreset)fb.Preset) {
		case FilmbackPreset::Super35:
			fb.SensorWidthMM = 24.89f;
			fb.SensorHeightMM = 18.66f;
			break;
		case FilmbackPreset::APSC:
			fb.SensorWidthMM = 23.6f;
			fb.SensorHeightMM = 15.7f;
			break;
		case FilmbackPreset::Custom:
			fb.SensorWidthMM = std::clamp(fb.SensorWidthMM, 1.0f, 100.0f);
			fb.SensorHeightMM = std::clamp(fb.SensorHeightMM, 1.0f, 100.0f);
			break;
		case FilmbackPreset::FullFrame:
		default:
			fb.SensorWidthMM = 36.0f;
			fb.SensorHeightMM = 24.0f;
			break;
		}
		settings.Filmback = fb;

		auto lens = settings.Lens.Get();
		lens.FocalLengthMM = std::clamp(lens.FocalLengthMM, 1.0f, 300.0f);
		lens.FNumber = std::clamp(lens.FNumber, 0.7f, 32.0f);
		lens.ApertureBladeCount = std::clamp(lens.ApertureBladeCount, 4, 10);
		lens.ApertureBladeRotationDeg = std::clamp(lens.ApertureBladeRotationDeg, 0.0f, 360.0f);
		lens.ApertureRoundness = std::clamp(lens.ApertureRoundness, 0.0f, 1.0f);
		settings.Lens = lens;

		auto focus = settings.Focus.Get();
		focus.Mode = std::clamp(focus.Mode, (int)FocusMode::Manual, (int)FocusMode::Target);
		focus.ManualDistanceM = std::clamp(focus.ManualDistanceM, 0.01f, 10000.0f);
		focus.ScreenPointUV.x = std::clamp(focus.ScreenPointUV.x, 0.0f, 1.0f);
		focus.ScreenPointUV.y = std::clamp(focus.ScreenPointUV.y, 0.0f, 1.0f);
		focus.TransitionSpeed = std::clamp(focus.TransitionSpeed, 0.1f, 1.0f);
		settings.Focus = focus;

		auto exp = settings.Exposure.Get();
		exp.Mode = std::clamp(exp.Mode, (int)ExposureMode::AutoISO, (int)ExposureMode::Manual);
		exp.ISO = std::clamp(exp.ISO, 25.0f, 12800.0f);
		exp.MinISO = std::clamp(exp.MinISO, 25.0f, 12800.0f);
		exp.MaxISO = std::clamp(exp.MaxISO, exp.MinISO, 12800.0f);
		exp.FrameRate = std::clamp(exp.FrameRate, 1.0f, 240.0f);
		exp.ShutterAngleDeg = std::clamp(exp.ShutterAngleDeg, 1.0f, 360.0f);
		exp.ExposureCompensationEV = std::clamp(exp.ExposureCompensationEV, -5.0f, 5.0f);
		settings.Exposure = exp;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: per-frame state
	/////////////////////////////////////////////////////////////////////////////////

	PhysicalCameraState Controller::BuildState(float viewportAspect) const
	{
		PhysicalCameraState s{};

		const auto fb = settings.Filmback.Adopted();
		const auto lens = settings.Lens.Adopted();
		const auto focus = settings.Focus.Adopted();
		const auto exp = settings.Exposure.Adopted();

		s.SensorWidthMM = fb.SensorWidthMM;
		s.SensorHeightMM = fb.SensorHeightMM;

		// The horizontal sensor extent that matches the game FOV under the gate fit.
		if ((GateFit)fb.GateFit == GateFit::Vertical) {
			s.EffectiveSensorWidthMM = fb.SensorHeightMM * viewportAspect;
			s.VerticalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(fb.SensorHeightMM / (2.0f * lens.FocalLengthMM)));
			s.HorizontalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(
																		std::tan(DirectX::XMConvertToRadians(s.VerticalFOVDeg) / 2.0f) * viewportAspect));
		} else {
			s.EffectiveSensorWidthMM = fb.SensorWidthMM;
			s.HorizontalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(fb.SensorWidthMM / (2.0f * lens.FocalLengthMM)));
			s.VerticalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(
																	  fb.SensorWidthMM / (viewportAspect * 2.0f * lens.FocalLengthMM)));
		}

		s.FocalLengthMM = lens.FocalLengthMM;
		s.FNumber = lens.FNumber;
		s.ApertureBladeCount = lens.ApertureBladeCount;
		s.ApertureBladeRotationDeg = lens.ApertureBladeRotationDeg;
		s.ApertureRoundness = lens.ApertureRoundness;
		s.EntrancePupilMM = lens.FocalLengthMM / std::max(lens.FNumber, 0.1f);

		s.Mode = (FocusMode)focus.Mode;
		s.ManualDistanceM = focus.ManualDistanceM;
		s.ScreenPointUV = focus.ScreenPointUV;
		s.TransitionSpeed = focus.TransitionSpeed;

		s.Exposure = (ExposureMode)exp.Mode;
		s.ISO = exp.ISO;
		s.MinISO = exp.MinISO;
		s.MaxISO = exp.MaxISO;
		s.ExposureCompensationEV = exp.ExposureCompensationEV;
		s.ShutterAngleDeg = exp.ShutterAngleDeg;
		s.ShutterTimeS = exp.ShutterAngleDeg / (360.0f * exp.FrameRate);
		s.EV100 = std::log2(lens.FNumber * lens.FNumber / s.ShutterTimeS) - std::log2(exp.ISO / 100.0f);

		s.Valid = std::isfinite(s.HorizontalFOVDeg) && std::isfinite(s.EV100) &&
		          std::isfinite(s.EffectiveSensorWidthMM) && s.EffectiveSensorWidthMM > 0.0f &&
		          s.HorizontalFOVDeg > 0.0f;
		return s;
	}

	void Controller::Update(bool runnable, float viewportAspect)
	{
		const bool enabled = settings.Enabled.Adopted();
		if (!enabled || !runnable) {
			// Conditional restore: only when nothing else has taken the value
			// since our last write.
			if (fovState == FovState::Applied || fovState == FovState::ExternallyModified) {
				if (auto playerCamera = CS_ENGINE_READ(Camera, RecordTime, RE::PlayerCamera::GetSingleton())) {
					float& worldFOV = playerCamera->GetRuntimeData2().worldFOV;
					if (std::abs(worldFOV - lastAppliedFOV) < kFovEpsilon)
						worldFOV = restoreFOV;
				}
			}
			fovState = enabled ? FovState::Suspended : FovState::Inactive;
			stateValid = false;
			return;
		}

		const bool resumed = fovState != FovState::Applied && fovState != FovState::ExternallyModified;

		PhysicalCameraState s = BuildState(viewportAspect);
		if (s.Valid) {
			activeState = s;
			stateValid = true;
			++stateRevision;
		} else if (!stateValid) {
			// Invalid parameters with no valid history: suspend.
			fovState = FovState::Invalid;
			return;
		}

		if (resumed)
			fovWritePending = true;

		ApplyFOV(viewportAspect);
	}

	void Controller::ApplyFOV(float viewportAspect)
	{
		auto playerCamera = CS_ENGINE_READ(Camera, RecordTime, RE::PlayerCamera::GetSingleton());
		if (!playerCamera) {
			fovState = FovState::Unavailable;
			fovWritePending = true;
			return;
		}
		float& worldFOV = playerCamera->GetRuntimeData2().worldFOV;

		const float target = std::clamp(activeState.HorizontalFOVDeg, kMinFOVDeg, kMaxFOVDeg);

		// Detect an external FOV writer since our last write.
		if (fovState == FovState::Applied && std::abs(worldFOV - lastAppliedFOV) >= kFovEpsilon)
			fovState = FovState::ExternallyModified;

		// Write only when the desired value (or aspect under Vertical fit)
		// changed, or a write is pending — never per frame.
		const bool targetChanged = std::abs(target - lastAppliedFOV) >= kFovEpsilon;
		const bool aspectChanged = std::abs(viewportAspect - lastAppliedAspect) >= 1e-4f;
		if (!fovWritePending && !targetChanged && !aspectChanged) {
			if (fovState == FovState::ExternallyModified)
				return;  // unchanged target: never fight an external writer
			if (fovState == FovState::Applied)
				return;  // still correct
		}

		// New transaction: the restore baseline is the value being replaced.
		if (fovState != FovState::Applied || std::abs(worldFOV - lastAppliedFOV) >= kFovEpsilon)
			restoreFOV = worldFOV;

		worldFOV = target;
		lastAppliedFOV = target;
		lastAppliedAspect = viewportAspect;
		fovWritePending = false;
		fovState = FovState::Applied;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: UI
	/////////////////////////////////////////////////////////////////////////////////

	const char* Controller::GetFilmbackPresetName() const
	{
		switch ((FilmbackPreset)settings.Filmback.Get().Preset) {
		case FilmbackPreset::Super35:
			return T("feature.post_processing.cinematic_camera.preset_super_35", "Super 35");
		case FilmbackPreset::APSC:
			return T("feature.post_processing.cinematic_camera.preset_aps_c", "APS-C");
		case FilmbackPreset::Custom:
			return T("feature.post_processing.cinematic_camera.custom", "Custom");
		case FilmbackPreset::FullFrame:
		default:
			return T("feature.post_processing.cinematic_camera.preset_full_frame", "Full Frame");
		}
	}

	const char* Controller::GetFovStateText() const
	{
		switch (fovState) {
		case FovState::Applied:
			return T("feature.post_processing.cinematic_camera.status_applied", "Applied");
		case FovState::ExternallyModified:
			return T("feature.post_processing.cinematic_camera.status_externally_modified", "Externally Modified");
		case FovState::Suspended:
			return T("feature.post_processing.cinematic_camera.status_suspended", "Suspended");
		case FovState::Unavailable:
			return T("feature.post_processing.cinematic_camera.status_unavailable", "Unavailable");
		case FovState::Invalid:
			return T("feature.post_processing.cinematic_camera.status_invalid", "Invalid");
		case FovState::Inactive:
		default:
			return T("feature.post_processing.cinematic_camera.status_inactive", "Inactive");
		}
	}

	void Controller::DrawSettings(PhysicalLens* physicalLens)
	{
		if (!settings.Enabled)
			return;

		// The widgets edit the bound values in place (scene authoring binds their addresses); the edits are raised when the page ends.
		const SKSE::stl::scope_exit raiseEdits([this]() noexcept { RaiseEdits(); });
		auto& fb = *settings.Filmback.Raw();
		auto& lens = *settings.Lens.Raw();
		auto& focus = *settings.Focus.Raw();
		auto& exp = *settings.Exposure.Raw();

		constexpr auto logSliderFlags = ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic;
		Util::SettingHint(T("feature.post_processing.cinematic_camera.slider_input_hint", "Ctrl+click a slider to enter an exact value."), false);
		ImGui::Spacing();

		if (ImGui::CollapsingHeader(T("feature.post_processing.cinematic_camera.filmback", "Filmback"))) {
			const char* presetNames[] = {
				T("feature.post_processing.cinematic_camera.preset_full_frame", "Full Frame"),
				T("feature.post_processing.cinematic_camera.preset_super_35", "Super 35"),
				T("feature.post_processing.cinematic_camera.preset_aps_c", "APS-C"),
				T("feature.post_processing.cinematic_camera.custom", "Custom"),
			};
			if (ImGui::Combo(T("feature.post_processing.cinematic_camera.preset", "Filmback Preset"), &fb.Preset, presetNames, (int)std::size(presetNames))) {
				ValidateSettings();
			}

			if ((FilmbackPreset)fb.Preset == FilmbackPreset::Custom) {
				ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.sensor_width", "Sensor Width"), &fb.SensorWidthMM, 1.0f, 100.0f, "%.2f mm", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.sensor_height", "Sensor Height"), &fb.SensorHeightMM, 1.0f, 100.0f, "%.2f mm", ImGuiSliderFlags_AlwaysClamp);
			} else {
				ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.sensor_size_readout", "Sensor: %.2f x %.2f mm"), fb.SensorWidthMM, fb.SensorHeightMM);
			}

			const char* gateFitNames[] = {
				T("feature.post_processing.cinematic_camera.gate_fit_horizontal", "Horizontal"),
				T("feature.post_processing.cinematic_camera.gate_fit_vertical", "Vertical"),
			};
			ImGui::Combo(T("feature.post_processing.cinematic_camera.gate_fit", "Gate Fit"), &fb.GateFit, gateFitNames, (int)std::size(gateFitNames));
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.gate_fit_desc",
					"Which sensor dimension maps to the game FOV. Horizontal keeps the horizontal angle of view; Vertical keeps the vertical angle and derives the horizontal FOV from the viewport aspect."));
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.lens", "Lens"));
		if (physicalLens && physicalLens->IsActive())
			physicalLens->DrawLensPresetCombo();
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.focal_length", "Focal Length"), &lens.FocalLengthMM, 1.0f, 300.0f, "%.1f mm", logSliderFlags);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focal_length_desc", "Shorter focal lengths give a wider view; longer focal lengths zoom in. Uses a logarithmic scale for finer control at short focal lengths."));
		if (physicalLens && physicalLens->IsActive()) {
			const auto range = PhysicalLens::GetPresetFocalLengthRange(physicalLens->settings.LensPreset);
			if (range.isZoom) {
				if (lens.FocalLengthMM < range.minMM - 1e-3f || lens.FocalLengthMM > range.maxMM + 1e-3f) {
					Util::Text::WrappedWarning(
						T("feature.post_processing.cinematic_camera.focal_length_out_of_zoom_range",
							"Focal length is outside the %.0f-%.0f mm zoom range; Physical Lens uses equivalent scaling."),
						range.minMM, range.maxMM);
				}
			} else {
				constexpr float kPrimeFocalTolerance = 0.2f;
				if (std::abs(lens.FocalLengthMM - range.minMM) > range.minMM * kPrimeFocalTolerance) {
					Util::Text::WrappedWarning(
						T("feature.post_processing.cinematic_camera.focal_length_far_from_prime",
							"Focal length differs significantly from the %.0f mm prime lens; Physical Lens uses equivalent scaling."),
						range.minMM);
				}
			}
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.f_number", "F-Number"), &lens.FNumber, 0.7f, 32.0f, "f/%.2f", logSliderFlags);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.f_number_desc", "Lower f-numbers give a shallower depth of field and let in more light. Auto ISO compensates for aperture changes within its ISO limits."));
		if (ImGui::TreeNode(T("feature.post_processing.cinematic_camera.aperture_shape", "Aperture Shape"))) {
			ImGui::SliderInt(T("feature.post_processing.cinematic_camera.aperture_blades", "Aperture Blades"), &lens.ApertureBladeCount, 4, 10, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.aperture_rotation", "Aperture Rotation"), &lens.ApertureBladeRotationDeg, 0.0f, 360.0f, "%.1f°", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.aperture_roundness", "Aperture Roundness"), &lens.ApertureRoundness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::TreePop();
		}

		if (const auto* state = GetState()) {
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.fov_readout", "FOV: %.2f° H / %.2f° V"),
				state->HorizontalFOVDeg, state->VerticalFOVDeg);
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.entrance_pupil_readout", "Entrance Pupil: %.2f mm"),
				state->EntrancePupilMM);
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.focus", "Focus"));
		const char* modeNames[] = {
			T("feature.post_processing.cinematic_camera.focus_manual", "Manual"),
			T("feature.post_processing.cinematic_camera.focus_screen_point", "Screen Point"),
			T("feature.post_processing.cinematic_camera.focus_target", "Target"),
		};
		ImGui::Combo(T("feature.post_processing.cinematic_camera.focus_mode", "Focus Mode"), &focus.Mode, modeNames, (int)std::size(modeNames));

		if ((FocusMode)focus.Mode != FocusMode::ScreenPoint) {
			const char* distanceLabel = (FocusMode)focus.Mode == FocusMode::Target ?
			                                T("feature.post_processing.cinematic_camera.fallback_distance", "Fallback Distance") :
			                                T("feature.post_processing.cinematic_camera.focus_distance", "Focus Distance");
			ImGui::SliderFloat(distanceLabel, &focus.ManualDistanceM, 0.01f, 10000.0f, "%.3f m", logSliderFlags | ImGuiSliderFlags_NoRoundToFormat);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_distance_desc", "Logarithmic scale for precise close-range focus while retaining the full distance range. In Target mode, this is used until a target is found; losing the target holds the last focus input."));
		}
		if ((FocusMode)focus.Mode == FocusMode::ScreenPoint) {
			Util::PercentageSlider(T("feature.post_processing.cinematic_camera.focus_point_x", "Horizontal Focus Position"), &focus.ScreenPointUV.x, 0.f, 100.f, "%.1f%%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_point_x_desc", "0% is the left edge; 100% is the right edge."));
			Util::PercentageSlider(T("feature.post_processing.cinematic_camera.focus_point_y", "Vertical Focus Position"), &focus.ScreenPointUV.y, 0.f, 100.f, "%.1f%%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_point_y_desc", "0% is the top edge; 100% is the bottom edge."));
			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (Util::Button(T("feature.post_processing.cinematic_camera.center_focus_point", "Center Focus Point")))
				focus.ScreenPointUV = float2(0.5f, 0.5f);
			ImGui::EndDisabled();
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.transition_speed", "Transition Speed"), &focus.TransitionSpeed, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.transition_speed_desc", "Lower values make focus changes smoother; 1 snaps to the new focus distance immediately. Applies to all focus modes."));

		if ((FocusMode)focus.Mode == FocusMode::Target) {
			Util::SettingHint(T("feature.post_processing.cinematic_camera.target_source_note",
								  "Target priority (highest first): dialogue speaker, True Directional Movement lock, console selection (if enabled in Depth of Field)."),
				false);
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.exposure", "Exposure"));
		const char* exposureModes[] = {
			T("feature.post_processing.cinematic_camera.exposure_auto_iso", "Auto ISO"),
			T("feature.post_processing.cinematic_camera.exposure_manual", "Manual"),
		};
		ImGui::Combo(T("feature.post_processing.cinematic_camera.exposure_mode", "Exposure Mode"), &exp.Mode, exposureModes, (int)std::size(exposureModes));
		const bool autoISO = (ExposureMode)exp.Mode == ExposureMode::AutoISO;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(autoISO ?
									   T("feature.post_processing.cinematic_camera.auto_iso_desc", "Aperture and shutter stay fixed. Metering adjusts ISO within the selected limits; exposure compensation shifts the metering target. At the limits, the image may remain too dark or too bright.") :
									   T("feature.post_processing.cinematic_camera.manual_exposure_desc", "Aperture, shutter and ISO determine exposure. Scene brightness does not change it automatically; exposure compensation is only used in Auto ISO mode."));
		if (autoISO) {
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso_min", "Minimum ISO"), &exp.MinISO, 25.0f, exp.MaxISO, "%.0f", logSliderFlags);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso_max", "Maximum ISO"), &exp.MaxISO, exp.MinISO, 12800.0f, "%.0f", logSliderFlags);
		} else {
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso", "ISO"), &exp.ISO, 25.0f, 12800.0f, "%.0f", logSliderFlags);
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.frame_rate", "Frame Rate"), &exp.FrameRate, 1.0f, 240.0f, "%.2f fps", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.frame_rate_desc", "Virtual camera frame rate used with the shutter angle to calculate exposure time. Does not change or limit the game's frame rate."));
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.shutter_angle", "Shutter Angle"), &exp.ShutterAngleDeg, 1.0f, 360.0f, "%.0f°", ImGuiSliderFlags_AlwaysClamp);
		if (autoISO)
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.exposure_compensation", "Exposure Compensation"), &exp.ExposureCompensationEV, -5.0f, 5.0f, "%+.2f EV", ImGuiSliderFlags_AlwaysClamp);

		if (const auto* state = GetState()) {
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.shutter_readout", "Shutter: 1/%.2f s"), 1.0f / std::max(state->ShutterTimeS, 1e-6f));
		}
		Util::SettingHint(T("feature.post_processing.cinematic_camera.exposure_note",
							  "Exposure processing is active while Cinematic Camera is active. Metering area and adaptation speed are configured in Histogram Auto Exposure. Motion Blur follows the shutter angle."),
			false);

		// FOV ownership status.
		ImGui::Spacing();
		ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.fov_status", "Camera FOV: %s"), GetFovStateText());
		if (fovState == FovState::ExternallyModified) {
			Util::SettingHint(T("feature.post_processing.cinematic_camera.fov_external_note",
								  "Another mod changed the FOV after the last write. Cinematic Camera keeps the external value; changing focal length or filmback starts a new write."),
				false);
		}
	}
}
