#include "DualQuaternionSkinning.h"

#include <imgui.h>

#include "../I18n/I18n.h"

#define I18N_KEY_PREFIX "feature.dual_quaternion_skinning."

void DualQuaternionSkinning::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("compile_time_note"), "Dual Quaternion Skinning operates purely at shader compile time across Lighting, Effect, and Utility vertex passes with zero per-draw CPU or constant-buffer overhead."));
	ImGui::Spacing();
	ImGui::TextWrapped("%s", T(TKEY("toggle_note"), "Use 'Disable at Boot' in the feature header and restart the game to switch cleanly between Dual Quaternion Skinning and vanilla Linear Blend Skinning."));
}

#undef I18N_KEY_PREFIX
