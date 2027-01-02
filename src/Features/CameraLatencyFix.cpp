#include "Features/CameraLatencyFix.h"

#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "I18n/I18n.h"
#include "Utils/UI.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "feature.camera_latency_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CameraLatencyFix::Settings,
	UnlockThirdPersonYaw,
	RawInput)

CameraLatencyFix::CameraLatencyFix()
{
	lateLook.Bind(CS::SettingRegistry::Declare("CameraLatencyFix.LateLook"));
	CS_BIND_SETTINGS("CameraLatencyFix", settings, UnlockThirdPersonYaw, RawInput);
}

Feature::BootToggleLock CameraLatencyFix::GetBootToggleLock() const
{
	return { T(TKEY("always_on"), "Always on"),
		T(TKEY("always_on_tooltip"),
			"Without it the view turns only as often as the game updates, which looks like stutter at higher frame rates.") };
}

void CameraLatencyFix::DrawDeveloperOptions()
{
	Util::Checkbox(T(TKEY("late_look"), "Late Look"), lateLook);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("late_look_tooltip"),
							  "Community Shaders turns the camera by your mouse and gamepad itself, with the game's sensitivity "
							  "settings, and each rendered frame turns the view by the input read since the last game update, so the view follows the "
							  "mouse at the render rate. Camera mods that change how look input turns the camera have no effect while this is on. "
							  "Not saved: it is on again the next time the game starts."));
	}
}

void CameraLatencyFix::DrawSettings()
{
	if (!hooksInstalled)
		Util::Text::WrappedWarning("%s", T(TKEY("not_installed"),
											 "Another mod changed the game's input code, so this fix is not running and the settings below do nothing. "
											 "CommunityShaders.log has the details."));
	{
		const bool tdm = CameraLatency::LateLook::TrueDirectionalMovementLoaded();
		auto _ = Util::DisableGuard(!lateLook || tdm);
		bool unlock = settings.UnlockThirdPersonYaw || tdm;
		if (ImGui::Checkbox(T(TKEY("unlock_third_person_yaw"), "Free Third-Person Camera"), &unlock) && !tdm)
			settings.UnlockThirdPersonYaw = unlock;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("unlock_third_person_yaw_tooltip"),
							  "In third person: turning the mouse turns the camera around the character instead of turning the "
							  "character, as the game does while you stand with your weapon sheathed. The character then keeps facing its way when it "
							  "moves or draws a weapon, unless a mod turns it. Always on while True Directional Movement is installed, which turns "
							  "the character toward where it moves."));
	}
	Util::Checkbox(T(TKEY("raw_input"), "Read the Mouse With Raw Input"), settings.RawInput);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("raw_input_tooltip"),
							  "Community Shaders reads the mouse and gamepad on its own thread. On: the mouse comes from Windows "
							  "Raw Input, every report as it arrives. Off: the same thread reads the game's DirectInput mouse 1000 times a second "
							  "instead. Either way the cursor is kept inside the game window while you play. Turn it off if another mod that reads the mouse stops "
							  "working. The thread also switches to DirectInput by itself when another program keeps taking Raw Input."));
	}
}

void CameraLatencyFix::PostPostLoad()
{
	// Each part needs the others, since late look applies the tap's counts at the early poll. So none goes in when another plugin holds a site.
	const bool poll = CameraLatency::UpdateChain::SiteIsEngines();
	const bool tap = CameraLatency::InputTap::SiteIsEngines();
	if (!poll || !tap) {
		logger::warn("[CameraLatencyFix] the early poll and late look are not installed: the game reads its input itself");
		return;
	}
	// Late look first, since it alone can fail, and the others then must not go in.
	if (!CameraLatency::LateLook::Install()) {
		logger::warn("[CameraLatencyFix] the camera shake could not be hooked, so nothing is installed: the game reads its input itself");
		return;
	}
	CameraLatency::UpdateChain::Install();
	CameraLatency::InputTap::Install();
	hooksInstalled = true;
}

void CameraLatencyFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CameraLatencyFix::LoadSettings(json& o_json)
{
	settings = o_json;
}

void CameraLatencyFix::RestoreDefaultSettings()
{
	settings = {};
}
