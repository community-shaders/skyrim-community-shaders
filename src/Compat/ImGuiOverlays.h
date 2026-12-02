#pragma once

// ImGui overlay plugins that draw with imgui_impl_dx11 on the game's device: FLICK (FUCK.dll), Detection Meter
// (MaxsuDetectionMeter.dll) and dMenu (dmenu.dll). Each sets up ImGui in its hook after the engine's D3D init (AE 77226), and
// each reads the swap chain's description there first. When that read fails, each logs it, leaves ImGui uninitialised and
// skips its draws from then on.
//
// Native mode has no D3D11 for them: its device makes their resources, but their draws fail (tripwire handles). FLICK then
// crashes in its next ImGui frame (ImGui::ItemAdd or ImGui::End, FUCK.dll+0x10DF25 / +0x10759E). Detection Meter and dMenu
// draw only while their meters or menu show, so they were not seen failing, but they reach the same draws. Native mode
// therefore refuses the three of them the swap chain's description: they stay loaded and draw nothing, which is what native
// can give them until CS has an overlay API (org-extension-api-notes.md, "An overlay pass after the UI";
// mod-compatibility.md).

namespace Compat::ImGuiOverlays
{
	/**
	 * @brief Any thread: whether native mode's swap chain refuses its description to the code at a_caller, because it is one of
	 * the ImGui overlay plugins. Logs the first refusal per plugin. The swap chain asks only in native mode.
	 */
	bool RefuseNativeSwapChainDesc(const void* a_caller);
}
