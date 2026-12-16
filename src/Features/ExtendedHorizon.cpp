#include "ExtendedHorizon.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"

#define I18N_KEY_PREFIX "feature.extended_horizon."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedHorizon::UserSettings,
	Enabled,
	AllowedWorldspaces,
	OverrideWaterHeight,
	WaterHeight,
	WaterSkirtRadius,
	WaterSkirtRimQuality)

namespace
{
	constexpr int kMinSkirtRadius = 524288;  // Four LOD32 blocks
	constexpr int kMaxSkirtRadius = 5000000;
	constexpr int kMaxRimQuality = 6;
}

bool ExtendedHorizon::IsWorldspaceAllowed(const RE::TESWorldSpace* world)
{
	if (!world)
		return false;

	// Match the actual world, not its LOD parent: walled cities can inherit Tamriel's water.
	if (world != lastWorldspace || worldspaceListChanged.load()) {
		const std::scoped_lock lock(worldspaceListMutex);
		worldspaceListChanged = false;
		lastWorldspace = world;
		worldspaceAllowed = Util::IsWorldspaceListed(userSettings.AllowedWorldspaces, world);
	}
	return worldspaceAllowed;
}

float ExtendedHorizon::GetLODWaterHeight(const RE::TESWorldSpace* world)
{
	// Child worldspaces can inherit LOD independently of land and local water.
	while (world->parentWorld && world->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLODData))
		world = world->parentWorld;
	return world->lodWaterHeight;
}

void ExtendedHorizon::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &userSettings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("enabled_tooltip"), "Only works in worldspaces listed under Extended Horizon > Allowed Worldspaces, even when enabled by a scene."));

	// The scene editor binds each widget to a separate entry, independent of the live world.
	const bool editingScene = SceneWidgetInterceptor::IsArmed();
	const auto tes = RE::TES::GetSingleton();
	const auto world = tes && !tes->interiorCell ? tes->GetRuntimeData2().worldSpace : nullptr;
	const float automaticHeight = world ? GetLODWaterHeight(world) : 0.0f;
	const bool hasHeight = world && std::isfinite(automaticHeight) && std::abs(automaticHeight) <= kMaxHeight;
	if (ImGui::Checkbox(T(TKEY("override_water_height"), "Override Water Height"), &userSettings.OverrideWaterHeight) &&
		userSettings.OverrideWaterHeight && !editingScene && hasHeight)
		userSettings.WaterHeight = automaticHeight;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("override_water_height_tooltip"), "Use a custom height for distant water instead of the worldspace's LOD water height."));

	if (editingScene || userSettings.OverrideWaterHeight)
		ImGui::DragFloat(T(TKEY("water_height"), "Water Height"), &userSettings.WaterHeight, 1.0f, -kMaxHeight, kMaxHeight, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	else if (hasHeight)
		ImGui::Text(T(TKEY("automatic_height"), "Water Height: %.2f (automatic)"), automaticHeight);

	ImGui::SliderInt(T(TKEY("water_skirt_radius"), "Water Skirt Radius"), &userSettings.WaterSkirtRadius, kMinSkirtRadius, kMaxSkirtRadius, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("radius_tooltip"), "How far the water extends in game units. Larger radii require more tiles."));

	ImGui::SliderInt(T(TKEY("water_skirt_rim_quality"), "Water Skirt Rim Quality"), &userSettings.WaterSkirtRimQuality, 0, kMaxRimQuality, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("rim_quality_tooltip"), "Each step halves the size of tiles along the outer edge for a smoother horizon at the cost of more draw calls."));

	if (!editingScene && ImGui::TreeNodeEx(T(TKEY("allowed_worldspaces"), "Allowed Worldspaces"), ImGuiTreeNodeFlags_None)) {
		Util::TextUnformattedDisabled(T(TKEY("allowed_worldspaces_hint"), "Only listed worldspaces can show distant water. An empty list allows none."));
		if (Util::WorldspaceListEditor(userSettings.AllowedWorldspaces, worldspaceListMutex))
			worldspaceListChanged = true;
		ImGui::TreePop();
	}
}

void ExtendedHorizon::SaveSettings(json& o_json)
{
	const std::scoped_lock lock(worldspaceListMutex);
	o_json = userSettings;
}

void ExtendedHorizon::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(worldspaceListMutex);
	userSettings = o_json;
	worldspaceListChanged = true;
	userSettings.WaterSkirtRadius = std::clamp(userSettings.WaterSkirtRadius, kMinSkirtRadius, kMaxSkirtRadius);
	userSettings.WaterSkirtRimQuality = std::clamp(userSettings.WaterSkirtRimQuality, 0, kMaxRimQuality);
	if (!std::isfinite(userSettings.WaterHeight)) {
		userSettings.WaterHeight = 0.0f;
		userSettings.OverrideWaterHeight = false;
	}
	userSettings.WaterHeight = std::clamp(userSettings.WaterHeight, -kMaxHeight, kMaxHeight);
}

void ExtendedHorizon::RestoreDefaultSettings()
{
	const std::scoped_lock lock(worldspaceListMutex);
	userSettings = {};
	worldspaceListChanged = true;
}
