#include "InteriorSun.h"
#include "I18n/I18n.h"
#include "InteriorSunOpenings.h"
#include "RE/B/BSVolumetricLightingRenderData.h"
#include "State.h"
#include "Utils/Serialize.h"
#include "Utils/VersionedRelocation.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

#include <numbers>

namespace
{
	constexpr float kWindowGlowMin = 0.0f;
	constexpr float kWindowGlowMax = 5.0f;
	constexpr float kMaxIntensity = 5.0f;
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	InteriorSun::Settings,
	ForceDoubleSidedRendering,
	InteriorShadowDistance,
	WindowGlowMultiplier,
	DetectOpenings,
	TraceOpeningRims,
	MinimumOpeningWidth,
	MaximumOpeningWidth,
	MinimumDepthDrop,
	MinimumRimCoverage,
	GlobalDirectionalIntensity,
	InteriorDirectionalIntensity,
	GlobalVolumetricIntensity,
	InteriorVolumetricIntensity)

void InteriorSun::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("force_double_sided"), "Force Double-Sided Rendering"), &settings.ForceDoubleSidedRendering);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("force_double_sided_tooltip"),
							  "Disables backface culling during sun shadowmap rendering in interiors. "
							  "Will prevent most light leaking through unmasked/unprepared interiors at a small performance cost. "));
	}
	if (ImGui::SliderFloat(T(TKEY("interior_shadow_distance"), "Interior Shadow Distance"), &settings.InteriorShadowDistance, 1000.0f, 8000.0f)) {
		ApplyInteriorShadowDistance();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_shadow_distance_tooltip"),
							  "Sets the distance shadows are rendered at in interiors. "
							  "Lower values provide higher quality shadows and improved performance but may cause distant interior spaces to light up incorrectly. "));
	}
	ImGui::SliderFloat(T(TKEY("window_glow_multiplier"), "Window Glow Multiplier"), &settings.WindowGlowMultiplier, kWindowGlowMin, kWindowGlowMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("window_glow_tooltip"), "Scales Emissive Multiple on interior shapes with External Emittance, Own Emit, and a matching window texture. A value of 1 preserves the mesh's glow."));
	ImGui::Checkbox(T(TKEY("detect_openings"), "Detect Physical Openings"), &settings.DetectOpenings);
	{
		Util::DisableGuard disabled(!settings.DetectOpenings);
		ImGui::Checkbox(T(TKEY("trace_opening_rims"), "Trace Opening Rims"), &settings.TraceOpeningRims);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("trace_opening_rims_tooltip"), "Follow irregular rock edges in the shadow map. Min Depth Drop sets the clearance required behind the rim."));
		ImGui::SliderFloat(T(TKEY("minimum_opening_width"), "Min Opening Width"), &settings.MinimumOpeningWidth, InteriorSunOpenings::kSmallestOpeningWidth, InteriorSunOpenings::kLargestOpeningWidth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("maximum_opening_width"), "Max Opening Width"), &settings.MaximumOpeningWidth, 0.0f, InteriorSunOpenings::kLargestOpeningWidth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("maximum_opening_width_tooltip"), "Set a width in game units to admit gaps between opposing edges, such as roof boards. Zero uses the entire enclosed opening."));
		ImGui::SliderFloat(T(TKEY("minimum_depth_drop"), "Min Depth Drop"), &settings.MinimumDepthDrop, 8.0f, 512.0f, "%.0f");
		ImGui::SliderInt(T(TKEY("minimum_rim_coverage"), "Min Rim Coverage"), &settings.MinimumRimCoverage, 1, 100, "%d%%");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("minimum_rim_coverage_tooltip"), "Complete an enclosed opening when this percentage of its rim meets Min Depth Drop. Lower values admit more of a shallow, angled rim."));
	}

	ImGui::SeparatorText(T(TKEY("light_intensity"), "Light Intensity"));
	ImGui::SliderFloat(T(TKEY("global_directional_intensity"), "Global Directional Light"), &settings.GlobalDirectionalIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("interior_directional_intensity"), "Directional Light"), &settings.InteriorDirectionalIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("interior_directional_intensity_tooltip"), "Multiplies Global Directional Light. Set this in a scene preset to tune sunlight on surfaces in one interior."));
	ImGui::SliderFloat(T(TKEY("global_volumetric_intensity"), "Global Volumetric Light"), &settings.GlobalVolumetricIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("interior_volumetric_intensity"), "Volumetric Light"), &settings.InteriorVolumetricIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("interior_volumetric_intensity_tooltip"), "Multiplies Global Volumetric Light. Set this in a scene preset to tune the brightness of sunbeams in one interior."));
}

void InteriorSun::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MinimumOpeningWidth = Util::ClampFinite(settings.MinimumOpeningWidth, Settings{}.MinimumOpeningWidth, InteriorSunOpenings::kSmallestOpeningWidth, InteriorSunOpenings::kLargestOpeningWidth);
	settings.MaximumOpeningWidth = Util::ClampFinite(settings.MaximumOpeningWidth, Settings{}.MaximumOpeningWidth, 0.0f, InteriorSunOpenings::kLargestOpeningWidth);
	settings.MinimumDepthDrop = Util::ClampFinite(settings.MinimumDepthDrop, Settings{}.MinimumDepthDrop, 8.0f, 512.0f);
	settings.MinimumRimCoverage = std::clamp(settings.MinimumRimCoverage, 1, 100);
	settings.WindowGlowMultiplier = Util::ClampFinite(settings.WindowGlowMultiplier, Settings{}.WindowGlowMultiplier, kWindowGlowMin, kWindowGlowMax);
	for (auto* intensity : { &settings.GlobalDirectionalIntensity, &settings.InteriorDirectionalIntensity, &settings.GlobalVolumetricIntensity, &settings.InteriorVolumetricIntensity })
		*intensity = Util::ClampFinite(*intensity, 1.0f, 0.0f, kMaxIntensity);
	if (gInteriorShadowDistance)
		*gInteriorShadowDistance = settings.InteriorShadowDistance;
}

void InteriorSun::SaveSettings(json& o_json)
{
	o_json = settings;
}

void InteriorSun::OnSkyUpdateColors()
{
	const float intensity = GetVolumetricIntensity();
	if (intensity == 1.0f)
		return;
	// Sky::UpdateColors rewrites the game's volumetric lighting each frame, so scaling it here does not accumulate
	static auto* volumetricLighting = reinterpret_cast<RE::BSVolumetricLightingRenderData*>(
		REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));
	volumetricLighting->intensity *= intensity;
}

void InteriorSun::RestoreDefaultSettings()
{
	settings = {};
	if (gInteriorShadowDistance)
		*gInteriorShadowDistance = settings.InteriorShadowDistance;
}

void InteriorSun::PostPostLoad()
{
	InstallWindowGlowHooks();
	stl::write_vfunc<0x25, StartShadowCamera>(RE::VTABLE_BSShaderAccumulator[0]);
	stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));

	// Hooks and patch to enable directional lighting for interiors
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x399, 0x37D));
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x3AE, 0x392));
	REL::safe_fill(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x397, 0x37B), REL::NOP, 2);

	// Hook for overriding the rooms and portals passed to the directional light culling step to fix light leaking through unrendered geometry
	stl::detour_thunk<DirShadowLightCulling>(REL::RelocationID(101498, 108492));

	// Hooks and patches in AIProcess::CalculateLightValue to force interior cells with directional lights to perform raycast checks
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1E7, 0x1F1), REL::NOP, REL::Module::IsAE() ? 2 : 6);
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1ED, 0x1F3));
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x2CA, 0x22B), REL::NOP, REL::Module::IsAE() ? 6 : 2);

	gShadowDistance = reinterpret_cast<float*>(REL::RelocationID(528314, 415263).address());
	gInteriorShadowDistance = reinterpret_cast<float*>(REL::RelocationID(513755, 391724).address());
	*gInteriorShadowDistance = settings.InteriorShadowDistance;

	// Patches BSShadowDirectionalLight::SetFrameCamera to read the correct shadow distance value in interior cells
	const std::uintptr_t address = REL::RelocationID(101499, 108496).address() + Util::VersionedRelocation::Select(0xD62, 0xE6C, 0xE9C);
	const std::int32_t displacement = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(gShadowDistance) - (address + 8));
	REL::safe_write(address + 4, &displacement, sizeof(displacement));

	rasterStateCullMode = &globals::game::shadowState->GetRuntimeData().rasterStateCullMode;

	logger::info("[Interior Sun] Installed hooks");
}

void InteriorSun::EarlyPrepass()
{
	isInteriorWithSun = IsInteriorWithSun(RE::TES::GetSingleton()->interiorCell);
	if (!isInteriorWithSun && !arraysCleared) {
		ClearArrays();
		currentCell = nullptr;
		currentPortalGraph = nullptr;
	}
}

bool InteriorSun::IsInteriorWithSun(const RE::TESObjectCELL* cell)
{
	return cell && cell->cellFlags.all(RE::TESObjectCELL::Flag::kIsInteriorCell, RE::TESObjectCELL::Flag::kShowSky, RE::TESObjectCELL::Flag::kUseSkyLighting, static_cast<RE::TESObjectCELL::Flag>(CellFlagExt::kSunlightShadows));
}

RE::TESWorldSpace* InteriorSun::GetWorldSpace::thunk(RE::TES* tes)
{
	if (const auto cell = tes->interiorCell)
		return IsInteriorWithSun(cell) ? enableInteriorSun : disableInteriorSun;
	return func(tes);
}

RE::TESWorldSpace* InteriorSun::enableInteriorSun = [] {
	alignas(RE::TESWorldSpace) static char buffer[sizeof(RE::TESWorldSpace)]{};
	return reinterpret_cast<RE::TESWorldSpace*>(buffer);
}();

RE::TESWorldSpace* InteriorSun::disableInteriorSun = [] {
	alignas(RE::TESWorldSpace) static char buffer[sizeof(RE::TESWorldSpace)] = {};
	const auto noShadows = reinterpret_cast<RE::TESWorldSpace*>(buffer);
	noShadows->flags.set(RE::TESWorldSpace::Flag::kNoSky, RE::TESWorldSpace::Flag::kFixedDimensions);
	return noShadows;
}();

void InteriorSun::DirShadowLightCulling::thunk(RE::BSShadowDirectionalLight* dirLight, RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>& jobArrays, RE::BSTArray<RE::NiPointer<RE::NiAVObject>>& nodes)
{
	auto& singleton = globals::features::interiorSun;
	const auto cell = RE::TES::GetSingleton()->interiorCell;
	auto* passedJobArrays = &jobArrays;

	if (cell && singleton.isInteriorWithSun) {
		if (singleton.settings.DetectOpenings)
			singleton.ExtendOpeningDepth(cell, *dirLight);
		const auto* loadedData = cell->GetRuntimeData().loadedData;
		const auto portalGraph = loadedData ? loadedData->portalGraph : nullptr;
		if (portalGraph) {
			singleton.PopulateReplacementJobArrays(cell, portalGraph, dirLight, jobArrays);
			passedJobArrays = &singleton.replacementJobArrays;
		} else {
			singleton.currentCell = nullptr;
			singleton.currentPortalGraph = nullptr;
		}
	} else {
		if (!singleton.arraysCleared)
			singleton.ClearArrays();
		singleton.currentCell = nullptr;
		singleton.currentPortalGraph = nullptr;
	}

	func(dirLight, *passedJobArrays, nodes);
}

void InteriorSun::BSBatchRenderer_RenderPassImmediately::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	globals::features::interiorSun.UpdateRasterStateCullMode(a_pass, a_technique);
	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

RE::BSEventNotifyControl InteriorSun::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event->menuName == RE::MainMenu::MENU_NAME) {
		if (a_event->opening)
			globals::features::interiorSun.isInteriorWithSun = false;
	}

	return RE::BSEventNotifyControl::kContinue;
}

void InteriorSun::ClearArrays()
{
	currentCellRoomsAndPortals.clear();

	for (auto& jobArray : replacementJobArrays)
		jobArray.clear();

	arraysCleared = true;
}

void InteriorSun::PopulateReplacementJobArrays(RE::TESObjectCELL* cell, const RE::NiPointer<RE::BSPortalGraph>& portalGraph, const RE::BSShadowDirectionalLight* dirLight, RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>& jobArrays)
{
	if (cell != currentCell || portalGraph != currentPortalGraph) {
		InitialiseOnNewCell(portalGraph);
		currentCell = cell;
		currentPortalGraph = portalGraph;
	}

	const auto jobArraySize = jobArrays.size();

	if (replacementJobArrays.size() != jobArraySize)
		replacementJobArrays.resize(jobArraySize);

	for (auto& jobArray : replacementJobArrays)
		jobArray.clear();

	addedSet.clear();

	// Copy the original job arrays contents into the replacement job arrays
	uint32_t count = 0;
	for (uint32_t i = 0; i < jobArraySize; ++i) {
		for (const auto& object : jobArrays[i]) {
			replacementJobArrays[i].push_back(object);
			addedSet.insert(object.get());
			count++;
		}
	}

	const auto playerPos = RE::PlayerCharacter::GetSingleton()->GetPosition();
	auto lightDir = -dirLight->GetShadowDirectionalLightRuntimeData().sunVector;
	lightDir.Unitize();

	// Add extra rooms and portals that are in the direction of the sun
	for (const auto& object : currentCellRoomsAndPortals) {
		if (addedSet.find(object.get()) != addedSet.end() || !IsInSunDirectionAndWithinShadowDistance(object, lightDir, playerPos))
			continue;

		addedSet.insert(object.get());
		replacementJobArrays[count++ % jobArraySize].push_back(object);
	}

	arraysCleared = false;
}

void InteriorSun::InitialiseOnNewCell(const RE::NiPointer<RE::BSPortalGraph>& portalGraph)
{
	currentCellRoomsAndPortals.clear();

	if (const auto portalSharedNode = portalGraph->portalSharedNode) {
		for (const auto room : portalGraph->rooms)
			currentCellRoomsAndPortals.push_back(room);

		for (auto child : portalGraph->portalSharedNode->GetChildren())
			currentCellRoomsAndPortals.push_back(child);
	}
}

bool InteriorSun::IsInSunDirectionAndWithinShadowDistance(const RE::NiPointer<RE::NiAVObject>& object, const RE::NiPoint3& lightDir, const RE::NiPoint3& playerPos) const
{
	const float radius = object->worldBound.radius;
	const auto diff = object->worldBound.center - playerPos;
	const float distance = diff.Length();
	const float projection = lightDir.Dot(diff);
	return projection >= -radius && (distance - radius) <= *gShadowDistance;
}

void InteriorSun::ApplyInteriorShadowDistance()
{
	if (!gInteriorShadowDistance || !gShadowDistance)
		return;
	const auto tes = RE::TES::GetSingleton();
	const bool interior = tes && tes->interiorCell;
	if (*gInteriorShadowDistance != settings.InteriorShadowDistance || (interior && *gShadowDistance != settings.InteriorShadowDistance)) {
		*gInteriorShadowDistance = settings.InteriorShadowDistance;
		RE::BSShaderManager::UpdateShadowDistanceAndInteriorFlag(interior);
	}
}
#undef I18N_KEY_PREFIX
