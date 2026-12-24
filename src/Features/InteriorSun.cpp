#include "InteriorSun.h"
#include "I18n/I18n.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "InteriorSunOpenings.h"
#include "InteriorSunWindows.h"
#include "RE/B/BSVolumetricLightingRenderData.h"
#include "RenderGraph/Native/Native.h"
#include "State.h"
#include "Utils/GameThread.h"
#include "Utils/NativeHooks.h"
#include "Utils/Serialize.h"
#include "Utils/ThreadSide.h"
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
	WindowShadows,
	DetectOpenings,
	TraceOpeningRims,
	StabilizeShadows,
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
	ImGui::SliderFloat(T(TKEY("interior_shadow_distance"), "Interior Shadow Distance"), &settings.InteriorShadowDistance, 1000.0f, 8000.0f);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_shadow_distance_tooltip"),
							  "Sets the distance shadows are rendered at in interiors. "
							  "Lower values provide higher quality shadows and improved performance but may cause distant interior spaces to light up incorrectly. "));
	}
	ImGui::SliderFloat(T(TKEY("window_glow_multiplier"), "Window Glow Multiplier"), &settings.WindowGlowMultiplier, kWindowGlowMin, kWindowGlowMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("window_glow_tooltip"), "Scales Emissive Multiple on interior shapes with External Emittance, Own Emit, and a matching window texture. A value of 1 preserves the mesh's glow."));
	// Without a rule file the setting does nothing unless holes are found, so it brings the detection with it. The player can still turn that off.
	if (ImGui::Checkbox(T(TKEY("window_shadows"), "Sunlight Through Windows Only"), &settings.WindowShadows) && settings.WindowShadows)
		settings.DetectOpenings = true;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("window_shadows_tooltip"), "Lets the sun into a room only through its windows and holes. Windows need a rule file (InteriorSunWindows.json) that names their textures. Holes are found by Detect Physical Openings, which this turns on. With that off, a room without such windows keeps its usual sunlight."));
	{
		Util::DisableGuard disabled(!settings.WindowShadows);
		ImGui::Checkbox(T(TKEY("detect_openings"), "Detect Physical Openings"), &settings.DetectOpenings);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("detect_openings_tooltip"), "Finds holes in a room's walls and roof and lets the sun in through them. In a room without any, the sun is shut out."));
	}
	{
		Util::DisableGuard disabled(!settings.WindowShadows || !settings.DetectOpenings);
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
	ImGui::Checkbox(T(TKEY("stabilize_shadows"), "Stabilize Shadows"), &settings.StabilizeShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("stabilize_shadows_tooltip"), "Locks the interior sun shadow maps to a fixed world grid so window light and shadow edges stay still while the camera moves. Costs a little shadow resolution."));

	ImGui::SeparatorText(T(TKEY("light_intensity"), "Light Intensity"));
	ImGui::SliderFloat(T(TKEY("global_directional_intensity"), "Global Directional Light"), &settings.GlobalDirectionalIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("interior_directional_intensity"), "Directional Light"), &settings.InteriorDirectionalIntensity, 0.0f, kMaxIntensity, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("interior_directional_intensity_tooltip"), "Multiplies Global Directional Light. Set this in a scene preset to tune sunlight on surfaces and in height fog in one interior. Volumetric Light further scales the fog's sunbeams."));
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
}

void InteriorSun::PostPostLoad()
{
	Snapshot::RegisterCapture(&InteriorSun::Capture);
	InstallWindowGlowHooks();
	InstallWindowShadowHooks();
	// In native mode no shadow map is drawn by the engine.
	if (!RenderGraph::Engine::Native::Requested())
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
	NativeHooks::ReplacedBy<BSBatchRenderer_RenderPassImmediately>("the sun cascades' draws, whose pipelines choose the culling");

	// Hooks and patch to enable directional lighting for interiors
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x399, 0x37D));
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x3AE, 0x392));
	REL::safe_fill(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x397, 0x37B), REL::NOP, 2);

	// Hook for overriding the rooms and portals passed to the directional light culling step to fix light leaking through unrendered geometry
	stl::detour_thunk<DirShadowLightCulling>(REL::RelocationID(101498, 108492));
	NativeHooks::ReplacedBy<DirShadowLightCulling>("the sun's cascade views (Features/Shadows/Sun), which cull casters themselves, and the cascade hold (Integrations/InteriorSun)");

	// Hooks and patches in AIProcess::CalculateLightValue to force interior cells with directional lights to perform raycast checks
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1E7, 0x1F1), REL::NOP, REL::Module::IsAE() ? 2 : 6);
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1ED, 0x1F3));
	NativeHooks::Reached<GetWorldSpace>("an interior cell");
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x2CA, 0x22B), REL::NOP, REL::Module::IsAE() ? 6 : 2);

	gShadowDistance = reinterpret_cast<float*>(REL::RelocationID(528314, 415263).address());
	gInteriorShadowDistance = reinterpret_cast<float*>(REL::RelocationID(513755, 391724).address());
	*gInteriorShadowDistance = settings.InteriorShadowDistance;

	// Patches BSShadowDirectionalLight::SetFrameCamera to read the correct shadow distance value in interior cells
	const std::uintptr_t address = REL::RelocationID(101499, 108496).address() + Util::VersionedRelocation::Select(0xD62, 0xE6C, 0xE9C);
	const std::int32_t displacement = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(gShadowDistance) - (address + 8));
	REL::safe_write(address + 4, &displacement, sizeof(displacement));

	rasterStateCullMode = &CS_ENGINE_READ(ShadowState, Other, globals::game::shadowState)->GetRuntimeData().rasterStateCullMode;

	logger::info("[Interior Sun] Installed hooks");
}

void InteriorSun::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::interiorSun.loaded)
		return;
	Block block{};
	if (const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton()); tes && tes->interiorCell) {
		block.interior = true;
		block.cellHasSun = CellHasSun(tes->interiorCell);
		block.cell = tes->interiorCell->GetFormID();
	}
	const auto& settings = globals::features::interiorSun.settings;
	block.unculledCasters = settings.ForceDoubleSidedRendering;
	block.windows = settings.WindowShadows;
	block.detectOpenings = settings.DetectOpenings;
	block.traceOpeningRims = settings.TraceOpeningRims;
	block.minimumOpeningWidth = settings.MinimumOpeningWidth;
	block.maximumOpeningWidth = settings.MaximumOpeningWidth;
	block.minimumDepthDrop = std::clamp(settings.MinimumDepthDrop, 8.0f, 512.0f);
	block.minimumRimCoverage = static_cast<std::uint32_t>(std::clamp(settings.MinimumRimCoverage, 1, 100));
	a_builder.Set(block);
	// The replacement job arrays belong to the shadow cull, on the game side; out of a sunlit interior they let go of its rooms here.
	auto& singleton = globals::features::interiorSun;
	singleton.UpdateInteriorShadowDistance(IsInteriorWithSun(block.interior, block.cellHasSun));
	if (!IsInteriorWithSun(block.interior, block.cellHasSun) && !singleton.arraysCleared) {
		singleton.ClearArrays();
		singleton.currentCell = nullptr;
		singleton.currentPortalGraph = nullptr;
	}
}

void InteriorSun::EarlyPrepass()
{
	const Block* frame = Snapshot::CurrentBlock<Block>();
	isInteriorWithSun = frame && IsInteriorWithSun(frame->interior, frame->cellHasSun);
}

bool InteriorSun::CellHasSun(const RE::TESObjectCELL* cell)
{
	return cell && cell->cellFlags.all(RE::TESObjectCELL::Flag::kIsInteriorCell, RE::TESObjectCELL::Flag::kShowSky, RE::TESObjectCELL::Flag::kUseSkyLighting,
					   static_cast<RE::TESObjectCELL::Flag>(CellFlagExt::kSunlightShadows));
}

bool InteriorSun::IsInteriorWithSun(bool a_interior, bool a_cellHasSun)
{
	return a_interior && a_cellHasSun;
}

bool InteriorSun::IsInteriorWithSun(const RE::TESObjectCELL* cell)
{
	return CellHasSun(cell);
}

RE::TESWorldSpace* InteriorSun::GetWorldSpace::thunk(RE::TES* tes)
{
	NativeHooks::Fired<GetWorldSpace>();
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
	const auto cell = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton())->interiorCell;
	auto* passedJobArrays = &jobArrays;

	// The cull's own cell decides, not isInteriorWithSun: in native the render side sets that from the snapshot it draws.
	if (cell && IsInteriorWithSun(cell) && !jobArrays.empty()) {
		if (singleton.settings.WindowShadows && singleton.settings.DetectOpenings)
			singleton.ExtendOpeningDepth(cell, *dirLight);
		if (singleton.settings.StabilizeShadows && !singleton.sunFitHoldsCascades)
			singleton.StabilizeCascades(*dirLight);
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
	ThreadSide::ExpectGame("Interior Sun's replacement job arrays");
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

	ThreadSide::ExpectGame("Interior Sun's replacement job arrays");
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

	const auto playerPos = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton())->GetPosition();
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
		for (const auto& room : portalGraph->rooms)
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

void InteriorSun::StabilizeCascades(RE::BSShadowDirectionalLight& light)
{
	// The basis angle snaps to 96 steps (3.75 degrees), so small turns of the engine's view-fitted basis leave it unchanged.
	constexpr float kAngleStep = DirectX::XM_2PI / 96.0f;
	// Grow the held extent with headroom and shrink it only once it is this much larger than needed, so it rarely changes.
	constexpr float kExtentPadding = 1.1f;
	constexpr float kExtentSlack = 1.25f;
	auto& maps = light.GetRuntimeData().shadowmapDescriptors;
	const auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
	const auto count = std::min({ light.shadowMapCount, maps.size(), static_cast<uint32_t>(stableCascades.size()) });
	for (uint32_t i = 0; i < count; ++i) {
		auto& map = maps[i];
		auto& held = stableCascades[i];
		const auto target = static_cast<uint32_t>(map.renderTarget);
		if (!map.camera || target >= RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL || !targets[target].texture) {
			held.valid = false;
			continue;
		}
		auto& camera = *map.camera;
		auto& matrix = camera.GetRuntimeData().worldToCam;
		const float3 rowX{ matrix[0][0], matrix[0][1], matrix[0][2] };
		const float3 rowY{ matrix[1][0], matrix[1][1], matrix[1][2] };
		const float scaleX = rowX.Length();
		const float scaleY = rowY.Length();
		if (!camera.GetRuntimeData2().viewFrustum.bOrtho || !std::isfinite(scaleX) || !std::isfinite(scaleY) || !(scaleX > 0.0f) || !(scaleY > 0.0f)) {
			held.valid = false;
			continue;
		}
		const float3 axisX = rowX / scaleX;
		const float3 axisY = rowY / scaleY;
		const float halfX = 1.0f / scaleX;
		const float halfY = 1.0f / scaleY;
		float3 normal = axisX.Cross(axisY);
		if (std::abs(axisX.Dot(axisY)) > 1e-3f || !(normal.LengthSquared() > 0.5f)) {
			held.valid = false;
			continue;
		}
		normal.Normalize();

		// A basis that depends on the sun alone, turned to the nearest step of the engine's view-fitted one.
		float3 baseX = (std::abs(normal.z) < 0.99f ? float3::UnitZ : float3::UnitX).Cross(normal);
		baseX.Normalize();
		const float3 baseY = normal.Cross(baseX);
		const float angle = std::atan2(axisX.Dot(baseY), axisX.Dot(baseX));
		if (!held.valid || std::abs(std::remainder(angle - held.angle, DirectX::XM_2PI)) > 0.75f * kAngleStep)
			held.angle = std::round(angle / kAngleStep) * kAngleStep;
		const float3 stableX = baseX * std::cos(held.angle) + baseY * std::sin(held.angle);
		const float3 stableY = normal.Cross(stableX);

		D3D11_TEXTURE2D_DESC desc;
		REX::W32::AsReal(targets[target].texture)->GetDesc(&desc);
		const auto& port = camera.GetRuntimeData2().port;
		float texelsX = port.GetWidth() * static_cast<float>(desc.Width);
		float texelsY = port.GetHeight() * static_cast<float>(desc.Height);
		if (!(texelsX >= 1.0f) || !(texelsY >= 1.0f)) {
			texelsX = static_cast<float>(desc.Width);
			texelsY = static_cast<float>(desc.Height);
		}

		// The stable rectangle has to contain the engine's, plus a texel for the snap.
		const float needX = (std::abs(axisX.Dot(stableX)) * halfX + std::abs(axisY.Dot(stableX)) * halfY) * (1.0f + 2.0f / texelsX);
		const float needY = (std::abs(axisX.Dot(stableY)) * halfX + std::abs(axisY.Dot(stableY)) * halfY) * (1.0f + 2.0f / texelsY);
		if (!held.valid || !(held.halfX >= needX) || held.halfX > needX * kExtentSlack)
			held.halfX = needX * kExtentPadding;
		if (!held.valid || !(held.halfY >= needY) || held.halfY > needY * kExtentSlack)
			held.halfY = needY * kExtentPadding;
		held.valid = true;

		// Snap the centre to whole texels of the held extent, so a moving camera slides the map by whole texels only.
		const float3 center = axisX * (-matrix[0][3] * halfX) + axisY * (-matrix[1][3] * halfY);
		const float texelX = 2.0f * held.halfX / texelsX;
		const float texelY = 2.0f * held.halfY / texelsY;
		const float centerX = std::round(center.Dot(stableX) / texelX) * texelX;
		const float centerY = std::round(center.Dot(stableY) / texelY) * texelY;
		const float3 newX = stableX / held.halfX;
		const float3 newY = stableY / held.halfY;
		matrix[0][0] = newX.x;
		matrix[0][1] = newX.y;
		matrix[0][2] = newX.z;
		matrix[0][3] = -centerX / held.halfX;
		matrix[1][0] = newY.x;
		matrix[1][1] = newY.y;
		matrix[1][2] = newY.z;
		matrix[1][3] = -centerY / held.halfY;
	}
}

void InteriorSun::UpdateInteriorShadowDistance(bool a_sunlitInterior)
{
	if (!gInteriorShadowDistance || !gShadowDistance)
		return;
	const float distance = settings.InteriorShadowDistance;
	if (*gInteriorShadowDistance == distance && (!a_sunlitInterior || *gShadowDistance == distance))
		return;
	GameThread::Write(GameWrite::kInteriorShadowDistance, [this, distance] {
		*gInteriorShadowDistance = distance;
		// The cell of the update the write lands in, whose shadows the distance is for.
		const auto tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
		RE::BSShaderManager::UpdateShadowDistanceAndInteriorFlag(tes && tes->interiorCell);
	});
}
#undef I18N_KEY_PREFIX
