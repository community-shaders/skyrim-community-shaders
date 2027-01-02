#include "InteriorSun.h"
#include "I18n/I18n.h"
#include "InteriorSunWindows.h"
#include "RE/B/BSVolumetricLightingRenderData.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Util.h"
#include "Utils/GameThread.h"
#include "Utils/Serialize.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

#include <numbers>

namespace
{
	constexpr float kWindowGlowMin = 0.0f;
	constexpr float kWindowGlowMax = 5.0f;
	constexpr float kMaxIntensity = 5.0f;
	constexpr float kSmallestOpeningWidth = 1.0f;
	constexpr float kLargestOpeningWidth = 128.0f;
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	InteriorSun::Settings,
	ForceDoubleSidedRendering,
	InteriorShadowDistance,
	WindowGlowMultiplier,
	WindowShadows,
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

InteriorSun::InteriorSun()
{
	CS_BIND_SETTINGS("InteriorSun", settings, ForceDoubleSidedRendering, InteriorShadowDistance, WindowShadows, DetectOpenings, TraceOpeningRims,
		MinimumOpeningWidth, MaximumOpeningWidth, MinimumDepthDrop, MinimumRimCoverage);
}

void InteriorSun::DrawSettings()
{
	Util::Checkbox(T(TKEY("force_double_sided"), "Force Double-Sided Rendering"), settings.ForceDoubleSidedRendering);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("force_double_sided_tooltip"),
							  "Disables backface culling during sun shadowmap rendering in interiors. "
							  "Will prevent most light leaking through unmasked/unprepared interiors at a small performance cost. "));
	}
	Util::SliderFloat(T(TKEY("interior_shadow_distance"), "Interior Shadow Distance"), settings.InteriorShadowDistance, 1000.0f, 8000.0f);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_shadow_distance_tooltip"),
							  "Sets the distance shadows are rendered at in interiors. "
							  "Lower values provide higher quality shadows and improved performance but may cause distant interior spaces to light up incorrectly. "));
	}
	ImGui::SliderFloat(T(TKEY("window_glow_multiplier"), "Window Glow Multiplier"), &settings.WindowGlowMultiplier, kWindowGlowMin, kWindowGlowMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("window_glow_tooltip"), "Scales Emissive Multiple on interior shapes with External Emittance, Own Emit, and a matching window texture. A value of 1 preserves the mesh's glow."));
	Util::Checkbox(T(TKEY("window_shadows"), "Sunlight Through Windows Only"), settings.WindowShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("window_shadows_tooltip"), "Lets the sun into a room only through its windows and holes. Windows need a rule file (InteriorSunWindows.json) that names their textures. Holes are found by Detect Physical Openings. With that off, a room without such windows keeps its usual sunlight."));
	{
		Util::DisableGuard disabled(!settings.WindowShadows);
		Util::Checkbox(T(TKEY("detect_openings"), "Detect Physical Openings"), settings.DetectOpenings);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("detect_openings_tooltip"), "Finds holes in a room's walls and roof and lets the sun in through them. In a room without any, the sun is shut out."));
	}
	{
		Util::DisableGuard disabled(!settings.WindowShadows || !settings.DetectOpenings);
		Util::Checkbox(T(TKEY("trace_opening_rims"), "Trace Opening Rims"), settings.TraceOpeningRims);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("trace_opening_rims_tooltip"), "Follow irregular rock edges in the shadow map. Min Depth Drop sets the clearance required behind the rim."));
		Util::SliderFloat(T(TKEY("minimum_opening_width"), "Min Opening Width"), settings.MinimumOpeningWidth, kSmallestOpeningWidth, kLargestOpeningWidth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Util::SliderFloat(T(TKEY("maximum_opening_width"), "Max Opening Width"), settings.MaximumOpeningWidth, 0.0f, kLargestOpeningWidth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("maximum_opening_width_tooltip"), "Set a width in game units to admit gaps between opposing edges, such as roof boards. Zero uses the entire enclosed opening."));
		Util::SliderFloat(T(TKEY("minimum_depth_drop"), "Min Depth Drop"), settings.MinimumDepthDrop, 8.0f, 512.0f, "%.0f");
		Util::SliderInt(T(TKEY("minimum_rim_coverage"), "Min Rim Coverage"), settings.MinimumRimCoverage, 1, 100, "%d%%");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("minimum_rim_coverage_tooltip"), "Complete an enclosed opening when this percentage of its rim meets Min Depth Drop. Lower values admit more of a shallow, angled rim."));
	}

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
	settings.MinimumOpeningWidth = Util::ClampFinite(settings.MinimumOpeningWidth, Settings{}.MinimumOpeningWidth, kSmallestOpeningWidth, kLargestOpeningWidth);
	settings.MaximumOpeningWidth = Util::ClampFinite(settings.MaximumOpeningWidth, Settings{}.MaximumOpeningWidth, 0.0f, kLargestOpeningWidth);
	settings.MinimumDepthDrop = Util::ClampFinite(settings.MinimumDepthDrop, Settings{}.MinimumDepthDrop, 8.0f, 512.0f);
	settings.MinimumRimCoverage = std::clamp(settings.MinimumRimCoverage.Get(), 1, 100);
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
	InteriorSunWindows::InstallHooks();

	// Hooks and patch to enable directional lighting for interiors
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x399, 0x37D));
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x3AE, 0x392));
	REL::safe_fill(REL::RelocationID(35562, 36561).address() + REL::Relocate(0x397, 0x37B), REL::NOP, 2);

	// Hooks and patches in AIProcess::CalculateLightValue to force interior cells with directional lights to perform raycast checks
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1E7, 0x1F1), REL::NOP, REL::Module::IsAE() ? 2 : 6);
	stl::write_thunk_call<GetWorldSpace>(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1ED, 0x1F3));
	REL::safe_fill(REL::RelocationID(38900, 39946).address() + REL::Relocate(0x2CA, 0x22B), REL::NOP, REL::Module::IsAE() ? 6 : 2);

	gShadowDistance = reinterpret_cast<float*>(REL::RelocationID(528314, 415263).address());
	gInteriorShadowDistance = reinterpret_cast<float*>(REL::RelocationID(513755, 391724).address());
	*gInteriorShadowDistance = settings.InteriorShadowDistance;

	logger::info("[Interior Sun] Installed hooks");
}

void InteriorSun::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::interiorSun.loaded)
		return;
	Block block{};
	if (const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton()); tes && tes->interiorCell) {
		block.cellHasSun = CellHasSun(tes->interiorCell);
		block.cell = tes->interiorCell->GetFormID();
	}
	const auto& settings = globals::features::interiorSun.settings;
	block.unculledCasters = settings.ForceDoubleSidedRendering.Adopted();
	block.windows = settings.WindowShadows.Adopted();
	block.detectOpenings = settings.DetectOpenings.Adopted();
	block.traceOpeningRims = settings.TraceOpeningRims.Adopted();
	block.minimumOpeningWidth = settings.MinimumOpeningWidth.Adopted();
	block.maximumOpeningWidth = settings.MaximumOpeningWidth.Adopted();
	block.minimumDepthDrop = std::clamp(settings.MinimumDepthDrop.Adopted(), 8.0f, 512.0f);
	block.minimumRimCoverage = static_cast<std::uint32_t>(std::clamp(settings.MinimumRimCoverage.Adopted(), 1, 100));
	a_builder.Set(block);
	// Under the world map the engine uses the exterior's distance, though the cell stays loaded.
	globals::features::interiorSun.UpdateInteriorShadowDistance(block.cellHasSun && Util::IsGameInterior());
}

void InteriorSun::BeginRender()
{
	const auto& snapshot = Snapshot::Current();
	const Block* frame = Snapshot::CurrentBlock<Block>();
	isInteriorWithSun = frame && frame->cellHasSun && !snapshot->menus.main;
}

bool InteriorSun::CellHasSun(const RE::TESObjectCELL* cell)
{
	return cell && cell->cellFlags.all(RE::TESObjectCELL::Flag::kIsInteriorCell, RE::TESObjectCELL::Flag::kShowSky, RE::TESObjectCELL::Flag::kUseSkyLighting,
					   static_cast<RE::TESObjectCELL::Flag>(CellFlagExt::kSunlightShadows));
}

RE::TESWorldSpace* InteriorSun::GetWorldSpace::thunk(RE::TES* tes)
{
	if (const auto cell = tes->interiorCell)
		return CellHasSun(cell) ? enableInteriorSun : disableInteriorSun;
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

void InteriorSun::UpdateInteriorShadowDistance(bool a_sunlitInterior)
{
	const float distance = settings.InteriorShadowDistance.Adopted();
	if (*gInteriorShadowDistance == distance && (!a_sunlitInterior || *gShadowDistance == distance))
		return;
	GameThread::Queue("Interior Sun's shadow distance", [this, distance] {
		*gInteriorShadowDistance = distance;
		// What the update that the write lands in shows, whose shadows the distance is for.
		const auto* shaderState = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		RE::BSShaderManager::UpdateShadowDistanceAndInteriorFlag(shaderState && shaderState->interior);
	});
}
#undef I18N_KEY_PREFIX
