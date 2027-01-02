#include "ExtendedTranslucency.h"

#include "../I18n/I18n.h"
#include "../Util.h"

#define I18N_KEY_PREFIX "feature.extended_translucency."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedTranslucency::Settings,
	AlphaMode,
	AlphaReduction,
	AlphaSoftness,
	AlphaStrength,
	SkinnedOnly);

void ExtendedTranslucency::DrawSettings()
{
	const char* AlphaModeNames[] = {
		T(TKEY("alpha_mode_disabled"), "0 - Disabled"),
		T(TKEY("alpha_mode_rim_edge"), "1 - Rim Edge"),
		T(TKEY("alpha_mode_isotropic_fabric"), "2 - Isotropic Fabric, Glass, ..."),
		T(TKEY("alpha_mode_anisotropic_fabric"), "3 - Anisotropic Fabric"),
	};

	static constexpr int AlphaModeSize = static_cast<int>(std::size(AlphaModeNames));

	bool changed = false;
	if (ImGui::Combo(T(TKEY("default_material_model"), "Default Material Model"), (int*)&settings.AlphaMode, AlphaModeNames, AlphaModeSize)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("default_material_model_tooltip"),
							  "Anisotropic translucency will adjust the opacity based on your view angle to the translucent surface.\n"
							  "  - Disabled: No anisotropic translucency, flat alpha.\n"
							  "  - Rim Edge: Naive rim light effect with no physics model, the edge of the geometry is always opaque even its full transparent.\n"
							  "  - Isotropic Fabric: Imaginary fabric weaved from threads in one direction, respect normal map, also works well for layer of glass panels.\n"
							  "  - Anisotropic Fabric: Common fabric weaved from tangent and birnormal direction, ignores normal map.\n"));
	}
	if (ImGui::Checkbox(T(TKEY("skinned_mesh_only"), "Skinned Mesh Only"), &settings.SkinnedOnly)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("skinned_mesh_only_tooltip"), "Control if this effect should only apply to skinned mesh. Check this option if you are seeing undesired effects on random objects."));
	}

	if (ImGui::SliderFloat(T(TKEY("transparency_increase"), "Transparency Increase"), &settings.AlphaReduction, 0, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("transparency_increase_tooltip"), "Translucent material will make the material more opaque on average, which could be different from the intent. Reduce the alpha to counter this effect and increase the dynamic range of the output."));
	}

	if (ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &settings.AlphaSoftness, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("softness_tooltip"), "Control the softness of the alpha increase, increase the softness reduce the increased amount of alpha."));
	}

	if (ImGui::SliderFloat(T(TKEY("blend_weight"), "Blend Weight"), &settings.AlphaStrength, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("blend_weight_tooltip"), "Control the blend weight of the effect applied to the final result."));
	}
}

void ExtendedTranslucency::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	settings.AlphaReduction = Util::ClampFinite(settings.AlphaReduction, defaults.AlphaReduction, 0.0f, 1.0f);
	settings.AlphaSoftness = Util::ClampFinite(settings.AlphaSoftness, defaults.AlphaSoftness, 0.0f, 1.0f);
	settings.AlphaStrength = Util::ClampFinite(settings.AlphaStrength, defaults.AlphaStrength, 0.0f, 1.0f);
}

void ExtendedTranslucency::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ExtendedTranslucency::RestoreDefaultSettings()
{
	settings = {};
}

#undef I18N_KEY_PREFIX
