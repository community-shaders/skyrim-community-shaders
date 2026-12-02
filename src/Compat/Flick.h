#pragma once

#include <string_view>

// FLICK (FUCK.dll), an ImGui menu framework. It sets up ImGui with imgui_impl_dx11 on the game's device in its hook after the
// engine's D3D init (AE 77226), and draws from its HUDMenu and CursorMenu PostDisplay hooks and its Present hook. Native mode
// has no D3D11 for it: its resources are made but its draws fail (tripwire handles), and its next ImGui frame crashes
// (ImGui::ItemAdd or ImGui::End, FUCK.dll+0x10DF25 / +0x10759E). Refusing it the swap chain's description, which makes it skip
// its ImGui init, only moves the crash: its input hook then calls ImGui::GetMousePos with no ImGui context (FUCK.dll+0x10AD17,
// at the main menu). So native mode stops at device creation with a message that names FLICK, as it does for anything else
// that still needs DXVK (mod-compatibility.md).

namespace Compat::Flick
{
	/** @brief Main thread, at native mode's device creation: why native mode cannot run with FLICK, or empty when FLICK is not loaded. */
	std::string_view NativeBlocker();
}
