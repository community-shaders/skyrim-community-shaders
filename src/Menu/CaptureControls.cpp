#include "CaptureControls.h"

#include "Diagnostics/Capture/Capture.h"
#include "Diagnostics/Sections/IntelPanel.h"
#include "Diagnostics/Sections/RadeonPanel.h"
#include "Diagnostics/Sections/Recovery.h"
#include "FeatureListRenderer.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "MenuIcons.h"
#include "SettingsSections.h"
#include "Utils/FileSystem.h"
#include "Utils/UI.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "menu.capture."

namespace CaptureControls
{
	namespace
	{
		namespace Capture = Diagnostics::Capture;
		namespace Recovery = Diagnostics::Sections::Recovery;

		int seconds = 10;

		void DrawCancel()
		{
			if (Util::Button(T("common.cancel", "Cancel")))
				Capture::Cancel();
		}

		const char* LastSessionText(Recovery::End a_end)
		{
			switch (a_end) {
			case Recovery::End::DeviceLost:
				return T(TKEY("last_session_device"), "In the last session the graphics device was lost.");
			case Recovery::End::Hang:
				return T(TKEY("last_session_hang"), "In the last session the game stopped responding.");
			case Recovery::End::Crash:
				return T(TKEY("last_session_crash"), "The last session crashed.");
			case Recovery::End::CutOff:
				return T(TKEY("last_session_cut_off"), "The last session ended before a diagnostic capture was written.");
			default:
				return T(TKEY("last_session_unknown"), "The last session did not end normally.");
			}
		}

		void DrawLastSession()
		{
			const auto end = Recovery::Offered();
			if (!end)
				return;
			ImGui::TextWrapped("%s", LastSessionText(*end));
			if (Util::Button(T(TKEY("last_session_package"), "Package its logs")))
				(void)Recovery::Package();
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("last_session_tooltip"),
					"Writes one zip to send to the developer, with that session's logs, crash and hang reports, and a capture that was cut off. "
					"A crash dump holds small parts of the game's memory."));
			ImGui::SameLine();
			if (Util::Button(T(TKEY("last_session_discard"), "Discard")))
				Recovery::Discard();
		}
	}

	void Draw()
	{
		const auto status = Capture::GetStatus();
		if (status.phase == Capture::Phase::Idle)
			DrawLastSession();
		switch (status.phase) {
		case Capture::Phase::Idle:
			{
				if (Util::LabeledButton("##Capture", Icons::TI(ICON_TI_FILE_EXPORT), T(TKEY("button"), "Create diagnostic capture")))
					Capture::Request(static_cast<float>(seconds), false);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T(TKEY("button_tooltip"),
						"Records what Community Shaders is doing for a few seconds and writes one zip to send to the developer. Press it while the "
						"problem is visible (slow frames, see-through characters), then close the menu: the capture starts two seconds later. The zip "
						"holds your logs, settings, load order and a screenshot."));
				ImGui::SameLine();
				ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
				ImGui::SliderInt("##CaptureSeconds", &seconds, 5, 30, T(TKEY("seconds"), "%d s"));
				break;
			}
		case Capture::Phase::Armed:
			ImGui::TextWrapped("%s", T(TKEY("armed"), "Close the menu: the capture starts two seconds after it closes."));
			DrawCancel();
			break;
		case Capture::Phase::Priming:
			ImGui::TextWrapped("%s", T(TKEY("priming"), "Taking the pictures and waiting for the GPU's timings: the recording starts after them."));
			DrawCancel();
			break;
		case Capture::Phase::Recording:
			ImGui::ProgressBar(status.progress, ImVec2(ImGui::GetFontSize() * 16.0f, 0.0f), T(TKEY("recording"), "Recording"));
			ImGui::SameLine();
			DrawCancel();
			break;
		case Capture::Phase::Finishing:
		case Capture::Phase::Packaging:
			ImGui::TextUnformatted(T(TKEY("packaging"), "Writing the capture..."));
			DrawCancel();
			break;
		}
		if (status.phase == Capture::Phase::Idle && !status.lastResult.empty()) {
			ImGui::TextWrapped("%s %s", T(TKEY("last"), "Last capture:"), Util::PathHelpers::ToUtf8(status.lastResult).c_str());
			if (Util::Button(T(TKEY("show"), "Show in folder")))
				Util::FileHelpers::OpenWithShell(status.lastResult.parent_path());
		}
		if (!status.lastError.empty())
			ImGui::TextWrapped("%s", status.lastError.c_str());
		// The AMD GPU capture's setting and its tool's status.
		Diagnostics::Sections::Radeon::DrawControls();
		// The Intel GPU capture's setting and whether its counters are available.
		Diagnostics::Sections::Intel::DrawControls();
	}

	void DrawLink()
	{
		if (Util::LabeledButton("##OpenCapture", Icons::TI(ICON_TI_FILE_EXPORT), T(TKEY("open"), "Diagnostic capture..."))) {
			globals::menu->GetSettings().LastSettingsSection = std::string(SettingsSectionIds::kCapture);
			globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kSettings));
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("open_tooltip"), "Opens the page that records a problem into one zip to send to the developer."));
	}

	void RequestNow() { Capture::Request(static_cast<float>(seconds), true); }
}

#undef I18N_KEY_PREFIX
