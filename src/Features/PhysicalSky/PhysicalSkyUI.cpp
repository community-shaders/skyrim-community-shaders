// The Physical Sky settings UI: the tab bar, the General, Celestials and Atmosphere tabs,
// the scene aerosol picker, and the Debug section.
// It is kept apart from PhysicalSky.cpp, which holds the rendering, so each file stays readable.
// The cloud and weather tabs are in PhysicalSkyCloudsUI.cpp.

#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyInternal.h"
#include "Snapshot/EngineReads.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <imgui_stdlib.h>

#include "CSEditor/SceneManager/SceneSettingsContextRules.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/Effects11.h"
#include "Features/ViewAtmosphere.h"
#include "I18n/I18n.h"
#include "Features/LinearLighting.h"
#include "PostProcessingMode.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.physical_sky."
#include "Util.h"
#include "Utils/DebugSection.h"

using PhysicalSkyDetail::ClampLightColor;
using PhysicalSkyDetail::GetCurrentWorldspaceEditorID;
using PhysicalSkyDetail::GetWorkingLuminance;
using PhysicalSkyDetail::sceneAerosolPicker;

namespace
{
	bool IsCurrentCellInterior()
	{
		auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
		auto* cell = player ? player->GetParentCell() : nullptr;
		return cell && cell->IsInteriorCell();
	}

	std::string TrimEditorID(std::string editorID)
	{
		const auto first = std::ranges::find_if_not(editorID, [](unsigned char c) {
			return std::isspace(c);
		});
		const auto last = std::find_if_not(editorID.rbegin(), editorID.rend(), [](unsigned char c) {
			return std::isspace(c);
		}).base();

		if (first >= last)
			return {};

		return { first, last };
	}

	void InfoBox(const char* str)
	{
		if (ImGui::BeginTable("Info", 1, ImGuiTableFlags_BordersOuter | ImGuiTableFlags_SizingStretchSame, { -1, 0 })) {
			ImGui::TableNextColumn();
			ImGui::TextWrapped(str);
			ImGui::EndTable();
		}
	}

	constexpr float kSunIlluminanceSpeed = 0.1f;
	constexpr float kMoonIlluminanceSpeed = 0.001f;

	/** @brief Lux control that scales all channels of a light color together, preserving its chromaticity. */
	void DrawIlluminanceControl(const char* label, float3& color, float speed)
	{
		SceneWidgetInterceptor::InterceptFloat3(label, &color.x, [&](float* rgb) {
			float3 bound{ rgb[0], rgb[1], rgb[2] };
			const float previous = GetWorkingLuminance(bound);
			float illuminance = previous;
			if (!ImGui::DragFloat(label, &illuminance, speed, 0.f, FLT_MAX, "%.3f lux", ImGuiSliderFlags_AlwaysClamp) || !std::isfinite(illuminance))
				return false;
			bound = previous > 0.f ? bound * (illuminance / previous) : float3(illuminance);
			rgb[0] = bound.x;
			rgb[1] = bound.y;
			rgb[2] = bound.z;
			return true;
		});
	}

	////////////////////////////////////////////////////////////////////////////////////////////////
	// Scene-scoped aerosol authoring.
	//
	// The scene layer blends numeric addresses, so a scene can only carry the aerosol appearance as
	// the coefficient triple the shader reads: the mixture, loading and humidity are authoring
	// inputs that derive that triple, and a discrete mixture cannot be interpolated at all. In a
	// scene page the feature therefore draws the picker below, which writes the derived coefficients
	// into the armed context's own entries, and leaves the authoring knobs to the main menu.

	constexpr std::string_view kSceneFeatureShortName = "PhysicalSky";

	/// One scene entry behind the aerosol optics the shader reads.
	struct AerosolOpticsAddress
	{
		std::string_view settingPath;  // a vector member carries its own path; the scalar has none
		std::string_view settingKey;
		const float* value;
	};

	/// The seven addresses a mixture resolves to. A vector's components are separate entries, keyed
	/// by component, which is how the catalog describes them.
	std::array<AerosolOpticsAddress, 7> GetAerosolOpticsAddresses(const Aerosol::Optics& a_optics)
	{
		return { { { "aerosolScatter", "x", &a_optics.scatter.x },
			{ "aerosolScatter", "y", &a_optics.scatter.y },
			{ "aerosolScatter", "z", &a_optics.scatter.z },
			{ "aerosolAbsorption", "x", &a_optics.absorption.x },
			{ "aerosolAbsorption", "y", &a_optics.absorption.y },
			{ "aerosolAbsorption", "z", &a_optics.absorption.z },
			{ "", "aerosolPhaseG", &a_optics.phaseG } } };
	}

	std::vector<std::string> GetAerosolOpticsSettingPath(const AerosolOpticsAddress& a_address)
	{
		std::vector<std::string> path;
		if (!a_address.settingPath.empty())
			path.emplace_back(a_address.settingPath);
		return path;
	}

	/// Whether an entry this context owns holds a value, rather than being a tombstone.
	bool IsAuthoredAerosolEntry(std::span<const SceneSettingsManager::SettingEntry> a_entries,
		std::optional<size_t> a_index)
	{
		return a_index && *a_index < a_entries.size() && !a_entries[*a_index].deleted;
	}

	/// Writes the coefficients a mixture resolves to into the armed context's own entries, so a
	/// weather or time-of-day transition interpolates the optics rather than switching the mixture.
	/// @return How many addresses the context now authors.
	size_t WriteSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context,
		const Aerosol::Optics& a_optics)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(a_context);
		const auto featureName = std::string(kSceneFeatureShortName);
		const auto addresses = GetAerosolOpticsAddresses(a_optics);

		// Structure first: clearing a tombstone or adding an entry renumbers the entries behind it,
		// so no index may be carried across this pass (the interceptor's guard resolves the same way).
		for (const auto& address : addresses) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			if (!SceneSettingsManager::IsSettingAllowedForType(rules.sceneType, featureName, path, key,
					rules.requireNumeric))
				continue;
			auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (index && !IsAuthoredAerosolEntry(manager->GetContextEntries(a_context), index)) {
				// A tombstone holds no value, so it goes before the new one lands.
				manager->ClearContextTombstone(a_context, featureName, path, key);
				index = std::nullopt;
			}
			if (!index)
				manager->AddContextSetting(a_context, featureName, path, key, true);
		}

		// Value pass: every address the context can hold now resolves to a live entry.
		std::array<SceneSettingsManager::EntryValueUpdate, 7> updates{};
		size_t count = 0;
		for (const auto& address : addresses) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			const auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (!index)
				continue;
			updates[count++] = { *index, json(*address.value) };
		}
		if (count == 0)
			return 0;

		// One atomic update, saved and reapplied once: the adds above only deferred their own save.
		manager->UpdateContextEntryValues(a_context, std::span(updates.data(), count));
		return count;
	}

	/// How many of the coefficients in a context come from the context's own entries.
	size_t CountSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context)
	{
		const Aerosol::Optics none{};
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto featureName = std::string(kSceneFeatureShortName);
		const auto entries = manager->GetContextEntries(a_context);
		size_t authored = 0;
		for (const auto& address : GetAerosolOpticsAddresses(none)) {
			if (IsAuthoredAerosolEntry(entries,
					manager->FindContextUserEntry(a_context, featureName,
						GetAerosolOpticsSettingPath(address), std::string(address.settingKey))))
				++authored;
		}
		return authored;
	}

	/// Drops every coefficient this context authored, restoring inheritance from the layers below.
	void ClearSceneAerosolOptics(const SceneSettingsManager::SceneContextId& a_context)
	{
		const Aerosol::Optics none{};
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto featureName = std::string(kSceneFeatureShortName);
		for (const auto& address : GetAerosolOpticsAddresses(none)) {
			const auto path = GetAerosolOpticsSettingPath(address);
			const auto key = std::string(address.settingKey);
			const auto index = manager->FindContextUserEntry(a_context, featureName, path, key);
			if (index && IsAuthoredAerosolEntry(manager->GetContextEntries(a_context), index))
				manager->RemoveContextSetting(a_context, *index);
		}
	}

	/// The scene page's substitute for the authoring knobs: pick a mixture, and its coefficients
	/// become this context's own. The knobs themselves hold no scene value, which is why the scene
	/// policy bars them.
	void DrawSceneAerosolPicker(const SceneSettingsManager::SceneContextId& a_context,
		const char* const a_typeNames[], int a_typeCount)
	{
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(a_context);
		// Judged on the scalar coefficient, which every context that can hold the aerosol look accepts.
		const bool allowed = SceneSettingsManager::IsSettingAllowedForType(rules.sceneType,
			std::string(kSceneFeatureShortName), {}, "aerosolPhaseG", rules.requireNumeric);

		ImGui::TextWrapped("%s", T(TKEY("aerosol_scene_desc"),
									 "Scenes blend the optical coefficients below, so a mixture is written as the coefficients it resolves to. Particle loading and relative humidity are authoring inputs and are not stored per scene."));

		ImGui::BeginDisabled(!allowed);

		bool changed = false;
		int type = static_cast<int>(sceneAerosolPicker.type);
		if (ImGui::Combo(T(TKEY("aerosol_type"), "Aerosol Type"), &type, a_typeNames, a_typeCount)) {
			sceneAerosolPicker.type = type > 0 && type < static_cast<int>(Aerosol::Type::Count) ?
			                              static_cast<Aerosol::Type>(type) :
			                              Aerosol::Type::Custom;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("aerosol_type_desc"), "OPAC mixtures: continental clean, maritime clean, urban, and desert. Marine particles respond strongly to humidity; urban pollution includes absorbing soot. Dust also contains a water-soluble fraction."));

		if (sceneAerosolPicker.type != Aerosol::Type::Custom) {
			changed |= ImGui::SliderFloat(T(TKEY("aerosol_loading"), "Particle Loading"), &sceneAerosolPicker.loading, 0.f, 10.f, "%.2f x", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_loading_desc"), "Multiplies the selected type's reference dry particle number densities. 1x uses the OPAC reference mixture; 0 removes aerosols. Humidity changes particle size, not this loading. This is not AQI or PM2.5."));
			changed |= ImGui::SliderFloat(T(TKEY("aerosol_humidity"), "Relative Humidity"), &sceneAerosolPicker.humidity, 0.f, 99.f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_humidity_desc"), "Effective relative humidity throughout the aerosol layer. Uses OPAC hygroscopic growth data from 0 to 99% RH. Higher humidity usually increases scattering; absorption and forward scattering follow the selected mixture. Does not simulate condensation or fog droplets."));
		}

		if (changed && sceneAerosolPicker.type != Aerosol::Type::Custom) {
			WriteSceneAerosolOptics(a_context,
				Aerosol::Evaluate(sceneAerosolPicker.type, sceneAerosolPicker.loading, sceneAerosolPicker.humidity));
		}

		const auto authored = CountSceneAerosolOptics(a_context);
		if (authored > 0) {
			ImGui::Text(T(TKEY("aerosol_scene_authored"), "Aerosol coefficients stored for this scene: %zu of 7."), authored);
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("aerosol_scene_clear"), "Clear"))) {
				ClearSceneAerosolOptics(a_context);
				changed = true;
			}
		} else {
			ImGui::TextDisabled("%s", T(TKEY("aerosol_scene_inherited"), "Aerosol coefficients: inherited from the parent settings."));
		}

		ImGui::EndDisabled();

		if (!allowed)
			Util::AddTooltip(T(TKEY("aerosol_scene_unsupported"), "This scene type cannot store aerosol coefficients."), Util::kTooltipWhenDisabled);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////

void PhysicalSky::DrawSettings()
{
	const Util::LockedSection modeLock(PostProcessingMode::Get() != PostProcessingMode::Mode::PostProcessing,
		globals::features::effects11.OwnsFeature(E11Handoff::Feature::PhysicalSky) ?
			T("common.settings_managed_by_enb", "This setting is managed by Effects 11.") :
			T(TKEY("requires_post_processing"), "Physical Sky requires Post Processing mode, which runs Linear Lighting. Select Post Processing on the Post Processing page."));

	if (SceneWidgetInterceptor::IsArmed())
		ImGui::TextWrapped("%s", T(TKEY("scene_settings_hint"), "Scene settings control sunlight, atmosphere and the cloud weather: coverage, altitude, shape, motion, lighting and cirrus. Map source, noise and rendering quality stay global and are hidden while editing a scene. Interior settings require Physical Sky to be enabled for interiors."));

	if (ImGui::BeginTabBar("##PHYSSKY")) {
		if (ImGui::BeginTabItem(T(TKEY("general"), "General"))) {
			SettingsGeneral();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("celestials"), "Celestials"))) {
			SettingsCelestials();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("atmosphere"), "Atmosphere"))) {
			SettingsAtmosphere();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("clouds"), "Clouds"))) {
			SettingsClouds();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("weather_effects"), "Weather Effects"))) {
			SettingsWeatherEffects();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
}

void PhysicalSky::SettingsGeneral()
{
	const auto currentWorldspaceName = GetCurrentWorldspaceEditorID();
	const bool inInterior = IsCurrentCellInterior();

	if (ImGui::BeginTable("Info", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchSame, { -1, 0 })) {
		ImGui::TableNextColumn();
		ImGui::Text("%s", T(TKEY("shader_status"), "Shader Status: "));
		ImGui::TableNextColumn();
		if (shaders.Pending())
			ImGui::TextColored(Util::Colors::GetWarning(), "%s", T(TKEY("compiling"), "Compiling"));
		else if (ShadersOK())
			ImGui::TextColored({ 0, 1, 0, 1 }, T("feature.physical_sky.ok", "OK"));
		else
			ImGui::TextColored({ 1, 0, 0, 1 }, T("feature.physical_sky.error", "ERROR"));

		ImGui::TableNextColumn();
		ImGui::Text("%s", T(TKEY("worldspace"), "Worldspace: "));
		ImGui::TableNextColumn();

		if (inInterior) {
			if (settings.forceEnableAllInteriorCells)
				ImGui::Text("%s", T(TKEY("interior_enabled_forced"), "Interior (Enabled, Forced)"));
			else
				ImGui::Text("%s", T(TKEY("interior_disabled"), "Interior (Disabled)"));
		} else if (!currentWorldspaceName.empty()) {
			if (settings.worldspaceWhitelist.contains(currentWorldspaceName)) {
				ImGui::Text(T(TKEY("enabled_whitelist"), "%s (Enabled, Whitelist)"), currentWorldspaceName.c_str());
			} else if (settings.enableAllExteriorCells) {
				ImGui::Text(T(TKEY("enabled_fallback_z_bottom"), "%s (Enabled, Fallback Z Bottom)"), currentWorldspaceName.c_str());
			} else {
				ImGui::Text(T(TKEY("disabled"), "%s (Disabled)"), currentWorldspaceName.c_str());
			}
		} else {
			ImGui::Text("%s", T(TKEY("unknown_worldspace_unavailable"), "Unknown (Worldspace Unavailable)"));
		}

		ImGui::EndTable();
	}

	Util::Checkbox(T(TKEY("enabled"), "Enabled"), settings.enabled);
	ImGui::SameLine();
	ImGui::Checkbox(T(TKEY("enable_all_exterior_cells"), "Enable All Exterior Cells"), &settings.enableAllExteriorCells);
	Util::HoverTip(T(TKEY("enable_all_exterior_cells_tooltip"), "Runs Physical Sky in every exterior worldspace. Worldspaces missing from the whitelist use Fallback Z Bottom as their ground level."));
	ImGui::SameLine();
	Util::Checkbox(T(TKEY("force_enable_all_interior_cells"), "Force Enable All Interior Cells"), settings.forceEnableAllInteriorCells);
	Util::HoverTip(T(TKEY("force_enable_all_interior_cells_tooltip"), "Runs Physical Sky in every interior cell, using Fallback Z Bottom as the ground level. Mainly useful for interiors with a visible sky."));
	if (settings.enableAllExteriorCells || settings.forceEnableAllInteriorCells) {
		ImGui::InputFloat(T(TKEY("fallback_z_bottom"), "Fallback Z Bottom"), &settings.fallbackZBottom, 10.f, 100.f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("used_when_current_worldspace_is_not_in_whitelist"), "Used when the current worldspace is not in the whitelist or its data is unavailable, including forced interiors."));
	}

	if (!SceneWidgetInterceptor::IsArmed()) {
		ImGui::SeparatorText(T(TKEY("worldspace_whitelist"), "Worldspace Whitelist"));
		static std::string newWorldspaceEditorID;
		static float newWorldspaceZBottom = -14500.f;

		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
		ImGui::InputTextWithHint(T(TKEY("editor_id"), "Editor ID"), "Tamriel", &newWorldspaceEditorID);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
		ImGui::InputFloat(T(TKEY("z_bottom"), "Z Bottom"), &newWorldspaceZBottom, 10.f, 100.f, "%.1f");
		Util::HoverTip(T(TKEY("z_bottom_tooltip"), "Height of the worldspace's ground level in game units. Atmosphere and cloud altitudes are measured from it."));

		const auto addOrUpdateWorldspace = [&](std::string editorID, float zBottom) {
			editorID = TrimEditorID(std::move(editorID));
			if (!editorID.empty())
				settings.worldspaceWhitelist[editorID].zBottom = zBottom;
		};

		if (ImGui::Button(T(TKEY("add_update"), "Add / Update"))) {
			addOrUpdateWorldspace(newWorldspaceEditorID, newWorldspaceZBottom);
		}

		if (!currentWorldspaceName.empty()) {
			ImGui::SameLine();
			const auto currentIt = settings.worldspaceWhitelist.find(currentWorldspaceName);
			const bool currentWhitelisted = currentIt != settings.worldspaceWhitelist.end();
			if (ImGui::Button(currentWhitelisted ? T(TKEY("remove_current_worldspace"), "Remove Current Worldspace") : T(TKEY("add_current_worldspace"), "Add Current Worldspace"))) {
				if (currentWhitelisted) {
					settings.worldspaceWhitelist.erase(currentIt);
				} else {
					addOrUpdateWorldspace(currentWorldspaceName, newWorldspaceZBottom);
				}
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", currentWorldspaceName.c_str());
		}

		if (ImGui::BeginTable("WorldspaceWhitelist", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp, { -1, 0 })) {
			ImGui::TableSetupColumn(T(TKEY("editor_id"), "Editor ID"));
			ImGui::TableSetupColumn(T(TKEY("z_bottom"), "Z Bottom"), ImGuiTableColumnFlags_WidthFixed, 160.f);
			ImGui::TableSetupColumn(T(TKEY("action"), "Action"), ImGuiTableColumnFlags_WidthFixed, 90.f);
			ImGui::TableHeadersRow();

			std::string removeEditorID;
			for (auto& [editorID, info] : settings.worldspaceWhitelist) {
				ImGui::PushID(editorID.c_str());
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted(editorID.c_str());

				ImGui::TableSetColumnIndex(1);
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::InputFloat("##ZBottom", &info.zBottom, 10.f, 100.f, "%.1f");

				ImGui::TableSetColumnIndex(2);
				if (ImGui::Button(T(TKEY("remove"), "Remove"), { -1, 0 }))
					removeEditorID = editorID;

				ImGui::PopID();
			}

			if (!removeEditorID.empty())
				settings.worldspaceWhitelist.erase(removeEditorID);

			ImGui::EndTable();
		}
	}

	ImGui::SeparatorText(T(TKEY("post_processing"), "Post Processing"));
	{
		ImGui::SliderFloat(T(TKEY("vanilla_mix"), "Vanilla Mix"), &settings.vanillaMix, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("blend_in_vanilla_sky_color"), "Blend in vanilla sky color."));
	}
}

void PhysicalSky::SettingsCelestials()
{
	InfoBox(T(TKEY("the_sun_and_moons_and_their_lights"), "The sun and moons, and their lights."));

	ImGui::Checkbox(T(TKEY("override_directional_light"), "Override Directional Light"), &settings.overrideDirLight);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("overrides_the_color_of_directional_light_linear_tonemapper"), "Overrides the color of directional light. A 1.0 transmittance mix is recommended."));
	ImGui::SliderFloat(T(TKEY("transmittance_mix"), "Transmittance Mix"), &settings.trMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("apply_additional_atmospheric_tranmisttance_on_the_directional_light"),
							  "Applies additional atmospheric transmittance to the directional light.\n"
							  "Gives natural yellowing at sunset with white sunlight."));

	ImGui::SeparatorText(T(TKEY("sky_statics"), "Sky Statics"));
	{
		ImGui::Checkbox(T(TKEY("light_sky_statics"), "Light Sky Statics"), &settings.lightSkyStatics);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("treat_sky_statics_as_albedo_and_tint_them"), "Treat sky statics as albedo and tint them with directional lighting."));

		ImGui::BeginDisabled(!settings.lightSkyStatics);
		ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.skyStaticsBrightness, 0.f, 4.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("multiplies_directional_lighting_applied_to_sky_statics"), "Multiplies directional lighting applied to sky statics."));
		ImGui::EndDisabled();
	}

	ImGui::SeparatorText(T(TKEY("sun"), "Sun"));
	{
		ImGui::PushID("Sun");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.sunlightColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.sunlightColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("sun_light_color_hint"), "Linear RGB illuminance before atmospheric extinction. The lux control scales all channels together, preserving the color."));
		DrawIlluminanceControl(T(TKEY("sun_illuminance"), "Solar Illuminance"), settings.sunlightColor, kSunIlluminanceSpeed);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("sun_illuminance_hint"), "Illuminance on a surface perpendicular to the sun, before atmospheric extinction: 10 lux supplies 10 linear lighting units. Calibrated for Linear Lighting + PBR with Override Directional Light enabled. Directional Light Multiplier, horizon fading and shadows apply afterward."));
		ImGui::Checkbox(T(TKEY("procedural_sun"), "Procedural Sun"), &settings.proceduralSun);
		Util::HoverTip(T(TKEY("procedural_sun_tooltip"), "Draws the sun as a limb-darkened disc sized by Sun Disk Angular Radius instead of the vanilla sun texture."));
		ImGui::SliderAngle(T(TKEY("sun_disk_angular_radius"), "Sun Disk Angular Radius"), &settings.sunDiskRad, 0.f, 10.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("real_world_sun_disk_angular_radius_is_about"), "The real sun's angular radius is about 0.27 degrees."));
		ImGui::PopID();
	}

	const auto drawMoonIlluminance = [](float3& color) {
		DrawIlluminanceControl(T(TKEY("moon_illuminance"), "Lunar Illuminance"), color, kMoonIlluminanceSpeed);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("moon_illuminance_hint"), "Full-moon illuminance on a surface perpendicular to the moon, before atmospheric extinction. Other phases scale it by how much of the moon texture is lit, and the visible disc is drawn to match. The light never drops below Sky Sync's New Moon Intensity. Scales all channels together, preserving the color."));
	};

	const auto moonDiskRadiusTip = [] {
		Util::HoverTip(T(TKEY("moon_disk_angular_radius_tooltip"), "Apparent angular radius of the moon. Scales the drawn moon and the size of the light source used for its lighting."));
	};

	const auto drawDiscMatchLight = [](bool& matchLight) {
		ImGui::Checkbox(T(TKEY("moon_disc_match_light"), "Disc Matches Light Color"), &matchLight);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("moon_disc_match_light_hint"), "Tint the visible moon with its Light Color. Off uses the weather's moon glare color instead. Brightness follows Lunar Illuminance either way."));
	};

	ImGui::SeparatorText(T(TKEY("masser"), "Masser"));
	{
		ImGui::PushID("Masser");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.masserColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.masserColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("light_color_hint"), "Light color before it passes through the atmosphere (extraterrestrial radiance)."));
		drawMoonIlluminance(settings.masserColor);
		ImGui::SliderAngle(T(TKEY("disk_angular_radius"), "Disk Angular Radius"), &settings.masserDiskRad, 0.05f, 30.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		moonDiskRadiusTip();
		drawDiscMatchLight(settings.masserDiscMatchLight);
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("secunda"), "Secunda"));
	{
		ImGui::PushID("Secunda");
		if (Util::ColorEdit3(T(TKEY("light_color"), "Light Color"), &settings.secundaColor.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR))
			ClampLightColor(settings.secundaColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("light_color_hint"), "Light color before it passes through the atmosphere (extraterrestrial radiance)."));
		drawMoonIlluminance(settings.secundaColor);
		ImGui::SliderAngle(T(TKEY("disk_angular_radius"), "Disk Angular Radius"), &settings.secundaDiskRad, 0.05f, 30.f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		moonDiskRadiusTip();
		drawDiscMatchLight(settings.secundaDiscMatchLight);
		ImGui::PopID();
	}
}

void PhysicalSky::SettingsAtmosphere()
{
	InfoBox(T(TKEY("the_composition_and_physical_properties_of_the_atmosphere"), "The composition and physical properties of the atmosphere."));

	ImGui::TextWrapped("%s", T("feature.view_atmosphere.quality_location", "Grid quality and temporal sampling are configured in Atmosphere and Fog."));

	ImGui::SliderFloat(T(TKEY("ap_luminance_mix"), "AP Luminance Mix"), &settings.apLumMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("add_light_scattered_by_air_aerial_perspective_to"), "Add light scattered by air (Aerial Perspective) to the scene."));
	ImGui::SliderFloat(T(TKEY("ap_transmittance_mix"), "AP Transmittance Mix"), &settings.apTrMix, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("remove_light_absorbed_by_air_aerial_perspective_from"), "Remove light absorbed by air (Aerial Perspective) from the scene."));

	if (globals::features::viewAtmosphere.settings.enabled)
		ImGui::TextWrapped("%s", T(TKEY("froxel_mix_hint"), "In the shared volume, AP mixes scale air scattering and extinction, including the foreground atmosphere of the sky. Fog density is independent."));

	ImGui::BeginDisabled(globals::features::viewAtmosphere.IsReady());
	ImGui::Checkbox(T(TKEY("half_resolution_cloud_shadow"), "Half Resolution Cloud Shadow"), &settings.halfResApShadow);
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("froxel_shadow_hint"), "The shared atmosphere volume computes shadows per froxel. This option only affects the fallback AP shadow pass."));

	ImGui::SliderFloat2(T(TKEY("cloud_shadow_remap"), "Cloud Shadow Remap"), &settings.cloudShadowRemapRange.x, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("cloud_shadow_remap_tooltip"), "Maps cloud transmittance to the shadow cast into the air. Below the first value the air is fully shadowed; above the second it is fully lit. A narrower range gives sharper light shafts."));

	ImGui::SeparatorText(T(TKEY("air_molecules_rayleigh"), "Air Molecules (Rayleigh)"));
	{
		ImGui::PushID("Rayleigh");
		ImGui::TextWrapped("%s", T(TKEY("particles_much_smaller_than_the_wavelength_of_light"),
									 "Particles much smaller than the wavelength of light, which scatter almost equally forward and backward. "
									 "On Earth, they make the sky blue and, at sunset, red. Usually needs no change."));

		Util::ColorEdit3(T(TKEY("scatter_srgb"), "Scatter (sRGB)"), &settings.rayleighScatter.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		Util::HoverTip(T(TKEY("rayleigh_scatter_tooltip"), "Sea-level scattering per channel, per megametre. Used with an sRGB working gamut; the AP1 values below are used with a wide gamut. Stronger blue scattering deepens the sky's blue and reddens sunsets."));
		Util::ColorEdit3(T(TKEY("scatter_ap1"), "Scatter (AP1)"), &settings.rayleighScatterAP1.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("band_averaged_coefficients_for_acescg_ap1_primaries_computed"), "Band-averaged coefficients for ACEScg (AP1) primaries, computed via CIE 1931 spectral integration."));
		ImGui::SliderFloat(T(TKEY("falloff"), "Falloff"), &settings.rayleighFalloff, 0.f, 2.f, "%.2f km^-1");
		Util::HoverTip(T(TKEY("rayleigh_falloff_tooltip"), "How quickly air thins with altitude: density falls by a factor of e every 1/falloff km. Earth is about 0.115 (an 8.7 km scale height)."));
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("aerosol_mie"), "Aerosol (Mie)"));
	{
		ImGui::PushID("Mie");
		ImGui::TextWrapped("%s", T(TKEY("aerosol_model_desc"), "Suspended particles scatter and absorb light. Choose an aerosol type to control particle loading and relative humidity, or Custom to edit optical coefficients."));
		const char* types[] = {
			T(TKEY("aerosol_custom"), "Custom"),
			T(TKEY("aerosol_continental"), "Continental"),
			T(TKEY("aerosol_maritime"), "Marine"),
			T(TKEY("aerosol_urban"), "Urban pollution"),
			T(TKEY("aerosol_desert"), "Desert dust")
		};
		// The proxy stays a plain cast of the stored enum: the scene settings catalog
		// resolves a combo's backing setting through exactly this shape, and a ternary
		// here would leave the setting out of the catalog.
		int type = static_cast<int>(settings.aerosolType);

		// A scene page authors the coefficients the shader reads, because that is the only part of
		// the aerosol look a transition can interpolate; the main menu authors the mixture those
		// coefficients come from. Both end up at the same three addresses, so the widgets below are
		// drawn once and the mixture never has to be an interpolated value.
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		const bool sceneScoped = scene && !scene->baseline;
		if (sceneScoped) {
			// Seed once per context: a scene page opens on the look the author already sees.
			if (!sceneAerosolPicker.seeded || sceneAerosolPicker.context != scene->contextId) {
				sceneAerosolPicker.type = settings.aerosolType < Aerosol::Type::Count ?
				                              settings.aerosolType :
				                              Aerosol::Type::Custom;
				sceneAerosolPicker.loading = settings.aerosolLoading;
				sceneAerosolPicker.humidity = settings.aerosolHumidity;
				sceneAerosolPicker.context = scene->contextId;
				sceneAerosolPicker.seeded = true;
			}
			DrawSceneAerosolPicker(scene->contextId, types, IM_ARRAYSIZE(types));
		} else {
			if (type < 0 || type >= static_cast<int>(Aerosol::Type::Count))
				type = 0;
			if (ImGui::Combo(T(TKEY("aerosol_type"), "Aerosol Type"), &type, types, IM_ARRAYSIZE(types))) {
				// Selecting a mixture re-derives the coefficients; switching back to Custom keeps
				// them, because a physical mixture had already written them, so the look is
				// continuous either way.
				settings.aerosolType = static_cast<Aerosol::Type>(type);
				settings.ApplyAerosolOptics();
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("aerosol_type_desc"), "OPAC mixtures: continental clean, maritime clean, urban, and desert. Marine particles respond strongly to humidity; urban pollution includes absorbing soot. Dust also contains a water-soluble fraction."));

			if (type != 0) {
				if (ImGui::SliderFloat(T(TKEY("aerosol_loading"), "Particle Loading"), &settings.aerosolLoading, 0.f, 10.f, "%.2f x", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp))
					settings.ApplyAerosolOptics();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("aerosol_loading_desc"), "Multiplies the selected type's reference dry particle number densities. 1x uses the OPAC reference mixture; 0 removes aerosols. Humidity changes particle size, not this loading. This is not AQI or PM2.5."));
				if (ImGui::SliderFloat(T(TKEY("aerosol_humidity"), "Relative Humidity"), &settings.aerosolHumidity, 0.f, 99.f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp))
					settings.ApplyAerosolOptics();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("aerosol_humidity_desc"), "Effective relative humidity throughout the aerosol layer. Uses OPAC hygroscopic growth data from 0 to 99% RH. Higher humidity usually increases scattering; absorption and forward scattering follow the selected mixture. Does not simulate condensation or fog droplets."));
			}
		}
		// A scene page shows the coefficients whatever mixture they came from: they are what that
		// page stores, and the picker above is only a shortcut for writing them.
		if (sceneScoped || type == 0) {
			ImGui::SliderFloat(T(TKEY("anisotropy"), "Anisotropy"), &settings.aerosolPhaseG, -0.999f, 0.999f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			Util::HoverTip(T(TKEY("aerosol_anisotropy_tooltip"), "Henyey-Greenstein asymmetry of aerosol scattering. Values near 1 gather light into a bright glow around the sun; 0 scatters equally in all directions."));
			Util::ColorEdit3(T(TKEY("scatter"), "Scatter"), &settings.aerosolScatter.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
			Util::HoverTip(T(TKEY("aerosol_scatter_tooltip"), "Ground-level aerosol scattering per channel, per megametre. Higher values give a hazier, whiter horizon and shorter visibility."));
			Util::ColorEdit3(T(TKEY("absorption"), "Absorption"), &settings.aerosolAbsorption.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
			Util::HoverTip(T(TKEY("aerosol_absorption_tooltip"), "Ground-level aerosol absorption per channel, per megametre. Absorbed light is lost rather than scattered, so higher values darken and dirty the haze, as with smoke or soot."));
		}
		if (ImGui::TreeNode(T(TKEY("aerosol_vertical_distribution"), "Vertical Distribution"))) {
			ImGui::SliderFloat(T(TKEY("falloff"), "Falloff"), &settings.aerosolFalloff, 0.f, 2.f, "%.2f km^-1");
			Util::HoverTip(T(TKEY("aerosol_falloff_tooltip"), "How quickly aerosols thin with altitude: density falls by a factor of e every 1/falloff km. Higher values keep the haze closer to the ground."));
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("ozone"), "Ozone"));
	{
		ImGui::PushID("Ozone");
		ImGui::TextWrapped("%s", T(TKEY("the_ozone_layer_high_up_in_the_sky"),
									 "The ozone layer high in the atmosphere. It mainly absorbs certain wavelengths of light, "
									 "which keeps the zenith sky blue, especially at sunrise and sunset."));

		Util::ColorEdit3(T(TKEY("absorption_srgb"), "Absorption (sRGB)"), &settings.ozoneAbsorption.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		Util::HoverTip(T(TKEY("ozone_absorption_tooltip"), "Peak ozone absorption per channel, per megametre. Used with an sRGB working gamut; the AP1 values below are used with a wide gamut. Absorbing red and green keeps twilight skies blue."));
		Util::ColorEdit3(T(TKEY("absorption_ap1"), "Absorption (AP1)"), &settings.ozoneAbsorptionAP1.x, ImGuiColorEditFlags_DisplayHSV | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("band_averaged_coefficients_for_acescg_ap1_primaries_computed_2"), "Band-averaged coefficients for ACEScg (AP1) primaries, computed via CIE 1931 spectral integration."));
		ImGui::DragFloat(T(TKEY("mean_altitude"), "Mean Altitude"), &settings.ozoneAltitude, .1f, 0.f, 100.f, "%.3f km");
		Util::HoverTip(T(TKEY("ozone_altitude_tooltip"), "Altitude where the ozone layer is densest."));
		ImGui::DragFloat(T(TKEY("layer_thickness"), "Layer Thickness"), &settings.ozoneThickness, .1f, 0.f, 50.f, "%.3f km");
		Util::HoverTip(T(TKEY("ozone_thickness_tooltip"), "Total height of the ozone layer around its mean altitude. Density tapers linearly from the peak to zero at both edges."));
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("planetary_parameters"), "Planetary Parameters"));
	{
		const auto planetRadiusTip = [] {
			Util::HoverTip(T(TKEY("planet_radius_is_the_distance_from_the_planet"),
				"Planet radius is the distance from the planet center to sea level.\n"
				"Atmosphere radius is the distance from the planet center to the top of atmosphere.\n"
				"On Earth, they are about 6360 km and 6420 km respectively."));
		};
		ImGui::InputFloat(T(TKEY("planet_radius"), "Planet Radius"), &settings.planetRadius, 1.f, 100000.f, "%.1f km");
		planetRadiusTip();
		ImGui::InputFloat(T(TKEY("atmosphere_radius"), "Atmosphere Radius"), &settings.atmosphereRadius, 1.f, 100000.f, "%.1f km");
		planetRadiusTip();
	}
}

void PhysicalSky::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	InfoBox(T(TKEY("beep_boop"), "Beep Boop."));
	ImGui::Checkbox(T(TKEY("skip_cloud_shape_noise"), "Skip Cloud Shape and Detail Noise"), &settings.cloudNoise.skipShapeNoise);

	if (ImGui::Button(T(TKEY("recompile_shaders"), "Recompile Shaders")))
		ClearShaderCache();

	ImGui::SeparatorText(T(TKEY("values"), "Values"));
	{
		ImGui::InputFloat3(T(TKEY("sun_direction"), "Sun Direction"), &cbData.sunDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		ImGui::InputFloat3(T(TKEY("masser_direction"), "Masser Direction"), &cbData.masserDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		ImGui::InputFloat3(T(TKEY("secunda_direction"), "Secunda Direction"), &cbData.secundaDir.x, "%.3f", ImGuiInputTextFlags_ReadOnly);
		const std::array moonNames{ T(TKEY("masser"), "Masser"), T(TKEY("secunda"), "Secunda") };
		for (size_t moon = 0; moon < moonPhotometry.size(); ++moon)
			ImGui::Text(T(TKEY("moon_photometry"), "%s: phase %.3f, full-moon texture luminance %.4f"), moonNames[moon], moonPhotometry[moon].phase, GetWorkingLuminance(moonPhotometry[moon].fullMean));
	}

	ImGui::SeparatorText(T(TKEY("textures"), "Textures"));
	{
		static float debugScale = 0.2f;
		ImGui::SliderFloat(T(TKEY("view_scale"), "View Scale"), &debugScale, 0.1f, 1.f);

		static const char* cubeFaces[] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };
		if (ImGui::SliderInt(T(TKEY("cubemap_face"), "Cubemap Face"), &debugCubeFace, 0, 5, cubeFaces[debugCubeFace]))
			debugCubeFaceSrvs.clear();

		if (ImGui::TreeNode(T(TKEY("sky"), "Sky"))) {
			BUFFER_VIEWER_NODE(texTrLut, debugScale);
			BUFFER_VIEWER_NODE(texMsLut, debugScale);
			BUFFER_VIEWER_NODE(texSvLut, debugScale);
			BUFFER_VIEWER_NODE(texSkyTail, debugScale);
			BUFFER_VIEWER_NODE(texApShadow, debugScale);
			DrawDebugVolume(texApLut ? texApLut->srv.get() : nullptr, "texApLut", debugApSlice, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_shape"), "Cloud Shape"))) {
			ndfManager.DrawPreview();
			localNdfManager.DrawDebug(ndfTexManager, debugScale);
			const auto ndf = ndfManager.GetNdf(settings.cloudMap, ndfTexManager);
			DrawDebugCloudTexture(ndf.height, "ndfHeight", T(TKEY("debug_ndf_height"), "NDF height / shaping start"), debugScale);
			DrawDebugCloudTexture(ndf.modeling, "ndfModeling", T(TKEY("debug_ndf_modeling"), "NDF coverage / types"), debugScale);
			if (ImGui::TreeNode(T(TKEY("debug_weather_noise"), "Shared weather noise inputs"))) {
				const char* labels[] = {
					T(TKEY("debug_weather_noise_0"), "Noise input 0"),
					T(TKEY("debug_weather_noise_1"), "Noise input 1"),
					T(TKEY("debug_weather_noise_2"), "Noise input 2"),
					T(TKEY("debug_weather_noise_3"), "Noise input 3")
				};
				for (uint32_t i = 0; i < 4; ++i) {
					const auto id = std::format("weatherNoise{}", i);
					DrawDebugCloudTexture(ndfManager.GetNoiseInputs()[i], id.c_str(), labels[i], debugScale, true);
				}
				ImGui::TreePop();
			}
			DrawDebugCloudTexture(baseShapeNoiseSrv.get(), "activeShape", T(TKEY("debug_active_shape"), "Active cloud shape noise"), debugScale);
			DrawDebugCloudTexture(cloudProfileLutSrv.get(), "activeProfile", T(TKEY("debug_active_profile"), "Active vertical profile LUT"), debugScale);
			DrawDebugCloudTexture(cloudAdjustmentLutSrv.get(), "activeAdjustment", T(TKEY("debug_active_adjustment"), "Active top expansion / warp LUT"), debugScale);
			const auto cirrus = cirrusMapManager.GetTextures();
			DrawDebugCloudTexture(midCloudMapManager.Weather(), "middleWeather", T(TKEY("debug_middle_weather"), "Middle cloud density / weighted bottom / weighted top"), debugScale);
			DrawDebugCloudTexture(cirrus.weather, "cirrusWeather", T(TKEY("debug_cirrus_weather"), "Active cirrus coverage / type"), debugScale);
			DrawDebugCloudTexture(cirrus.patterns, "cirrusPatterns", T(TKEY("debug_cirrus_patterns"), "Active cirrus patterns"), debugScale);
			for (const auto& endpoint : settings.cloudLayer.cirrus.weather.states) {
				try {
					const auto state = endpoint.at("value").get<CirrusWeatherState>();
					if (!state.localMap.empty()) {
						const auto id = std::format("cirrusLocal{}", state.localMap);
						DrawDebugCloudTexture(ndfTexManager.Query(state.localMap), id.c_str(), T(TKEY("debug_cirrus_local"), "Cirrus local coverage / type / mask"), debugScale);
					}
				} catch (const nlohmann::json::exception&) {
				}
			}
			if (ImGui::TreeNode(T(TKEY("debug_noise_sources"), "Generated and source textures"))) {
				DrawDebugCloudTexture(cloudNoiseGenerator.Shape(), "generatedShape", T(TKEY("debug_generated_shape"), "Generated cloud shape noise"), debugScale);
				DrawDebugCloudTexture(cloudNoiseGenerator.Adjustment(), "generatedAdjustment", T(TKEY("debug_generated_adjustment"), "Generated top expansion / warp LUT"), debugScale);
				DrawDebugCloudTexture(importedShapeNoiseSrv.get(), "importedShape", T(TKEY("debug_imported_shape"), "Cloud shape DDS input"), debugScale);
				DrawDebugCloudTexture(importedAdjustmentLutSrv.get(), "sourceAdjustment", T(TKEY("debug_source_adjustment"), "Adjustment DDS input"), debugScale);
				ImGui::TreePop();
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_trace"), "Cloud Trace"))) {
			BUFFER_VIEWER_NODE(texVolLowTr, debugScale);
			BUFFER_VIEWER_NODE(texVolLowLum, debugScale);
			BUFFER_VIEWER_NODE(texVolLowAux, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_reproject"), "Cloud Reproject"))) {
			BUFFER_VIEWER_NODE(texVolTr, debugScale);
			BUFFER_VIEWER_NODE(texVolLum, debugScale);
			BUFFER_VIEWER_NODE(texVolAux, debugScale);
			BUFFER_VIEWER_NODE(texVolFilteredTr, debugScale);
			BUFFER_VIEWER_NODE(texVolFilteredLum, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_history"), "Cloud History"))) {
			BUFFER_VIEWER_NODE(texVolHistoryTr, debugScale);
			BUFFER_VIEWER_NODE(texVolHistoryLum, debugScale);
			BUFFER_VIEWER_NODE(texVolHistoryAux, debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_cubemap"), "Cloud Cubemap"))) {
			DrawDebugCube(texVolCubeTraceTr.get(), "texVolCubeTraceTr", debugScale);
			DrawDebugCube(texVolCubeTraceLum.get(), "texVolCubeTraceLum", debugScale);
			DrawDebugCube(texVolCubeTraceAux.get(), "texVolCubeTraceAux", debugScale);
			DrawDebugCube(texVolCubeTr.get(), "texVolCubeTr", debugScale);
			DrawDebugCube(texVolCubeLum.get(), "texVolCubeLum", debugScale);
			DrawDebugCube(texVolCubeAux.get(), "texVolCubeAux", debugScale);
			DrawDebugCube(texVolCubeHistoryTr.get(), "texVolCubeHistoryTr", debugScale);
			DrawDebugCube(texVolCubeHistoryLum.get(), "texVolCubeHistoryLum", debugScale);
			DrawDebugCube(texVolCubeHistoryAux.get(), "texVolCubeHistoryAux", debugScale);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("cloud_lighting"), "Cloud Lighting"))) {
			BUFFER_VIEWER_NODE(texVolCloudAmbientSH, 4.f);
			BUFFER_VIEWER_NODE(texCloudAmbientLighting, 1.f);
			DrawDebugCloudTexture(texShadowVolume ? texShadowVolume->srv.get() : nullptr, "cloud_shadow_transport", T(TKEY("cloud_shadow_transport"), "Cloud Shadow Transport"), debugScale);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", T(TKEY("cloud_shadow_transport_desc"), "Red stores sunlight transmittance; green stores optical depth for multiple scattering. Select a channel and display range to inspect thick cloud paths."));
			DrawDebugCloudTexture(texShadowVolumeRaw ? texShadowVolumeRaw->srv.get() : nullptr, "cloud_shadow_integration", T(TKEY("cloud_shadow_integration"), "Cloud Shadow Integration"), debugScale);
			ImGui::TreePop();
		}
	}
}

#undef I18N_KEY_PREFIX
