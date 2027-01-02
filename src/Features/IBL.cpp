#include "IBL.h"
#include "IBL/IBLPasses.h"

#include "State.h"

#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "Globals.h"
#include "RenderGraph/FileTexture.h"

#include "../I18n/I18n.h"

#define I18N_KEY_PREFIX "feature.ibl."

IBL::IBL()
{
	CS_BIND_SETTINGS("ImageBasedLighting", settings, EnableIBL, UseStaticIBL, DALCMode);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	IBL::Settings,
	EnableIBL,
	PreserveFogLuminance,
	UseStaticIBL,
	DALCAmount,
	EnvIBLScale,
	SkyIBLScale,
	EnvIBLSaturation,
	SkyIBLSaturation,
	FogAmount,
	DALCMode,
	DisableInWorldMap,
	DisableInLoadingScreen,
	EnableReflectionFallback,
	ReflectionFallbackDistance)

void IBL::DrawSettings()
{
	const bool managedByENB = IsManagedByENB();
	const Util::LockedSection enbLock(managedByENB,
		T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
	Util::DefaultsWhileActive<Settings> shownSettings(settings, managedByENB);
	auto& settings = shownSettings.Shown();  // hides the member, which the page must not touch while it is managed

	Util::Checkbox(T(TKEY("enable_ibl"), "Enable IBL"), settings.EnableIBL);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ibl_tooltip"), "Toggle IBL. When enabled, ambient lighting is derived from cubemap spherical harmonics instead of the vanilla system."));
	}
	ImGui::SliderFloat(T(TKEY("env_ibl_scale"), "Env IBL Scale"), &settings.EnvIBLScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("env_ibl_scale_tooltip"), "Intensity multiplier for the environment IBL (from Dynamic Cubemaps).\nControls how strongly the surrounding environment contributes to ambient lighting."));
	}
	ImGui::SliderFloat(T(TKEY("sky_ibl_scale"), "Sky IBL Scale"), &settings.SkyIBLScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("sky_ibl_scale_tooltip"), "Intensity multiplier for the sky IBL (from the game's native reflections cubemap).\nControls how strongly the sky contributes to ambient lighting."));
	}
	ImGui::SliderFloat(T(TKEY("env_ibl_saturation"), "Env IBL Saturation"), &settings.EnvIBLSaturation, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("env_ibl_saturation_tooltip"), "Color saturation of the environment IBL.\nLower values produce more neutral ambient light; higher values produce more vivid color."));
	}
	ImGui::SliderFloat(T(TKEY("sky_ibl_saturation"), "Sky IBL Saturation"), &settings.SkyIBLSaturation, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("sky_ibl_saturation_tooltip"), "Color saturation of the sky IBL.\nLower values produce more neutral ambient light; higher values produce more vivid color."));
	}
	ImGui::SliderFloat(T(TKEY("dalc_amount"), "DALC Amount"), &settings.DALCAmount, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("dalc_amount_tooltip"),
							  "Blends the IBL brightness toward the game's vanilla ambient (DALC) level.\n"
							  "0 = no matching (pure IBL brightness), 1 = fully matched to vanilla ambient."));
	}
	{
		const char* dalcModeNames[] = {
			T(TKEY("dalc_mode_luminance_ratio"), "Luminance Ratio"),
			T(TKEY("dalc_mode_color_ratio"), "Color Ratio"),
			T(TKEY("dalc_mode_dalc_plus_sky"), "DALC + Sky"),
			T(TKEY("dalc_mode_dalc_plus_sky_directional"), "DALC + Sky (Directional)")
		};
		Util::Combo(T(TKEY("dalc_mode"), "DALC Mode"), settings.DALCMode, dalcModeNames, IM_ARRAYSIZE(dalcModeNames));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("dalc_mode_tooltip"),
								  "How the DALC-to-IBL brightness ratio is computed:\n"
								  "Luminance Ratio: Scalar ratio from overall luminance (loses DALC color tint).\n"
								  "Color Ratio: Per-channel ratio (preserves DALC color tint).\n"
								  "DALC + Sky: Uses vanilla ambient as base, sky IBL on top. Skylighting only affects sky.\n"
								  "DALC + Sky (Directional): Same, but Skylighting also dims vanilla ambient per-direction."));
		}
	}
	Util::Checkbox(T(TKEY("use_static_ibl"), "Use Static IBL For Out-of-World Objects"), settings.UseStaticIBL);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_static_ibl_tooltip"), "Uses pre-baked static IBL cubemap textures for objects rendered outside the game world (e.g. inventory items, loading screens)."));
	}
	ImGui::Checkbox(T(TKEY("enable_reflection_fallback"), "Reflection Cubemap Distance Fallback"), (bool*)&settings.EnableReflectionFallback);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_reflection_fallback_tooltip"), "Fades the dynamic environment IBL toward the ReflectionsCubemap-only IBL at distance, matching Water's reflection cubemap distance fallback."));
	}
	ImGui::SliderFloat(T(TKEY("reflection_fallback_distance"), "Reflection Fallback Distance"), &settings.ReflectionFallbackDistance, 0.0f, 100000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("reflection_fallback_distance_tooltip"), "Distance at which IBL is fully transitioned to the ReflectionsCubemap-only contribution."));
	}
	ImGui::SliderFloat(T(TKEY("fog_mix"), "Fog Mix"), &settings.FogAmount, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("fog_mix_tooltip"), "Blends the fog color toward the IBL ambient color.\n0 = vanilla fog, 1 = fog fully tinted by IBL."));
	}
	ImGui::Checkbox(T(TKEY("preserve_fog_luminance"), "Preserve Fog Luminance"), (bool*)&settings.PreserveFogLuminance);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("preserve_fog_luminance_tooltip"), "When Fog Mix is active, rescales the IBL-tinted fog to keep the original fog brightness.\nPrevents fog from becoming too bright or too dark."));
	}
	ImGui::Checkbox(T(TKEY("disable_in_world_map"), "Disable in world map"), &settings.DisableInWorldMap);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("disable_in_world_map_tooltip"), "Disables IBL while the world map is open."));
	}
	ImGui::Checkbox(T(TKEY("disable_in_loading_screen"), "Disable in loading screens"), &settings.DisableInLoadingScreen);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("disable_in_loading_screen_tooltip"), "Disables IBL during loading screens and the main menu."));
	}
}

#undef I18N_KEY_PREFIX

void IBL::LoadSettings(json& o_json)
{
	settings = o_json;
}

void IBL::SaveSettings(json& o_json)
{
	o_json = settings;
}

void IBL::RestoreDefaultSettings()
{
	settings = {};
}

IBL::PerFrame IBL::GetCommonBufferData() const
{
	const bool sceneDisabled = IsDisabledForCurrentScene();
	const bool managedByENB = IsManagedByENB();
	const Settings source = managedByENB ? Settings{} : settings;
	// Adopted: the graph projects what a mode reads from the revision that adopts it.
	PerFrame data = {
		.EnableIBL = sceneDisabled ? 0u : settings.EnableIBL.Adopted(),
		.PreserveFogLuminance = source.PreserveFogLuminance,
		.UseStaticIBL = managedByENB ? source.UseStaticIBL.Get() : settings.UseStaticIBL.Adopted(),
		.DALCAmount = source.DALCAmount,
		.EnvIBLScale = source.EnvIBLScale,
		.SkyIBLScale = source.SkyIBLScale,
		.EnvIBLSaturation = source.EnvIBLSaturation,
		.SkyIBLSaturation = source.SkyIBLSaturation,
		.FogAmount = source.FogAmount,
		.DALCMode = settings.DALCMode.Adopted(),
		.EnableReflectionFallback = source.EnableReflectionFallback,
		.ReflectionFallbackDistance = source.ReflectionFallbackDistance,
		.ENBSkyFalloff = globals::features::effects11.OwnsFeature(E11Handoff::Feature::IBL)
	};

	if (!sceneDisabled && managedByENB) {
		auto& settingManager = SettingManager::GetSingleton();
		data.EnableIBL = Util::IsInterior() ? 0u : 1u;
		data.EnvIBLScale = 0.0f;
		data.SkyIBLScale = settingManager.GetInterpolatedTimeOfDayValue("MultiplicativeAmount", "IMAGEBASEDLIGHTING");
		data.DALCAmount = 1.0f;
		data.EnvIBLSaturation = 1.0f;
		data.SkyIBLSaturation = 1.0f;
		data.DALCMode = 3;
		data.FogAmount = 0.0f;
	}

	return data;
}

bool IBL::IsManagedByENB() const
{
	return globals::features::effects11.OwnsFeature(E11Handoff::Feature::IBL) && SettingManager::GetSingleton().GetValue<bool>("EnableImageBasedLighting", "EFFECT");
}

bool IBL::IsDisabledForCurrentScene() const
{
	const auto state = globals::state;
	if (!state)
		return false;

	const bool inLoadingScreen = settings.DisableInLoadingScreen && state->IsMainOrLoadingMenuOpen();
	const bool inWorldMap = settings.DisableInWorldMap && state->isMapMenuOpen;
	return inLoadingScreen || inWorldMap;
}

void IBL::SetupResources()
{
	IBLPasses::Get().Setup();
	graphStaticDiffuse = RenderGraph::PublishFileTexture("Data\\Shaders\\IBL\\DiffuseIBL.dds", kStaticDiffuseId);
	graphStaticSpecular = RenderGraph::PublishFileTexture("Data\\Shaders\\IBL\\SpecIBL.dds", kStaticSpecularId);
}
