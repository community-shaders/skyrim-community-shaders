#include "ExtendedHorizon.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Snapshot/Publication.h"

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
	const Block* block = Snapshot::CurrentBlock<Block>();
	const bool hasHeight = block && block->hasHeight;
	const float automaticHeight = hasHeight ? block->automaticHeight : 0.0f;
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
		Util::WorldspaceListEditor(userSettings.AllowedWorldspaces);
		ImGui::TreePop();
	}
}

void ExtendedHorizon::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

void ExtendedHorizon::LoadSettings(json& o_json)
{
	userSettings = o_json;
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
	userSettings = {};
}
