#include "Features/CameraLatencyFix.h"

#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "I18n/I18n.h"
#include "Input/InputThread.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "feature.camera_latency_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CameraLatencyFix::Settings,
	EarlyPoll,
	LateLook,
	AutoDisable,
	MaxCorrectionDegrees,
	RawInput)

CameraLatencyFix::CameraLatencyFix()
{
	settings.EarlyPoll.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.EarlyPoll"));
	settings.LateLook.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.LateLook"));
	settings.AutoDisable.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.AutoDisable"));
	settings.MaxCorrectionDegrees.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.MaxCorrectionDegrees"));
	settings.RawInput.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.RawInput"));
}

void CameraLatencyFix::DrawSettings()
{
	Util::Checkbox(T(TKEY("early_poll"), "Early Input Poll"), settings.EarlyPoll);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("early_poll_tooltip"),
							  "Reads mouse, keyboard and gamepad at the start of each game update instead of near its end, so the update that follows "
							  "a move already uses it. Saves one game update of look and control latency in every renderer."));
	}

	const bool native = RenderGraph::Engine::Native::Requested();
	{
		auto _ = Util::DisableGuard(!native);
		Util::Checkbox(T(TKEY("late_look"), "Late Look"), settings.LateLook);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("late_look_tooltip"),
							  "Native renderer only. Each rendered frame turns the view by the look input the game has not shown yet, with the game's own "
							  "sensitivity and limits, so the view follows the mouse at the render rate. The game applies the same input at its next update."));
	}
	{
		auto _ = Util::DisableGuard(!native || !settings.LateLook);
		Util::Checkbox(T(TKEY("auto_disable"), "Turn Off When Look Input Is Reshaped"), settings.AutoDisable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("auto_disable_tooltip"),
								  "Late look compares where each game update's camera lands with where it predicted. When another mod changes what look "
								  "input does (smoothing, sensitivity curves), the two keep differing and late look turns itself off."));
		}
		Util::SliderFloat(T(TKEY("max_correction"), "Largest Correction"), settings.MaxCorrectionDegrees, 1.0f, 30.0f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("max_correction_tooltip"),
								  "The most late look turns the view ahead of the game, for yaw and pitch each. The game prepares culling and portals for a "
								  "view this much wider, so larger values cost a little more in interiors."));
		}
	}
	{
		auto _ = Util::DisableGuard(!native);
		Util::Checkbox(T(TKEY("raw_input"), "Read the Mouse With Raw Input"), settings.RawInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("raw_input_tooltip"),
							  "Native renderer only. Community Shaders reads the mouse and gamepad on its own thread. On: the mouse comes from Windows "
							  "Raw Input, every report as it arrives, and the cursor is kept inside the game window while you play. Off: the same thread "
							  "reads the game's DirectInput mouse 1000 times a second instead. Turn it off if another mod that reads the mouse stops "
							  "working. The thread also switches to DirectInput by itself when another program keeps taking Raw Input."));
	}
}

void CameraLatencyFix::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const auto chain = CameraLatency::UpdateChain::GetStats();
	ImGui::Text(T(TKEY("debug_early_poll"), "Early polls: %llu, Poll controls jobs skipped: %llu, polled: %llu"), chain.earlyPolls, chain.jobSkips, chain.jobPolls);
	if (!RenderGraph::Engine::Native::Requested()) {
		ImGui::Text("%s", T(TKEY("debug_late_look_native_only"), "Late look runs with the native renderer only."));
		return;
	}
	const auto input = Input::Thread::GetStats();
	const char* source = T(TKEY("debug_input_source_none"), "not running");
	if (input.source == Input::Thread::Source::RawInput)
		source = T(TKEY("debug_input_source_raw"), "Raw Input");
	else if (input.source == Input::Thread::Source::DirectInput && input.bySetting)
		source = T(TKEY("debug_input_source_dinput_setting"), "DirectInput (setting)");
	else if (input.source == Input::Thread::Source::DirectInput)
		source = T(TKEY("debug_input_source_dinput"), "DirectInput (fallback)");
	ImGui::Text(T(TKEY("debug_input_source"), "Mouse source: %s"), source);
	ImGui::Text(T(TKEY("debug_input_thread"), "Raw Input reports: %llu, registration lost: %llu, DirectInput reads: %llu"), input.reports, input.registrationLost,
		input.fallbackReads);
	ImGui::Text(T(TKEY("debug_input_pad"), "Gamepad: %s, polls: %llu"),
		input.padConnected ? T(TKEY("debug_input_pad_connected"), "connected") : T(TKEY("debug_input_pad_none"), "none"), input.padPolls);
	ImGui::Text(T(TKEY("debug_input_clip"), "Cursor confined: %s (confined %llu times, released %llu)"),
		input.clipped ? T(TKEY("debug_input_clip_yes"), "yes") : T(TKEY("debug_input_clip_no"), "no"), input.clips, input.clipReleases);
	const auto tap = CameraLatency::InputTap::GetStats();
	ImGui::Text(T(TKEY("debug_tap"), "Mouse reads: game %llu, render %llu; polls with a gamepad gain: %llu"), tap.gameReads, tap.renderReads, tap.padPolls);
	const auto look = CameraLatency::LateLook::GetStats();
	ImGui::Text(T(TKEY("debug_corrected"), "Renders: %llu, corrected: %llu, reset at cuts: %llu"), look.renders, look.corrected, look.historyResets);
	ImGui::Text(T(TKEY("debug_correction"), "Correction: mean %.2f deg, max %.2f deg"), look.meanCorrectionDeg, look.maxCorrectionDeg);
	ImGui::Text(T(TKEY("debug_residual"), "Residual: mean %.3f deg, max %.3f deg over %llu updates, last window %.0f%%"), look.meanResidualDeg, look.maxResidualDeg,
		look.residualUpdates, look.windowRatio * 100.0);
	const auto& locked = look.locked;
	ImGui::Text(T(TKEY("debug_locked"), "Not corrected: off %llu, not world %llu, menu %llu, latch %llu, camera %llu, input %llu"), locked[1], locked[2], locked[3],
		locked[4], locked[5], locked[6]);
	ImGui::Text(T(TKEY("debug_pitch_gain"), "Learned pitch: %.6f rad a count"), look.pitchPerCount);
	if (look.autoDisabled) {
		ImGui::TextWrapped("%s", T(TKEY("debug_auto_disabled"), "Late look turned itself off: the game's camera kept differing from the prediction."));
		if (Util::Button(T(TKEY("debug_clear_auto_disable"), "Turn Late Look Back On")))
			CameraLatency::LateLook::ClearAutoDisable();
	}
}

void CameraLatencyFix::PostPostLoad()
{
	if (REL::Module::IsVR()) {
		loaded = false;
		failedLoadedMessage = "Camera Latency Fix does not support VR.";
		logger::info("[CameraLatencyFix] VR: not installed");
		return;
	}
	const bool native = RenderGraph::Engine::Native::Requested();
	CameraLatency::UpdateChain::Install(native);
	if (native) {
		CameraLatency::InputTap::Install();
		CameraLatency::LateLook::Install();
	}
}

void CameraLatencyFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CameraLatencyFix::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MaxCorrectionDegrees = std::clamp(settings.MaxCorrectionDegrees.Get(), 1.0f, 30.0f);
}

void CameraLatencyFix::RestoreDefaultSettings()
{
	settings = {};
}
