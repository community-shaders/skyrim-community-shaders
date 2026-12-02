#pragma once

// FLICK (FUCK.dll), an ImGui menu framework. It sets up ImGui with imgui_impl_dx11 on the game's device in its hook after the
// engine's D3D init (AE 77226), reading the swap chain's description there first, and draws from its HUDMenu and CursorMenu
// PostDisplay hooks and its Present hook. In native mode its resources are made but its draws fail (tripwire handles), and its
// next ImGui frame crashes (ImGui::ItemAdd or ImGui::End, FUCK.dll+0x10DF25 / +0x10759E). When FLICK cannot read the swap
// chain's description it logs that, leaves ImGui uninitialised and skips its draws from then on. Native mode therefore refuses
// it that description: FLICK stays loaded and draws nothing.
//
// Detection Meter and dMenu use the same pattern but are not refused: Detection Meter's released build shows a message box
// when the read fails, which stops the game, and neither crashed in native (they draw only while their meter or menu shows).
// The way to draw any of them in native is an overlay API (org-extension-api-notes.md, "An overlay pass after the UI";
// mod-compatibility.md).

namespace Compat::Flick
{
	/**
	 * @brief Any thread: whether native mode's swap chain refuses its description to the code at a_caller, because it is FLICK's.
	 * Logs the first refusal. The swap chain asks only in native mode.
	 */
	bool RefuseNativeSwapChainDesc(const void* a_caller);
}
