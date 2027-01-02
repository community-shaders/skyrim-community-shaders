#include "LightLimitFix.h"
#include "Diagnostics/Capture/Rows.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Native/RenderScene.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/Publication.h"
#include "Snapshot/ShadowCameras.h"

#include "CSEditor/EditorWindow.h"
#include "Effects11.h"
#include "LightLimitFix/Common.h"
#include "LightLimitFix/LightAttach.h"
#include "LightLimitFix/LightCulling.h"
#include "LightLimitFix/LocalShadowCandidates.h"
#include "LightLimitFix/SpriteLights.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "ScreenSpaceShadows.h"
#include "Utils/ColorSpace.h"
#include <bitset>

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Simulation/Step.h"
#include "State.h"
#include "Utils/DebugSection.h"

#include <bit>
#include <numbers>

#include "SceneRenderer/Api/LightRecords.h"
#include "Simulation/Publication.h"

#define I18N_KEY_PREFIX "feature.light_limit_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LightLimitFix::Settings,
	EnableParticleLights,
	EnableParticleLightsCulling,
	EnableLightsVisualisation,
	LightsVisualisationMode,
	EnableLocalShadows,
	LocalShadowSlots,
	LocalShadowResolution,
	LocalShadowSamples,
	LocalShadowFilterScale,
	SkipRedundantLightAttach)

static constexpr uint CLUSTER_MAX_LIGHTS = 128;

/** @brief Returns the index of the largest option not above a_value, or 0 when every option is above it. Options must be ascending. */
template <size_t N>
static int FindOptionIndex(const std::array<uint32_t, N>& a_options, uint32_t a_value)
{
	int index = 0;
	for (int i = 1; i < static_cast<int>(N); i++) {
		if (a_value >= a_options[i])
			index = i;
	}
	return index;
}

LightLimitFix::LightLimitFix()
{
	CS_BIND_SETTINGS("LightLimitFix", settings, EnableParticleLights, EnableParticleLightsCulling, EnableLocalShadows, LocalShadowSlots,
		LocalShadowResolution);
}

uint32_t LightLimitFix::LocalShadowResolutionFor(uint32_t a_setting, uint32_t a_engineResolution)
{
	const uint32_t engineResolution = std::max(a_engineResolution, 1u);
	const uint32_t requested = a_setting == 0 ? engineResolution : std::max(a_setting, LOCAL_SHADOW_MIN_RESOLUTION);
	const uint32_t resolution = std::min(requested, engineResolution);
	// LocalShadowCopyCS tree-reduces, so the downsample ratio must be a power of two.
	if (engineResolution % resolution != 0 || !std::has_single_bit(engineResolution / resolution))
		return engineResolution;
	return resolution;
}

void LightLimitFix::DrawLocalShadowSettings()
{
	ImGui::SeparatorText(T(TKEY("local_shadows"), "Local Light Shadows"));

	Util::Checkbox(T(TKEY("enable_local_shadows"), "(Experimental) Enable Local Light Shadows"), settings.EnableLocalShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_local_shadows_tooltip"),
							  "Keeps the shadow maps of shadow-casting lights and rotates which of them are drawn each frame.\n"
							  "More than four lights can cast shadows at once at the same rendering cost as vanilla. Lights with characters inside their radius are refreshed every frame, nearest to the camera first."));
	}

	ImGui::TextDisabled("%s", T(TKEY("local_shadows_follow_dclf"), "Drawcall Limit Fix draws the shadow maps. The cache rotates which lights it draws each frame and keeps the maps of the lights it drew."));

	if (settings.EnableLocalShadows && !localShadowsAtStartup)
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("local_shadows_restart_to_enable"), "Requires restart to enable Local Light Shadows."));

	if (settings.EnableLocalShadows) {
		const uint64_t slotsMegabytes = (settings.LocalShadowSlots.Get() * GetLocalShadowSlotBytes(localShadowShape)) >> 20;
		const std::string slotsFormat = localShadowShape ? std::vformat(T(TKEY("local_shadow_slots_format"), "%d ({} MB)"), std::make_format_args(slotsMegabytes)) : "%d";
		Util::SliderInt(T(TKEY("local_shadow_slots"), "Shadow Cache Slots"), settings.LocalShadowSlots, static_cast<int>(MIN_LOCAL_SHADOW_SLOTS), static_cast<int>(MAX_LOCAL_SHADOW_SLOTS), slotsFormat.c_str(), ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_slots_tooltip"), "Maximum number of lights that can hold a cached shadow map at the same time. Each slot costs video memory at the cache resolution."));
		}

		const char* resolutionOptions[] = { T(TKEY("local_shadow_resolution_match_game"), "Match Game"), "512", "1024", "2048" };
		int resolutionIndex = settings.LocalShadowResolution.Get() == 0 ? 0 : 1 + FindOptionIndex(LOCAL_SHADOW_RESOLUTION_OPTIONS, settings.LocalShadowResolution.Get());
		if (ImGui::Combo(T(TKEY("local_shadow_resolution"), "Shadow Cache Resolution"), &resolutionIndex, resolutionOptions, static_cast<int>(std::size(resolutionOptions))))
			settings.LocalShadowResolution = resolutionIndex == 0 ? 0u : LOCAL_SHADOW_RESOLUTION_OPTIONS[resolutionIndex - 1];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_resolution_tooltip"), "Resolution of each cached shadow map. Match Game uses the shadow map resolution from the game INI, the same detail as the game's own shadow-casting lights. Lower values save video memory but soften shadows."));
		}

		static const char* sampleOptions[] = { "1", "4", "8" };
		int sampleIndex = FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples);
		if (ImGui::Combo(T(TKEY("local_shadow_samples"), "Shadow Filter Samples"), &sampleIndex, sampleOptions, static_cast<int>(std::size(sampleOptions))))
			settings.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[sampleIndex];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_samples_tooltip"), "Filter taps per shadow lookup. More taps give softer edges at a higher cost per shadowed light."));
		}

		ImGui::SliderFloat(T(TKEY("local_shadow_filter_scale"), "Shadow Filter Scale"), &settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_filter_scale_tooltip"), "Scales the softening radius set by fPoissonRadiusScale in the game INI. 1.0 matches the game's own shadow-casting lights."));
		}
	}

	ImGui::Spacing();
}

void LightLimitFix::DrawLightAttachSettings()
{
	Util::DisableGuard disableUnsupported(!LightAttach::IsSupported());
	ImGui::Checkbox(T(TKEY("skip_redundant_light_attach"), "Skip Redundant Light Updates"), &settings.SkipRedundantLightAttach);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("skip_redundant_light_attach_tooltip"),
				"The game re-checks every dynamic light's nearby geometry each frame, which costs milliseconds in scenes with hundreds of lights. "
				"With this on, a light that has not moved or changed is only re-checked every 60 frames."));
	}
}

void LightLimitFix::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_particle_lights"), "Enable Particle Lights"), settings.EnableParticleLights);

	ImGui::Spacing();

	DrawLightAttachSettings();

	ImGui::Spacing();

	DrawLocalShadowSettings();
}

void LightLimitFix::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text("%s", std::vformat(T(TKEY("clustered_light_count"), "Clustered Light Count : {}"), std::make_format_args(lightCount)).c_str());
	ImGui::Text("%s", std::vformat(T(TKEY("particle_light_count"), "Particle Lights : {}"), std::make_format_args(particleLightCount)).c_str());
	if (IsLocalShadowsEnabled()) {
		ImGui::Text("%s", std::vformat(T(TKEY("shadow_casters_stats"), "Shadow Casters : {} tracked, {} cached, {} rendered this frame"),
							  std::make_format_args(localShadowStatTracked, localShadowStatCached, localShadowStatRendered))
							  .c_str());
	}
	if (localShadowsAtStartup) {
		const uint64_t cacheMegabytes = (localShadowShape.slots * GetLocalShadowSlotBytes(localShadowShape)) >> 20;
		ImGui::Text("%s", std::vformat(T(TKEY("shadow_cache_stats"), "Shadow Cache : {} x {}x{}, {} MB"),
							  std::make_format_args(localShadowShape.slots, localShadowShape.resolution, localShadowShape.resolution, cacheMegabytes))
							  .c_str());
	}

	ImGui::Spacing();

	ImGui::Checkbox(T(TKEY("enable_lights_vis"), "Enable Lights Visualisation"), &settings.EnableLightsVisualisation);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_lights_vis_tooltip"), "Enables visualization of the light limit\n"));
	}

	{
		const char* comboOptions[] = {
			T(TKEY("lights_vis_mode_clustered_lights"), "Clustered Lights Count"),
			T(TKEY("lights_vis_mode_shadow_mask"), "Shadow Mask")
		};
		ImGui::Combo(T(TKEY("lights_vis_mode"), "Lights Visualisation Mode"), (int*)&settings.LightsVisualisationMode, comboOptions, 2);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("lights_vis_mode_tooltip"),
								  " - Visualise the number of clustered lights.\n"
								  " - Visualize the Shadow Mask.\n"));
		}
	}
}

void LightLimitFix::Reset()
{
	// Here and not in the menu, so the define also follows presets, loaded settings and test steps.
	if (lightsVisualisationDefine == static_cast<bool>(settings.EnableLightsVisualisation))
		return;
	lightsVisualisationDefine = settings.EnableLightsVisualisation;
	globals::state->SetFeatureDefine("LLFDEBUG", lightsVisualisationDefine);
}

void LightLimitFix::DrawOverlay()
{
	if (!settings.EnableLightsVisualisation)
		return;
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * Util::GetUIScale();
	ImGui::SetNextWindowPos(ImVec2(pos, pos), ImGuiCond_Always);
	ImGui::Begin("##LLFDebug", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
	Util::Text::Error("%s", T(TKEY("debug_feature_enabled"), "DEBUG FEATURE - LIGHT LIMIT VISUALISATION ENABLED"));
	ImGui::End();
}

LightLimitFix::PerFrame LightLimitFix::GetCommonBufferData()
{
	PerFrame perFrame{};
	perFrame.EnableLightsVisualisation = settings.EnableLightsVisualisation;
	perFrame.LightsVisualisationMode = settings.LightsVisualisationMode;
	const auto grid = LightCulling::Get().ClusterGrid();
	std::copy(grid.begin(), grid.end(), perFrame.ClusterSize);
	if (!IsLocalShadowCacheActive())
		return perFrame;
	perFrame.EnableLocalShadows = true;

	auto sanitize = [](float a_value, float a_min, float a_max) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_min;
	};

	const float texelSize = 1.0f / static_cast<float>(localShadowShape.resolution);
	const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
	const float poissonRadiusScale = prepared.valid && prepared.pointLights ? sanitize(prepared.pointLights->poissonRadiusScale, 0.0f, LOCAL_SHADOW_MAX_POISSON_RADIUS) : LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
	const float filterRadius = poissonRadiusScale / static_cast<float>(localShadowShape.engineResolution);

	perFrame.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples)];
	perFrame.LocalShadowFilterRadius = filterRadius * sanitize(settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX);
	perFrame.LocalShadowTexelSize = texelSize;
	return perFrame;
}

void LightLimitFix::SetupResources()
{
	const auto* graphicsState = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState);
	LightCulling::Get().Setup({ ((uint)graphicsState->screenWidth + 63) / 64, ((uint)graphicsState->screenHeight + 63) / 64, 32 }, MAX_LIGHTS, sizeof(LightData), CLUSTER_MAX_LIGHTS);

	if (localShadowsAtStartup)
		LocalShadowsPasses::Get().Setup();
}

void LightLimitFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LightLimitFix::LoadSettings(json& o_json)
{
	settings = o_json;
	// Older files hold 2 for the clustered lights and 3 for the shadow mask.
	settings.LightsVisualisationMode &= 1u;
}

void LightLimitFix::RestoreDefaultSettings()
{
	settings = {};
}

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object)
{
	if (object == nullptr) {
		return nullptr;
	}

	static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
	static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();

	const auto* rtti = object->GetRTTI();
	if (rtti == roomRtti || rtti == portalRtti) {
		return static_cast<RE::NiNode*>(object);
	}

	return GetParentRoomNode(object->parent);
}

RE::NiNode* LightLimitFix::GetRoomNode(RE::NiAVObject* a_object) const
{
	return GetParentRoomNode(a_object);
}

int LightLimitFix::GetRoomIndexForRoom(const RE::NiNode* a_room) const
{
	if (a_room && !roomNodes.empty())
		if (auto it = roomNodes.find(const_cast<RE::NiNode*>(a_room)); it != roomNodes.cend())
			return it->second;
	return -1;
}

void LightLimitFix::SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition)
{
	const auto worldPos = a_initialPosition - eyePositionCached;
	a_light.positionWS.data.x = worldPos.x;
	a_light.positionWS.data.y = worldPos.y;
	a_light.positionWS.data.z = worldPos.z;
}

void LightLimitFix::Prepass()
{
	ZoneScoped;
	UpdateLights();
}

bool LightLimitFix::IsValidLight(RE::BSLight* a_light)
{
	return a_light && !a_light->light->GetFlags().any(RE::NiAVObject::Flag::kHidden);
}

bool LightLimitFix::IsGlobalLight(RE::BSLight* a_light)
{
	return !(a_light->portalStrict || !a_light->portalGraph);
}

void LightLimitFix::PostPostLoad()
{
	particleLightConfigs.Load();
	LightAttach::Install();
	localShadowsAtStartup = settings.EnableLocalShadows;

	stl::detour_thunk<CreatePointLight>(REL::RelocationID(17208, 17610));
	stl::detour_thunk<BSLight_GetLuminance>(REL::RelocationID(101303, 108292));
	PatchMinimumFade();
}

RE::NiPointLight* LightLimitFix::CreatePointLight::thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly)
{
	const auto niLight = func(ligh, refr, root, forceDynamic, useLightRadius, affectRequesterOnly);

	if (ligh && root && niLight)
		SetExtLightData(niLight, ligh);
	// The light was queued before its fade, attenuation and the extension data above were written, so its record is read again.
	if (niLight)
		SceneRenderer::ScenePublish::NoteLightWritten(niLight);

	return niLight;
}

void LightLimitFix::SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh)
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);
	runtimeData->flags.set(LightFlags::Initialised);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)))
		runtimeData->flags.set(LightFlags::InverseSquare);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)))
		runtimeData->flags.set(LightFlags::Linear);
	runtimeData->cutoffOverride = std::clamp(ligh->data.fallofExponent, 0.01f, 1.f);
	runtimeData->lighFormId = ligh->formID;
	const float size = ligh->data.fov >= 50.0f ? std::numbers::sqrt2_v<float> : ligh->data.fov;
	runtimeData->size = std::clamp(size, 0.01f, 50.0f);
}

LightLimitFix::LightData LightLimitFix::ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight, const PublishedLightValues* a_published) const
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (runtimeData->flags.none(LightFlags::Initialised)) {
		const auto userData = niLight->GetUserData();
		logger::debug("[LLF] FormID: 0x{:08X} | Light*: {:p} | Name: {} - light uninitialised", userData ? userData->formID : 0, static_cast<void*>(niLight), niLight->name.c_str());
		runtimeData->flags.set(LightFlags::Initialised);
	}

	const auto& editorRef = EditorWindow::GetSingleton()->lightEditor;

	LightData light{};
	light.lightFlags = runtimeData->flags;
	const auto workingColor = globals::features::linearLighting.LightColorToWorking(niLight, false, a_published ? &a_published->diffuse : nullptr);
	light.color = float3{ workingColor.red, workingColor.green, workingColor.blue };
	light.radius = a_published ? a_published->radius : runtimeData->radius;
	light.fade = a_published ? a_published->fade : runtimeData->fade;

	const bool isInvSq = light.lightFlags.any(LightFlags::InverseSquare);
	if (bsLight->pointLight && ((isInvSq && editorRef.disableInvSqLights) || (!isInvSq && editorRef.disableRegularLights)))
		light.lightFlags.set(LightFlags::Disabled);

	if (bsLight->pointLight && isInvSq) {
		light.fade *= InverseSquareFadeScale;
		light.radius = CalculateRadius(light.fade, bsLight->IsShadowLight(), runtimeData->cutoffOverride, runtimeData->size);
		runtimeData->radius = light.radius;
		light.fadeZone = 1.f / (light.radius * std::clamp(FadeZoneBase / light.radius, 0.f, 1.f));
		light.sizeBias = ScaledUnitsSq * runtimeData->size * runtimeData->size * 0.5f;
	}
	light.invRadius = 1.f / light.radius;
	return light;
}

float LightLimitFix::CalculateRadius(const float intensity, const bool shadowCaster, const float cutoffOverride, const float size)
{
	float cutoff = shadowCaster ? DefaultShadowCasterCutoff : DefaultCutoff;
	cutoff = cutoffOverride == 1.f ? cutoff : cutoffOverride;
	const float radius = std::sqrt(ScaledUnitsSq * ((2 * intensity - cutoff * size * size) / (2 * cutoff)));
	return radius > 0.f ? radius : 1.f;
}

inline float LightLimitFix::SmoothStep(const float edge0, const float edge1, const float x)
{
	const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

float LightLimitFix::GetAttenuation(const float distance, const float radius, const float size)
{
	const float attenuation = ScaledUnitsSq / (distance * distance + ScaledUnitsSq * size * size / 2);
	const float fadeZone = std::clamp(FadeZoneBase / radius, 0.0f, 1.0f);
	const float fade = SmoothStep(0, radius * fadeZone, radius - distance);
	return attenuation * fade;
}

float LightLimitFix::BSLight_GetLuminance::thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight)
{
	auto* niLight = bsLight->light.get();
	if (!niLight)
		return func(bsLight, targetPosition, refLight);

	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (refLight == niLight || runtimeData->flags.any(LightFlags::Disabled))
		return 0.0f;

	if (!bsLight->pointLight || runtimeData->flags.none(LightFlags::InverseSquare))
		return func(bsLight, targetPosition, refLight);

	const float dist = niLight->world.translate.GetDistance(*targetPosition);
	const float attenuation = GetAttenuation(dist, runtimeData->radius, runtimeData->size);
	const float luminance = (runtimeData->diffuse.red + runtimeData->diffuse.green + runtimeData->diffuse.blue) * runtimeData->fade * InverseSquareFadeScale * attenuation * (1.0f / 3.0f);
	bsLight->luminance = luminance;

	return luminance;
}

void LightLimitFix::PatchMinimumFade()
{
	// In ShadowSceneNode::EnableLight, identical on SE, AE 1.6 and AE 1.7: movss xmm0, [0.05]; comiss xmm0, [rax + fade]; ja detach.
	// rax = NiLight, rbx = BSLight. A detached light gets no rooms, so a portal-strict one lights nothing.
	constexpr auto fadeCheck = REL::make_pattern<"F3 0F 10 05 ?? ?? ?? ?? 0F 2F 80 34 01 00 00 0F 87">();
	constexpr std::uintptr_t fadeCheckOffset = 0x44;
	constexpr std::uintptr_t loadSize = 8;
	constexpr std::uint32_t runtimeDataOffset = 0x134 - offsetof(LLFCommon::RuntimeLightDataExt, fade);

	const auto address = REL::RelocationID(99708, 106342).address() + fadeCheckOffset;
	if (!REL::verify_code(address, fadeCheck)) {
		logger::warn("[LLF] Dim inverse square lights not fixed: unexpected code at the engine's minimum fade check (another mod or an unverified runtime)");
		return;
	}

	std::int32_t displacement{};
	std::memcpy(&displacement, reinterpret_cast<const void*>(address + loadSize - sizeof(displacement)), sizeof(displacement));
	const float minimumFade = *reinterpret_cast<const float*>(address + loadSize + displacement);

	struct LoadMinimumFade : Xbyak::CodeGenerator
	{
		LoadMinimumFade(float a_minimumFade, std::uintptr_t a_return)
		{
			Xbyak::Label load, returnAddress;
			mov(ecx, std::bit_cast<std::uint32_t>(a_minimumFade));
			test(dword[rax + runtimeDataOffset + offsetof(LLFCommon::RuntimeLightDataExt, flags)], static_cast<std::uint32_t>(LightFlags::InverseSquare));
			jz(load);
			cmp(byte[rbx + offsetof(RE::BSLight, pointLight)], 0);
			jz(load);
			mov(ecx, std::bit_cast<std::uint32_t>(a_minimumFade / InverseSquareFadeScale));
			L(load);
			movd(xmm0, ecx);
			jmp(ptr[rip + returnAddress]);
			L(returnAddress);
			dq(a_return);
		}
	};
	static LoadMinimumFade code(minimumFade, address + loadSize);
	SKSE::GetTrampoline().write_branch<5>(address, code.getCode());
}

void LightLimitFix::DataLoaded()
{
	auto iMagicLightMaxCount = CS_ENGINE_READ(Ini, globals::game::gameSettingCollection)->GetSetting("iMagicLightMaxCount");
	iMagicLightMaxCount->data.i = MAXINT32;
	logger::info("[LLF] Unlocked magic light limit");
}

void LightLimitFix::ReadLights(RE::ShadowSceneNode* a_node, std::vector<CapturedLight>& a_out)
{
	if (!a_node)
		return;
	const auto& shadows = globals::features::screenSpaceShadows;
	const bool contactShadows = shadows.loaded && shadows.localContact.LocalContactEnable;
	// A held torch's light hangs under the player's third- or first-person 3D. Only the local contact shadows ask.
	const RE::NiAVObject* playerRoots[2]{};
	if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
		playerRoots[0] = player->Get3D(false);
		playerRoots[1] = player->Get3D(true);
	}
	auto add = [&](const RE::NiPointer<RE::BSLight>& e) {
		auto* bsLight = e.get();
		auto* niLight = bsLight ? bsLight->light.get() : nullptr;
		if (!niLight)
			return;
		// The lights the simulation's step writes have a scene record. The main thread's own (the player's, projectiles') are read here.
		SceneRenderer::ScenePublish::LightRecord record{};
		const bool published = SceneRenderer::ScenePublish::ReadLight(*bsLight, record);
		if (published ? record.hidden : !IsValidLight(bsLight))
			return;
		auto& light = a_out.emplace_back();
		light.light = bsLight;
		const bool edited = LightEditor::ApplyOverrides(niLight);
		const PublishedLightValues values{ { record.diffuse[0], record.diffuse[1], record.diffuse[2] }, record.radius, record.fade };
		light.data = ProcessLight(bsLight, niLight, published && !edited ? &values : nullptr);
		light.position = published ? RE::NiPoint3{ record.position[0], record.position[1], record.position[2] } : niLight->world.translate;
		// Written on this thread, by BSLight::CullAndFade.
		light.lodDimmer = bsLight->lodDimmer;
		// Not the record's: ProcessLight computes an inverse-square light's radius.
		light.lightRadius = published ? light.data.radius : niLight->GetLightRuntimeData().radius.x;
		light.clock = static_cast<std::uint8_t>(published ? Simulation::Publication::Clock::Lane : Simulation::Publication::Clock::Main);
		light.lodFade = bsLight->lodFade;
		light.affectWater = bsLight->affectWater;
		if (contactShadows) {
			// A light the player carries would shadow everything with the player's body. It never has a scene record.
			bool playerAttached = false;
			if (!published)
				for (const RE::NiAVObject* parent = niLight->parent; parent && !playerAttached; parent = parent->parent)
					playerAttached = parent == playerRoots[0] || parent == playerRoots[1];
			if (!playerAttached)
				ReadContactLight(light, *bsLight, *niLight, published && !edited ? record.fade : LLFCommon::RuntimeLightDataExt::Get(niLight)->fade);
		}
		light.global = IsGlobalLight(bsLight);
		if (!light.global) {
			for (const auto& roomPtr : bsLight->rooms)
				if (roomPtr)
					light.rooms.push_back(roomPtr);
			for (const auto& portalPtr : bsLight->portals)
				if (auto* node = portalPtr->portalSharedNode.get())
					light.rooms.push_back(node);
			// The rooms its shadow map draws. The light must not leave a room while its casters stay.
			for (const auto* room : DCLF::LightSelection::Get().StrictRooms(bsLight)) {
				auto* node = static_cast<RE::NiNode*>(const_cast<void*>(room));
				if (std::ranges::find(light.rooms, node) == light.rooms.end())
					light.rooms.push_back(node);
			}
		}
		if (bsLight->IsShadowLight()) {
			light.shadowLight = true;
			light.frustum = static_cast<RE::BSShadowLight*>(bsLight)->GetIsFrustumLight();
		}
	};
	for (auto& e : a_node->GetRuntimeData().activeLights)
		add(e);
	for (auto& e : a_node->GetRuntimeData().activeShadowLights)
		add(e);
	eastl::erase_if(contactLightFades, [](auto& entry) { return !std::exchange(entry.second.seen, false); });
}

void LightLimitFix::ReadContactLight(CapturedLight& a_out, RE::BSLight& a_light, RE::NiLight& a_niLight, float a_fade)
{
	if (a_out.data.lightFlags.any(LightFlags::Disabled))
		return;
	// Intensity and radius decide which light a ray is traced to, so their flicker would shuffle the rays.
	const float restScale = GetFlickerRestScale(&a_niLight, a_fade);
	float radius = a_out.data.radius;
	if (a_light.pointLight && a_out.data.lightFlags.any(LightFlags::InverseSquare)) {
		const auto* runtimeData = LLFCommon::RuntimeLightDataExt::Get(&a_niLight);
		radius = CalculateRadius(InverseSquareFadeScale * a_fade * restScale, a_light.IsShadowLight(), runtimeData->cutoffOverride, runtimeData->size);
	}
	if (!(radius < CONTACT_MAX_LIGHT_RADIUS))
		return;
	a_out.contactRadius = radius;
	a_out.contactRestScale = restScale;
	// At a shallow angle the jitter of a flickering light would sweep its shadows across the surface.
	a_out.contactPinned = GetShadowRestPosition(a_niLight, a_out.contactRest);
}

namespace
{
	const RE::Setting* PoissonRadiusScale()
	{
		static constexpr const char* kName = "fPoissonRadiusScale:Display";
		auto* ini = CS_ENGINE_READ(Ini, globals::game::iniSettingCollection);
		if (auto* setting = ini ? ini->GetSetting(kName) : nullptr)
			return setting;
		auto* prefs = CS_ENGINE_READ(Ini, globals::game::iniPrefSettingCollection);
		return prefs ? prefs->GetSetting(kName) : nullptr;
	}
}

std::shared_ptr<const LightLimitFixLights> LightLimitFix::CaptureLights(const Snapshot::FrameSnapshot& a_snapshot)
{
	const Snapshot::EngineReads::CaptureScope scope;
	auto captured = std::make_shared<LightLimitFixLights>();
	captured->id = a_snapshot.id;
	captured->times[static_cast<std::size_t>(Simulation::Publication::Clock::Main)] = Snapshot::PresentationClock::MainTime(a_snapshot);
	if (a_snapshot.sim)
		captured->times[static_cast<std::size_t>(Simulation::Publication::Clock::Lane)] = Snapshot::PresentationClock::LaneTime(*a_snapshot.sim);
	static const auto* fadeStart = reinterpret_cast<const float*>(REL::RelocationID(527668, 414582).address());
	static const auto* fadeEnd = reinterpret_cast<const float*>(REL::RelocationID(527669, 414583).address());
	captured->lightFadeStart = *CS_ENGINE_READ(Data, fadeStart);
	captured->lightFadeEnd = *CS_ENGINE_READ(Data, fadeEnd);
	static const auto* poissonRadiusScale = PoissonRadiusScale();
	if (poissonRadiusScale)
		captured->poissonRadiusScale = poissonRadiusScale->data.f;
	if (auto* smState = CS_ENGINE_READ(ShaderManagerState, globals::game::smState)) {
		ReadLights(smState->shadowSceneNode[0], captured->lights);
		if (localShadowsAtStartup) {
			captured->casterInputs = true;
			ReadCasterInputs(smState->shadowSceneNode[0], captured->actors, captured->shadowLights);
		}
	}
	return captured;
}

void LightLimitFix::ReadCasterInputs(RE::ShadowSceneNode* a_node, std::vector<CapturedActor>& a_actors, std::vector<CapturedShadowLight>& a_lights)
{
	auto addActor = [&](RE::Actor* a_actor) {
		if (a_actor && a_actor->Get3D())
			a_actors.push_back({ a_actor->GetPosition(), a_actor->GetFormID(), a_actor->IsDead(), a_actor->IsPlayerRef() });
	};
	addActor(CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()));
	if (auto processLists = CS_ENGINE_READ(Data, RE::ProcessLists::GetSingleton())) {
		for (auto& handle : processLists->highActorHandles) {
			if (auto actor = handle.get())
				addActor(actor.get());
		}
	}
	if (!a_node)
		return;
	for (auto& entry : a_node->GetRuntimeData().activeShadowLights) {
		auto* light = entry.get();
		auto* niLight = light ? light->light.get() : nullptr;
		if (!niLight)
			continue;
		RE::NiPoint3 origin = niLight->world.translate;
		// Drawcall Limit Fix's shadow views always draw a flickering light from its rest position.
		const bool pinned = GetShadowRestPosition(*niLight, origin);
		a_lights.push_back({ niLight->world.rotate, origin, niLight->GetLightRuntimeData().radius.x, light, niLight,
			niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden), pinned });
	}
}

namespace
{
	/**
	* @brief With Motion Interpolation on: the captured lights and actors, blended to the render's presentation time on the same
	* clocks as the drawn bodies, so that a light moves with its bearer. Render owner.
	*/
	Snapshot::PresentationTrack& LightLimitTrack()
	{
		static Snapshot::PresentationTrack track;
		return track;
	}

	// Actors are keyed apart from lights (BSLight pointers).
	constexpr std::uint64_t kActorKey = 1ull << 63;

	// A light's rest position has a track of its own: the light's would bring its jitter along.
	constexpr std::uint64_t kRestKey = 1ull << 62;

	std::uint64_t LightKey(const RE::BSLight* a_light)
	{
		return reinterpret_cast<std::uintptr_t>(a_light);
	}

	/** @brief Starts this render's blend and feeds a capture it has not seen. False when nothing blends. */
	bool SyncLightTrack(const LightLimitFixLights& a_lights)
	{
		using Clock = Simulation::Publication::Clock;
		auto& track = LightLimitTrack();
		if (track.Begin(a_lights.id)) {
			for (const auto& light : a_lights.lights) {
				if (light.clock >= a_lights.times.size())
					continue;
				const float position[3]{ light.position.x, light.position.y, light.position.z };
				track.Feed(LightKey(light.light), static_cast<Clock>(light.clock), a_lights.times[light.clock], position);
				if (light.contactPinned) {
					const float rest[3]{ light.contactRest.x, light.contactRest.y, light.contactRest.z };
					track.Feed(kRestKey | LightKey(light.light), static_cast<Clock>(light.clock), a_lights.times[light.clock], rest);
				}
			}
			for (const auto& actor : a_lights.actors) {
				const auto clock = actor.player ? Clock::Main : Clock::Lane;
				const float position[3]{ actor.position.x, actor.position.y, actor.position.z };
				track.Feed(kActorKey | actor.formID, clock, a_lights.times[static_cast<std::size_t>(clock)], position);
			}
			track.EndFeed();
		}
		return track.Enabled();
	}

	/** @brief a_key's position at the presentation time, or a_newest without a blend. */
	RE::NiPoint3 BlendedPosition(std::uint64_t a_key, const RE::NiPoint3& a_newest)
	{
		float position[3];
		if (!LightLimitTrack().Evaluate(a_key, position))
			return a_newest;
		return { position[0], position[1], position[2] };
	}
}

void LightLimitFix::UpdateLights()
{
	const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
	if (!prepared.valid || !prepared.pointLights)
		return;
	const bool blendLights = SyncLightTrack(*prepared.pointLights);
	lightFadeStart = prepared.pointLights->lightFadeStart;
	lightFadeEnd = prepared.pointLights->lightFadeEnd;
	// The shadow lights this render picked, whose channels are the render's. A light it did not pick has no shadow map.
	const auto* pickedSet = DCLF::Features::Shadows::Native::RenderSet();

	{
		auto eyePosition = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		eyePositionCached = { eyePosition.x, eyePosition.y, eyePosition.z };
		if (IsLocalShadowsEnabled())
			strictLightData.WorldEyePosition = float4{ eyePosition.x, eyePosition.y, eyePosition.z, 0.0f };
	}

	static eastl::vector<LightData> lightsData;
	lightsData.clear();
	lightsData.reserve(MAX_LIGHTS);
	contactLights.clear();

	// Process point lights

	nextRoomNodes.clear();

	// By index in lightsData. The rooms' bits are set below, once every room has its number.
	static eastl::vector<std::pair<uint32_t, RE::NiNode*>> lightRooms;
	static eastl::vector<RE::NiNode*> currentLightRooms;
	lightRooms.clear();

	auto addRoom = [&](RE::NiNode* node) {
		if (!node)
			return;
		nextRoomNodes.insert(eastl::make_pair(node, kNoRoomNumber));
		currentLightRooms.push_back(node);
	};

	auto addLight = [&](const CapturedLight& a_captured) {
		currentLightRooms.clear();
		auto light = a_captured.data;
		const RE::NiPoint3 position = blendLights ? BlendedPosition(LightKey(a_captured.light), a_captured.position) : a_captured.position;

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow, LightFlags::NoWater, LightFlags::ContactShadow);
		if (!a_captured.affectWater)
			light.lightFlags.set(LightFlags::NoWater);
		if (a_captured.shadowLight && !IsLocalShadowCacheActive()) {
			light.fade *= a_captured.lodDimmer;
		} else if (a_captured.shadowLight || a_captured.lodFade) {
			// A shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights; use the light LOD fade instead.
			// A plain light's is written only in the game camera's frustum, so one that late look turns into view would keep a stale value.
			const float radius = a_captured.lightRadius;
			light.fade *= GetLightLODDimmer(position.GetSquaredDistance(eyePositionCached) - radius * radius);
		}

		auto& effects11 = globals::features::effects11;
		if (effects11.enableEffect)
			effects11.OverridePointLightColor(light.color);

		if (!a_captured.global) {
			// The BSMultiBoundRooms and BSPortals the light reaches
			for (auto* room : a_captured.rooms)
				addRoom(room);
			light.lightFlags.set(LightFlags::PortalStrict);
		}

		if (a_captured.shadowLight) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(a_captured.light);
			light.lightFlags.set(LightFlags::ShadowCaster);
			if (const auto* caster = FindCachedLocalShadow(shadowLight)) {
				light.localShadowIndex = static_cast<uint32_t>(caster->slice);
				light.lightFlags.set(LightFlags::LocalShadow);
				// Shadowless spots were dropped, so they fade in whole; other casters fade in their shadow instead.
				if (a_captured.frustum)
					light.fade *= GetLocalShadowFadeIn(*caster, localShadowFrame);
			} else if (const auto* kept = pickedSet ? pickedSet->Find(shadowLight) : nullptr; kept && kept->maskIndex < SHADOW_MASK_CHANNEL_COUNT) {
				// Lights without a cached slice (cache off, full or not yet copied) read their channel of the shadow mask.
				light.shadowMaskIndex = kept->maskIndex;
				light.lightFlags.set(LightFlags::Shadow);
			}
			// Shadowless spots would light their whole radius, so drop them; with the cache, other casters render unshadowed.
			if (light.lightFlags.none(LightFlags::LocalShadow, LightFlags::Shadow) && (!IsLocalShadowCacheActive() || a_captured.frustum))
				return;
		}

		SetLightPosition(light, position);

		if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
			for (auto* room : currentLightRooms)
				lightRooms.push_back({ static_cast<uint32_t>(lightsData.size()), room });
			if (a_captured.contactRadius > 0.0f && lightsData.size() < MAX_LIGHTS) {
				light.lightFlags.set(LightFlags::ContactShadow);
				RE::NiPoint3 contact = position;
				if (a_captured.contactPinned)
					contact = blendLights ? BlendedPosition(kRestKey | LightKey(a_captured.light), a_captured.contactRest) : a_captured.contactRest;
				contact -= eyePositionCached;
				contactLights.push_back({ { contact.x, contact.y, contact.z }, a_captured.contactRadius,
					light.color.Dot({ 0.2126f, 0.7152f, 0.0722f }) * light.fade * a_captured.contactRestScale });
			}
			lightsData.push_back(light);
		}
	};

	for (const auto& captured : prepared.pointLights->lights)
		addLight(captured);
	// A room keeps its number while any light reaches it. DCLF's objects carry the number from its copy of this map, which reaches
	// their draws a few frames late: a renumbered room would gate them as another room until then. So a newly reached room takes the
	// next free number in a circle, which leaves the one a room just gave up for last. The shader's room flags hold 128 rooms: a room
	// past them has no number, and its objects are not gated (-1).
	{
		std::bitset<kRoomNumbers> taken;
		for (auto& [node, number] : nextRoomNodes)
			if (const auto kept = roomNodes.find(node); kept != roomNodes.end() && kept->second < kRoomNumbers) {
				number = kept->second;
				taken.set(number);
			}
		std::size_t tried = 0;
		for (auto& [node, number] : nextRoomNodes) {
			if (number != kNoRoomNumber)
				continue;
			while (tried < kRoomNumbers && taken.test(nextRoomNumber)) {
				nextRoomNumber = (nextRoomNumber + 1) % kRoomNumbers;
				++tried;
			}
			if (tried == kRoomNumbers)
				break;
			number = static_cast<uint8_t>(nextRoomNumber);
			taken.set(nextRoomNumber);
			nextRoomNumber = (nextRoomNumber + 1) % kRoomNumbers;
			++tried;
		}
		for (auto it = nextRoomNodes.begin(); it != nextRoomNodes.end();) {
			if (it->second == kNoRoomNumber)
				it = nextRoomNodes.erase(it);
			else
				++it;
		}
		for (const auto& [light, room] : lightRooms)
			if (const auto it = nextRoomNodes.find(room); it != nextRoomNodes.end())
				lightsData[light].roomFlags.SetBit(it->second, 1);
	}
	// The mapping often stands across thousands of frames. Only an actual mapping change invalidates DCLF's identity-to-index bindings.
	bool roomMapChanged = nextRoomNodes.size() != roomNodes.size();
	if (!roomMapChanged)
		for (const auto& [node, index] : nextRoomNodes)
			if (const auto it = roomNodes.find(node); it == roomNodes.end() || it->second != index) {
				roomMapChanged = true;
				break;
			}
	if (roomMapChanged) {
		roomNodes.swap(nextRoomNodes);
		++roomMapGeneration;
	}

	AddParticleLightsToBuffer(lightsData);
	const auto& flash = globals::features::physicalSky.cbData;
	if (flash.enabled && flash.lightningControl.w > 0.f && flash.lightningColorIntensity.w > 0.f) {
		for (uint32_t i = 0; i < 2 && lightsData.size() < MAX_LIGHTS; ++i) {
			const auto source = i == 0 ? flash.lightningPositionRadius : flash.lightningChannelEmitter;
			if (source.w <= 0.f)
				continue;
			LightData light{};
			const float luminance = (i == 0 ? flash.lightningPhotometry.x : flash.lightningPhotometry.y) * flash.lightningColorIntensity.w;
			if (luminance <= 0.f)
				continue;
			light.color = float3(flash.lightningColorIntensity.x, flash.lightningColorIntensity.y, flash.lightningColorIntensity.z) *
			              luminance;
			if (!globals::features::linearLighting.IsLinearLightingActive())
				light.color = float3{ Util::ColorSpace::LinearToGameGamma(light.color.x), Util::ColorSpace::LinearToGameGamma(light.color.y), Util::ColorSpace::LinearToGameGamma(light.color.z) };
			light.sizeBias = source.w * source.w;  // equivalent emitter radius squared, game units
			// Cull only below 0.1 lux; attenuation itself stays photometric.
			light.radius = source.w * std::sqrt(std::max(std::numbers::pi_v<float> * luminance / 0.1f - 1.f, 1.f));
			light.invRadius = 1.f / light.radius;
			light.lightFlags.set(LightFlags::PortalStrict, LightFlags::Lightning);
			SetLightPosition(light, { source.x, source.y, source.z });
			lightsData.push_back(light);
		}
	}

	lightCount = std::min((uint)lightsData.size(), MAX_LIGHTS);

	LightCulling::FrameInputs inputs{};
	inputs.lights = std::as_bytes(std::span(lightsData.data(), lightCount));
	inputs.lightCount = lightCount;
	inputs.lightsNear = Snapshot::Core().cameraNear;
	inputs.lightsFar = Snapshot::Core().cameraFar;
	LightCulling::Get().SetFrame(inputs);
}

namespace
{
	std::optional<std::string> GetLowercaseStem(const char* a_path)
	{
		std::filesystem::path p(a_path);
		auto stem = p.stem().string();
		if (stem.empty())
			return std::nullopt;
		std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return stem;
	}
}

void LightLimitFix::ParticleLightConfigStore::Load()
{
	configs.clear();

	configs["default"] = ParticleLightConfig{};
	logger::info("[LLF] Particle lights config conflict policy: first-win");

	if (std::filesystem::exists("Data\\ParticleLights")) {
		logger::info("[LLF] Loading particle lights configs");

		auto iniFiles = clib_util::distribution::get_configs("Data\\ParticleLights", "", ".ini");
		std::sort(iniFiles.begin(), iniFiles.end());

		if (iniFiles.empty()) {
			logger::warn("[LLF] No .ini files in Data\\ParticleLights");
			return;
		}

		logger::info("[LLF] {} matching inis found", iniFiles.size());

		for (auto& path : iniFiles) {
			logger::info("[LLF] loading ini: {}", path);

			CSimpleIniA ini;
			ini.SetUnicode();
			ini.SetMultiKey();

			if (const auto rc = ini.LoadFile(path.c_str()); rc < 0) {
				logger::error("\t\t[LLF] couldn't read INI");
				continue;
			}

			ParticleLightConfig data{};
			data.cull = ini.GetBoolValue("Light", "Cull", false);

			const auto filename = GetLowercaseStem(path.c_str());
			if (!filename)
				continue;

			if (configs.contains(*filename)) {
				logger::warn("[LLF] Duplicate config '{}'; keeping first, ignoring {}", *filename, path);
				continue;
			}

			logger::debug("[LLF] Inserting {}", *filename);
			configs.emplace(*filename, data);
		}
	}
}

const LightLimitFix::ParticleLightConfig* LightLimitFix::ParticleLightConfigStore::Find(std::string_view a_texturePath) const
{
	if (const auto folder = a_texturePath.find_last_of("\\/"); folder != std::string_view::npos)
		a_texturePath.remove_prefix(folder + 1);
	// A leading dot starts a name, as in std::filesystem's stem.
	if (const auto dot = a_texturePath.find_last_of('.'); dot != std::string_view::npos && dot != 0)
		a_texturePath = a_texturePath.substr(0, dot);
	if (a_texturePath.empty())
		return nullptr;
	std::string stem(a_texturePath);
	std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	const auto it = configs.find(stem);
	return it != configs.end() ? &it->second : nullptr;
}

void LightLimitFix::AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData)
{
	namespace Clocks = Snapshot::PresentationClock;
	particleLightCount = 0;
	if (!settings.EnableParticleLights.Adopted())
		return;
	const auto block = LLFSprites::Newest();
	if (!block)
		return;

	// Blended to the presentation time like the scene's lights.
	static Snapshot::PresentationTrack track;
	const auto keyOf = [](const LLFSprites::Light& a_light) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_light.geometry)); };
	const auto& view = Snapshot::FrameCamera::View();
	if (track.Begin(block->id)) {
		for (const auto& light : block->lights)
			track.Feed(keyOf(light), static_cast<Clocks::Clock>(light.clock), block->times[light.clock], light.position);
		track.EndFeed();
	}

	DCLF::ShadowCameras::Planes planes{};
	if (view.valid) {
		RE::NiTransform world;
		world.rotate = view.rotation;
		world.translate = view.position;
		world.scale = 1.0f;
		DCLF::ShadowCameras::FrustumPlanes(view.frustum, world, planes);
	}

	const auto& linearLighting = globals::features::linearLighting;
	const bool linear = linearLighting.IsLinearLightingActive();
	auto& effects11 = globals::features::effects11;

	for (const auto& sprite : block->lights) {
		if (a_lightsData.size() >= MAX_LIGHTS)
			break;

		std::array<float, 3> place = sprite.position;
		if (std::array<float, 3> drawn{}; track.Evaluate(keyOf(sprite), drawn))
			place = drawn;

		ResolvedParticleLight pl;
		pl.radius = sprite.radius;
		if (sprite.turn && view.valid) {
			const auto turned = LLFSprites::Turned(sprite.turn, place, view.rotation, view.position);
			place = { turned[0], turned[1], turned[2] };
			pl.radius = turned[3];
		}
		pl.position = { place[0], place[1], place[2] };

		// A light out of view would take the place of one in it.
		const float centre[3]{ place[0], place[1], place[2] };
		if (planes.mask && !DCLF::ShadowCameras::SphereInside(centre, pl.radius * 0.5f, planes))
			continue;

		auto tint = linear ? sprite.tint.linear : sprite.tint.encoded;
		if (linear && sprite.tint.tinted && linearLighting.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(tint.data());
		const auto base = linearLighting.SRGBToWorking(RE::NiColor{ sprite.baseColour[0], sprite.baseColour[1], sprite.baseColour[2] });
		const auto emittance = linearLighting.SRGBToWorking(RE::NiColor{ sprite.emittance[0], sprite.emittance[1], sprite.emittance[2] });
		pl.color = {
			tint[0] * base.red * sprite.baseScale * emittance.red,
			tint[1] * base.green * sprite.baseScale * emittance.green,
			tint[2] * base.blue * sprite.baseScale * emittance.blue,
			sprite.tint.alpha
		};

		LightData light{};
		constexpr float invPI = 1.f / std::numbers::pi_v<float>;
		light.color.x = pl.color.red;
		light.color.y = pl.color.green;
		light.color.z = pl.color.blue;

		if (effects11.enableEffect)
			effects11.OverridePointLightColor(light.color);

		light.color *= invPI * pl.color.alpha;

		light.radius = pl.radius * 0.5f;

		light.lightFlags.set(LightFlags::Simple);
		SetLightPosition(light, pl.position);

		float distance = (light.positionWS.data.x * light.positionWS.data.x) +
		                 (light.positionWS.data.y * light.positionWS.data.y) +
		                 (light.positionWS.data.z * light.positionWS.data.z) -
		                 (light.radius * light.radius);

		light.fade = GetLightLODDimmer(distance);
		if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
			light.invRadius = 1.f / light.radius;
			a_lightsData.push_back(light);
			particleLightCount++;
		}
	}
}

namespace
{
	/**
	 * @brief How to look a_light's first map up. Its projection takes world positions. The radius is the one the maps were drawn with: a
	 * paraboloid map stores distance / radius, and a flickering light's radius changes every frame by far more than the shadow bias.
	 */
	LightLimitFix::LocalShadowData LookupOf(const DCLF::Features::Shadows::Native::ShadowLight& a_light, float a_biasScale)
	{
		using DCLF::Features::Shadows::Native::LightKind;
		const auto& transform = a_light.descriptors[0].lightTransform;
		LightLimitFix::LocalShadowData data{};
		static_assert(sizeof(data.ShadowProj) == sizeof(transform));
		std::memcpy(&data.ShadowProj, transform.data(), sizeof(transform));
		const uint32_t type = a_light.kind != LightKind::Parabolic ? LightLimitFix::LOCAL_SHADOW_TYPE_SPOT :
		                      a_light.maps == 2                    ? LightLimitFix::LOCAL_SHADOW_TYPE_OMNI :
		                                                             LightLimitFix::LOCAL_SHADOW_TYPE_HEMISPHERE;
		const bool falloff = a_light.kind == LightKind::Frustum && std::isfinite(a_light.spotFalloff) && a_light.spotFalloff > 0.0f;
		data.Params = float4{ static_cast<float>(type), a_light.hasNiLight ? a_light.radius : 0.0f, a_light.biasScale * LightLimitFix::LOCAL_SHADOW_DEPTH_BIAS * a_biasScale, 1.0f };
		data.Params2 = float4{ falloff ? a_light.spotFalloff : LightLimitFix::LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF, 0.0f, 0.0f, 0.0f };
		return data;
	}

	/** @brief Makes a lookup's projection take positions relative to a_eye. */
	void PlaceAt(const float4& a_eye, LightLimitFix::LocalShadowData& a_data)
	{
		const float4x4 absolute = a_data.ShadowProj;
		for (int column = 0; column < 4; column++)
			a_data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(a_eye.x) * absolute.m[0][column] + static_cast<double>(a_eye.y) * absolute.m[1][column] + static_cast<double>(a_eye.z) * absolute.m[2][column] + static_cast<double>(absolute.m[3][column]));
		a_data.Origin = float4{ a_eye.x, a_eye.y, a_eye.z, 0.0f };
	}
}

float LightLimitFix::GetLightLODDimmer(float a_distanceSquared) const
{
	if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
		return 1.0f;
	return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindLocalShadowCaster(RE::BSShadowLight* a_light)
{
	if (auto it = localShadowCasterLookup.find(a_light); it != localShadowCasterLookup.end() && it->second < localShadowCasters.size())
		return &localShadowCasters[it->second];
	return nullptr;
}

const LightLimitFix::LocalShadowCaster* LightLimitFix::FindCachedLocalShadow(RE::BSShadowLight* a_light)
{
	const auto* caster = IsLocalShadowCacheActive() ? FindLocalShadowCaster(a_light) : nullptr;
	return caster && caster->slice >= 0 && caster->lastRenderedFrame != 0 ? caster : nullptr;
}

bool LightLimitFix::LitFromLocalShadowCache(const RE::BSShadowLight* a_light)
{
	return !settings.EnableLightsVisualisation && FindCachedLocalShadow(const_cast<RE::BSShadowLight*>(a_light)) != nullptr;
}

bool LightLimitFix::TrackLocalShadowCasters()
{
	if (!loaded || !localShadowsAtStartup)
		return false;

	FollowLocalShadowGraph();
	if (!IsLocalShadowCacheActive())
		return false;

	const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
	if (!prepared.valid || !prepared.pointLights || !prepared.pointLights->casterInputs)
		return false;
	// Where the lights and actors are drawn, so the caster selection follows the drawn scene.
	const bool blendInputs = SyncLightTrack(*prepared.pointLights);
	const bool stepped = Snapshot::Advanced(localShadowActorTick);
	if (stepped) {
		localShadowStep++;
		localShadowStepSeconds = std::clamp(Snapshot::GameStep(), 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME);
	}
	const auto& view = Snapshot::FrameCamera::View();
	const auto* camera = view.valid ? &view : nullptr;

	ZoneScoped;

	localShadowFrame++;
	const uint32_t frame = localShadowFrame;

	if (frame == 1) {
		auto eyePosition = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		localShadowCameraPosition = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	localShadowActors.clear();
	localShadowActorHistoryNext.clear();
	for (const auto& actor : prepared.pointLights->actors) {
		// The speed is the captured positions' (a step's travel); the place is where the body is drawn.
		float speed = 0.0f;
		if (auto it = localShadowActorHistory.find(actor.formID); it != localShadowActorHistory.end())
			speed = stepped ? std::min(it->second.position.GetDistance(actor.position), LOCAL_SHADOW_ACTOR_MAX_SPEED) : it->second.speed;
		localShadowActorHistoryNext.insert_or_assign(actor.formID, LocalShadowActorStep{ actor.position, speed });
		if (actor.dead && speed < LOCAL_SHADOW_ACTOR_REST_SPEED)
			continue;
		localShadowActors.push_back({ blendInputs ? BlendedPosition(kActorKey | actor.formID, actor.position) : actor.position, speed });
	}
	std::swap(localShadowActorHistory, localShadowActorHistoryNext);

	RE::NiFrustumPlanes viewFrustum{};
	if (camera) {
		RE::NiTransform cameraWorld;
		cameraWorld.rotate = camera->rotation;
		cameraWorld.translate = camera->position;
		cameraWorld.scale = 1.0f;
		Util::ComputeFrustumPlanes(viewFrustum, camera->frustum, cameraWorld);
		localShadowCameraPosition = camera->position;
	}

	for (const auto& entry : prepared.pointLights->shadowLights) {
		auto* light = entry.light;
		auto* niLight = entry.niLight;

		LocalShadowCaster* caster = FindLocalShadowCaster(light);
		if (!caster) {
			localShadowCasterLookup[light] = static_cast<uint32_t>(localShadowCasters.size());
			caster = &localShadowCasters.emplace_back();
			caster->light = light;
		}

		// A pinned shadow stays at the light's rest position; the light's own key holds its flicker.
		const RE::NiPoint3 origin = blendInputs && !entry.pinned ? BlendedPosition(LightKey(light), entry.position) : entry.position;
		const float teleportDistance = std::max(LOCAL_SHADOW_TELEPORT_DISTANCE, entry.radius * LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION);
		const bool teleported = caster->lastRenderedFrame != 0 &&
		                        caster->renderedPosition.GetSquaredDistance(origin) > teleportDistance * teleportDistance;
		if (caster->niLight != niLight || teleported) {
			const int32_t slice = caster->slice;
			*caster = LocalShadowCaster{};
			caster->light = light;
			caster->slice = slice;
		}
		caster->niLight = niLight;

		caster->lastSeenFrame = frame;
		caster->position = origin;
		caster->rotation = entry.rotation;
		caster->radius = entry.radius;
		caster->hidden = entry.hidden;
		if (!camera || Util::IsSphereInFrustum(viewFrustum, caster->position, caster->radius))
			caster->lastOnScreenFrame = frame;

		caster->dynamic = false;
		caster->actorImportance = 0.0f;
		caster->actorSpeed = 0.0f;
		const float radiusSquared = std::max(caster->radius * caster->radius, 1.0f);
		const float actorRange = caster->radius + LOCAL_SHADOW_ACTOR_EXTENT;
		const float actorRangeSquared = actorRange * actorRange;
		for (const auto& actor : localShadowActors) {
			const float distanceSquared = actor.position.GetSquaredDistance(caster->position);
			if (distanceSquared >= actorRangeSquared)
				continue;
			caster->dynamic = true;
			caster->actorSpeed = std::max(caster->actorSpeed, actor.speed);
			const float falloff = std::clamp(1.0f - distanceSquared / radiusSquared, 0.0f, 1.0f);
			const float proximity = LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE / std::max(actor.position.GetDistance(localShadowCameraPosition), LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE);
			caster->actorImportance = std::max(caster->actorImportance, std::lerp(LOCAL_SHADOW_ACTOR_EDGE_WEIGHT, 1.0f, falloff) * proximity);
		}
	}

	for (size_t i = 0; i < localShadowCasters.size();) {
		auto& caster = localShadowCasters[i];
		if (caster.lastSeenFrame == frame) {
			i++;
			continue;
		}
		if (caster.slice >= 0 && static_cast<size_t>(caster.slice) < localShadowSliceOwner.size())
			localShadowSliceOwner[caster.slice] = nullptr;
		localShadowCasterLookup.erase(caster.light);
		if (i + 1 < localShadowCasters.size()) {
			caster = std::move(localShadowCasters.back());
			localShadowCasterLookup[caster.light] = static_cast<uint32_t>(i);
		}
		localShadowCasters.pop_back();
	}

	localShadowStatTracked = static_cast<uint32_t>(localShadowCasters.size());
	return true;
}

bool LightLimitFix::ScoreLocalShadowCasters(eastl::vector<uint32_t>& a_order)
{
	const uint32_t frame = localShadowFrame;

	const bool limitAdmission = !localShadowSliceOwner.empty();
	size_t admissionBudget = 0;
	bool hasFreeSlice = false;
	for (auto owner : localShadowSliceOwner) {
		auto* ownerCaster = owner ? FindLocalShadowCaster(owner) : nullptr;
		hasFreeSlice |= !ownerCaster;
		if (IsLocalShadowSliceReclaimable(ownerCaster, frame))
			admissionBudget++;
	}

	auto byScore = [&](uint32_t a_lhs, uint32_t a_rhs) {
		return localShadowCasters[a_lhs].score > localShadowCasters[a_rhs].score;
	};

	auto& order = a_order;
	static eastl::vector<uint32_t> newcomers;
	order.clear();
	newcomers.clear();
	for (uint32_t i = 0; i < localShadowCasters.size(); i++) {
		auto& caster = localShadowCasters[i];
		caster.score = -1.0f;
		caster.importance = caster.radius / std::max(caster.position.GetDistance(localShadowCameraPosition), caster.radius);
		if (caster.hidden || caster.radius <= 0.0f)
			continue;
		if (!IsLocalShadowCasterInView(caster, frame))
			continue;

		const bool everRendered = caster.slice >= 0 && caster.lastRenderedFrame != 0;
		const bool onScreen = IsLocalShadowCasterOnScreen(caster, frame);
		// Off-screen casters only pre-warm free slices; cached ones refresh once they are back on screen.
		if (!onScreen && (everRendered || !hasFreeSlice))
			continue;
		const float staleness = everRendered ? static_cast<float>(frame - caster.lastRenderedFrame) : 0.0f;
		const float importance = caster.importance;
		const float moveThreshold = std::max(LOCAL_SHADOW_MOVE_THRESHOLD, caster.radius * LOCAL_SHADOW_MOVE_RADIUS_FRACTION);
		float axisDelta = 0.0f;
		for (uint32_t row = 0; row < 3; row++)
			for (uint32_t column = 0; column < 3; column++)
				axisDelta = std::max(axisDelta, std::abs(caster.rotation.entry[row][column] - caster.renderedRotation.entry[row][column]));
		const bool moved = everRendered &&
		                   (caster.position.GetSquaredDistance(caster.renderedPosition) > moveThreshold * moveThreshold ||
							   caster.radius * axisDelta > moveThreshold);

		if (!everRendered) {
			caster.score = (onScreen ? LOCAL_SHADOW_NEWCOMER_SCORE : 0.0f) + importance;
			newcomers.push_back(i);
			continue;
		}
		if (moved) {
			caster.score = LOCAL_SHADOW_MOVED_SCORE + importance;
		} else if (caster.dynamic) {
			const float sticky = staleness <= 1.0f ? LOCAL_SHADOW_ACTOR_STICKY_BONUS : 0.0f;
			caster.score = LOCAL_SHADOW_ACTOR_SCORE + caster.actorImportance * (1.0f + LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT * staleness + sticky);
		} else {
			const float urgency = LOCAL_SHADOW_AGE_URGENCY * staleness * (LOCAL_SHADOW_STATIC_IMPORTANCE_BASE + importance);
			caster.score = LOCAL_SHADOW_ACTOR_SCORE * urgency / (urgency + LOCAL_SHADOW_ACTOR_SCORE);
		}
		order.push_back(i);
	}

	if (limitAdmission && newcomers.size() > admissionBudget) {
		std::sort(newcomers.begin(), newcomers.end(), byScore);
		const bool staticOwner = std::any_of(localShadowSliceOwner.begin(), localShadowSliceOwner.end(), [&](RE::BSShadowLight* a_owner) {
			auto* ownerCaster = a_owner ? FindLocalShadowCaster(a_owner) : nullptr;
			return ownerCaster && !ownerCaster->dynamic;
		});
		auto preempt = std::find_if(newcomers.begin() + admissionBudget, newcomers.end(), [&](uint32_t a_index) {
			return localShadowCasters[a_index].dynamic && IsLocalShadowCasterOnScreen(localShadowCasters[a_index], frame);
		});
		const bool canPreempt = staticOwner && preempt != newcomers.end();
		if (canPreempt)
			std::swap(newcomers[admissionBudget], *preempt);
		newcomers.resize(admissionBudget + (canPreempt ? 1 : 0));
	}
	order.insert(order.end(), newcomers.begin(), newcomers.end());

	return !limitAdmission || admissionBudget > 0;
}

size_t LightLimitFix::PickLocalShadowCasters(eastl::vector<uint32_t>& a_order, size_t a_capacity)
{
	auto byScore = [&](uint32_t a_lhs, uint32_t a_rhs) {
		return localShadowCasters[a_lhs].score > localShadowCasters[a_rhs].score;
	};
	const uint32_t frame = localShadowFrame;
	auto& order = a_order;
	const size_t allowedCount = std::min<size_t>(order.size(), a_capacity);
	std::partial_sort(order.begin(), order.begin() + allowedCount, order.end(), byScore);

	if (allowedCount > 1 && order.size() > allowedCount) {
		bool staticAllowed = false;
		for (size_t i = 0; i < allowedCount && !staticAllowed; i++)
			staticAllowed = localShadowCasters[order[i]].score < LOCAL_SHADOW_ACTOR_SCORE;

		auto& lastAllowed = localShadowCasters[order[allowedCount - 1]];
		if (!staticAllowed && lastAllowed.score < LOCAL_SHADOW_MOVED_SCORE) {
			size_t best = order.size();
			uint32_t bestStaleness = LOCAL_SHADOW_STATIC_STARVE_FRAMES - 1;
			for (size_t i = allowedCount; i < order.size(); i++) {
				const auto& caster = localShadowCasters[order[i]];
				if (caster.score >= LOCAL_SHADOW_ACTOR_SCORE || caster.lastRenderedFrame == 0)
					continue;
				const uint32_t staleness = frame - caster.lastRenderedFrame;
				if (staleness > bestStaleness) {
					bestStaleness = staleness;
					best = i;
				}
			}
			if (best != order.size())
				std::swap(order[allowedCount - 1], order[best]);
		}
	}
	return allowedCount;
}

void LightLimitFix::NoteStarvedLocalShadowCasters(bool a_admissionOpen)
{
	const uint32_t frame = localShadowFrame;
	for (auto& caster : localShadowCasters) {
		// A light in range, on screen, with no cached map while the cache could take it.
		const bool starved = a_admissionOpen && caster.lastOnScreenFrame == frame && IsLocalShadowCasterInView(caster, frame) && !caster.hidden &&
		                     caster.radius > 0.0f && caster.lastRenderedFrame == 0;
		if (!starved) {
			caster.starvedSince = 0;
			continue;
		}
		if (caster.starvedSince == 0)
			caster.starvedSince = frame;
		if (frame - caster.starvedSince < LOCAL_SHADOW_STARVED_FRAMES || caster.starvedLogged)
			continue;
		caster.starvedLogged = true;
		logger::warn("[LLF] Local shadow light {} at ({:.0f}, {:.0f}, {:.0f}), radius {:.0f}, on screen for {} frames without a cached map",
			static_cast<const void*>(caster.light), caster.position.x, caster.position.y, caster.position.z, caster.radius, frame - caster.starvedSince);
	}
}

bool LightLimitFix::PickDCLFLocalShadowLights(std::span<const RE::BSShadowLight* const> a_candidates, std::span<const RE::BSShadowLight* const> a_required,
	std::span<const RE::BSShadowLight* const> a_refused, uint32_t a_room, std::vector<const RE::BSShadowLight*>& a_out)
{
	a_out.clear();
	if (!TrackLocalShadowCasters())
		return false;
	localShadowTrackedForPick = true;
	const uint32_t frame = localShadowFrame;

	// A light whose sphere is on screen counts as in range unless the game half refused it.
	for (auto* light : a_refused)
		if (auto* caster = FindLocalShadowCaster(const_cast<RE::BSShadowLight*>(light)))
			caster->refusedFrame = frame;
	for (auto& caster : localShadowCasters)
		if (caster.lastOnScreenFrame == frame && caster.refusedFrame != frame)
			caster.lastEligibleFrame = frame;

	static eastl::vector<uint32_t> order;
	NoteStarvedLocalShadowCasters(ScoreLocalShadowCasters(order));

	a_out.assign(a_required.begin(), a_required.begin() + std::min<size_t>(a_required.size(), a_room));
	eastl::erase_if(order, [&](uint32_t a_index) {
		const RE::BSShadowLight* light = localShadowCasters[a_index].light;
		return std::ranges::find(a_candidates, light) == a_candidates.end() || std::ranges::find(a_required, light) != a_required.end();
	});
	const size_t allowedCount = PickLocalShadowCasters(order, a_room - a_out.size());
	for (size_t i = 0; i < allowedCount; i++)
		a_out.push_back(localShadowCasters[order[i]].light);
	return true;
}

void LightLimitFix::PublishLocalShadowRotation()
{
	std::shared_ptr<std::vector<const RE::BSShadowLight*>> rotation;
	if (IsLocalShadowCacheActive()) {
		// The order the next pick would take, picked the same way, so a static light starved of renders stays among the game half's
		// candidates and the render's pick can swap it in.
		static eastl::vector<uint32_t> order;
		ScoreLocalShadowCasters(order);
		const size_t lead = PickLocalShadowCasters(order, LocalShadowCandidates::kMax - 1);
		std::stable_sort(order.begin() + lead, order.end(), [&](uint32_t a_lhs, uint32_t a_rhs) {
			return localShadowCasters[a_lhs].score > localShadowCasters[a_rhs].score;
		});
		rotation = std::make_shared<std::vector<const RE::BSShadowLight*>>();
		rotation->reserve(order.size());
		for (auto index : order)
			rotation->push_back(localShadowCasters[index].light);
	}
	localShadowRotation.Publish(std::move(rotation));
}

float LightLimitFix::GetFlickerAmplitude(RE::NiLight* a_niLight)
{
	const auto* runtimeData = LLFCommon::RuntimeLightDataExt::Get(a_niLight);
	if (runtimeData->flags.none(LightFlags::Initialised) || !runtimeData->lighFormId)
		return 0.0f;
	const auto* ligh = RE::TESForm::LookupByID<RE::TESObjectLIGH>(runtimeData->lighFormId);
	// The game never moves a kFlickerSlow light.
	if (!ligh || !ligh->data.flags.any(RE::TES_LIGHT_FLAGS::kFlicker, RE::TES_LIGHT_FLAGS::kPulse, RE::TES_LIGHT_FLAGS::kPulseSlow))
		return 0.0f;
	const float amplitude = std::abs(ligh->data.flickerMovementAmplitude);
	return std::isfinite(amplitude) ? amplitude : 0.0f;
}

float LightLimitFix::GetFlickerRestScale(const RE::NiLight* a_niLight, float a_fade)
{
	static constexpr float kSeconds = 2.0f;  // Well above the period of a candle's flicker
	auto [it, isNew] = contactLightFades.try_emplace(a_niLight, AverageFade{ a_fade, true });
	auto& average = it->second;
	average.seen = true;
	// Far from the average the light was switched or replaced, not flickering.
	if (isNew || !(a_fade > 0.5f * average.fade && a_fade < 2.0f * average.fade))
		average.fade = a_fade;
	else
		average.fade += (a_fade - average.fade) * std::clamp(CS_ENGINE_READ(Timer, Simulation::FrameSeconds()) / kSeconds, 0.0f, 1.0f);
	return a_fade > 0.0f ? average.fade / a_fade : 1.0f;
}

bool LightLimitFix::GetShadowRestPosition(RE::NiLight& a_niLight, RE::NiPoint3& a_position)
{
	if (!a_niLight.parent)
		return false;
	const float amplitude = GetFlickerAmplitude(&a_niLight);
	if (!(amplitude > 0.0f))
		return false;
	const auto& parentWorld = a_niLight.parent->world;
	// A light further from its parent than its flicker reaches was placed there, so the parent is not its rest position.
	const float reach = amplitude * LOCAL_SHADOW_FLICKER_REACH * parentWorld.scale + 1.0f;
	if (parentWorld.translate.GetSquaredDistance(a_niLight.world.translate) > reach * reach)
		return false;
	a_position = parentWorld.translate;
	return true;
}

void LightLimitFix::FollowLocalShadowGraph()
{
	if (LocalShadowsPasses::Get().TakeLostCopies())
		for (auto& caster : localShadowCasters) {
			if (caster.slice < 0 || caster.lastRenderedFrame != localShadowCopyFrame)
				continue;
			// The slot holds an older map, which the caster's new lookup does not fit.
			if (static_cast<size_t>(caster.slice) < localShadowSliceOwner.size())
				localShadowSliceOwner[caster.slice] = nullptr;
			caster.slice = -1;
			caster.lastRenderedFrame = 0;
		}
	const auto shape = LocalShadowsPasses::Get().Adopted();
	if (shape == localShadowShape)
		return;
	localShadowShape = shape;
	localShadowCacheActive.store(static_cast<bool>(shape), std::memory_order_relaxed);
	localShadowSliceOwner.assign(shape.slots, nullptr);
	for (auto& caster : localShadowCasters) {
		caster.slice = -1;
		caster.lastRenderedFrame = 0;
	}
	if (shape.slots)
		logger::info("[LLF] Local shadow cache: {} slots at {}x{} ({}), engine shadow maps {}x{} ({} slices), render graph copy, from the adopted frame revision",
			shape.slots, shape.resolution, shape.resolution, shape.format == DXGI_FORMAT_R16_UNORM ? "R16_UNORM" : "R32_FLOAT", shape.engineResolution, shape.engineResolution, shape.engineSlices);
	else
		logger::info("[LLF] Local shadow cache: off in the adopted frame revision");
}

bool LightLimitFix::IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame)
{
	return a_caster.lastEligibleFrame != 0 && a_frame - a_caster.lastEligibleFrame <= LOCAL_SHADOW_CAMERA_HOLD_FRAMES;
}

bool LightLimitFix::IsLocalShadowSliceReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame)
{
	if (!a_owner || a_owner->lastRenderedFrame == 0 || !IsLocalShadowCasterOnScreen(*a_owner, a_frame))
		return true;
	if (a_frame - a_owner->lastRenderedFrame < LOCAL_SHADOW_EVICT_AGE)
		return false;
	return !IsLocalShadowCasterInView(*a_owner, a_frame) || a_owner->hidden || a_owner->radius <= 0.0f;
}

int32_t LightLimitFix::AcquireLocalShadowSlice(RE::BSShadowLight* a_light, uint32_t a_frame)
{
	int32_t evictSlice = -1;
	uint32_t evictFrame = UINT32_MAX;
	for (size_t slice = 0; slice < localShadowSliceOwner.size(); slice++) {
		auto owner = localShadowSliceOwner[slice];
		auto* ownerCaster = owner ? FindLocalShadowCaster(owner) : nullptr;
		if (!ownerCaster) {
			localShadowSliceOwner[slice] = a_light;
			return static_cast<int32_t>(slice);
		}
		if (!IsLocalShadowSliceReclaimable(ownerCaster, a_frame))
			continue;
		if (ownerCaster->lastRenderedFrame < evictFrame) {
			evictFrame = ownerCaster->lastRenderedFrame;
			evictSlice = static_cast<int32_t>(slice);
		}
	}

	auto* acquirer = FindLocalShadowCaster(a_light);
	if (acquirer && !IsLocalShadowCasterOnScreen(*acquirer, a_frame))
		return -1;
	if (evictSlice < 0 && acquirer && acquirer->dynamic) {
		bool victimInView = true;
		float victimImportance = FLT_MAX;
		for (size_t slice = 0; slice < localShadowSliceOwner.size(); slice++) {
			auto* ownerCaster = FindLocalShadowCaster(localShadowSliceOwner[slice]);
			if (!ownerCaster || ownerCaster->dynamic || ownerCaster->lastRenderedFrame == a_frame)
				continue;
			const bool inView = IsLocalShadowCasterInView(*ownerCaster, a_frame);
			if (evictSlice < 0 || (victimInView && !inView) || (inView == victimInView && ownerCaster->importance < victimImportance)) {
				evictSlice = static_cast<int32_t>(slice);
				victimInView = inView;
				victimImportance = ownerCaster->importance;
			}
		}
	}

	if (evictSlice < 0)
		return -1;

	if (auto* evicted = FindLocalShadowCaster(localShadowSliceOwner[evictSlice])) {
		evicted->slice = -1;
		evicted->lastRenderedFrame = 0;
	}
	localShadowSliceOwner[evictSlice] = a_light;
	return evictSlice;
}

namespace
{
	Diagnostics::Capture::Rows localShadowRows{ "lights/local-shadows.csv", "render_frame,light,type,outcome,engine_slice,cache_slice,map_radius,depth_bias",
		"  Light Limit Fix's local shadow cache: per frame, every local light whose shadow map was drawn, and whether the map was copied or the\n"
		"  cache had no slot. map_radius is the radius the map was drawn with, which its lookup divides by." };
}

void LightLimitFix::CopyLocalShadowMaps()
{
	localShadowStatRendered = 0;
	localShadowStatCached = 0;

	const auto* lightSet = DCLF::Features::Shadows::Native::RenderSet();
	if (!lightSet)
		return;

	FollowLocalShadowGraph();
	if (!localShadowShape)
		return;
	std::array<LocalShadowsPasses::Copy, LocalShadowsPasses::kMaxCopies> copies{};

	const uint32_t frame = localShadowFrame;
	const uint32_t scale = localShadowShape.engineResolution / localShadowShape.resolution;
	assert(std::has_single_bit(scale));

	const std::uint64_t renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;

	for (const auto& light : lightSet->lights) {
		if (!DCLF::Features::Shadows::Native::DrewLocalMap(light))
			continue;
		auto* key = const_cast<RE::BSShadowLight*>(light.light);
		auto* caster = FindLocalShadowCaster(key);
		// A light the scene node no longer lists has no caster to cache.
		if (!caster)
			continue;
		caster->lastEligibleFrame = frame;
		const auto lookup = LookupOf(light, static_cast<float>(scale));
		if (caster->slice < 0)
			caster->slice = AcquireLocalShadowSlice(key, frame);
		const bool copied = caster->slice >= 0;
		if (localShadowRows.Active()) {
			static constexpr std::array kTypes{ "spot", "hemisphere", "omni" };
			localShadowRows.Add(fmt::format("{},{},{},{},{},{},{:.2f},{:.6f}", renderFrame, fmt::ptr(key), kTypes[static_cast<size_t>(lookup.Params.x)],
				copied ? "copied" : "no cache slot", light.descriptors[0].slice, caster->slice, lookup.Params.y, lookup.Params.z));
		}
		if (!copied)
			continue;
		// The pick gave each light an engine slice of its own.
		copies[localShadowStatRendered++] = { light.descriptors[0].slice, static_cast<uint32_t>(caster->slice) };
		caster->lookup = lookup;
		if (caster->lastRenderedFrame != 0)
			caster->intervalEma += LOCAL_SHADOW_INTERVAL_EMA_WEIGHT * (std::min(static_cast<float>(localShadowStep - caster->lastRenderedStep), LOCAL_SHADOW_INTERVAL_EMA_MAX) - caster->intervalEma);
		else
			caster->shadowReadyFrame = frame;
		caster->lastRenderedFrame = frame;
		caster->lastRenderedStep = localShadowStep;
		caster->renderedPosition = caster->position;
		caster->renderedRotation = caster->rotation;
	}

	const auto& eye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	// Unwritten slots are zero; no light flagged LocalShadow points at them.
	localShadowFrameData.assign(localShadowShape.slots, LocalShadowData{});
	for (auto& caster : localShadowCasters) {
		if (caster.slice < 0 || caster.lastRenderedFrame == 0 || static_cast<uint32_t>(caster.slice) >= localShadowShape.slots)
			continue;
		LocalShadowData data = caster.lookup;
		PlaceAt(eye, data);
		if (static_cast<uint32_t>(data.Params.x) != LOCAL_SHADOW_TYPE_SPOT)
			data.Params.w = GetLocalShadowFadeIn(caster, frame);
		if (caster.dynamic) {
			const float expectedInterval = std::max(caster.intervalEma, static_cast<float>(localShadowStep - caster.lastRenderedStep) + 1.0f);
			data.Params2.y = std::min((expectedInterval - 1.0f) * (caster.actorSpeed + LOCAL_SHADOW_ANIMATION_SPEED * localShadowStepSeconds), LOCAL_SHADOW_MAX_SLACK);
		}
		localShadowFrameData[caster.slice] = data;
		localShadowStatCached++;
	}

	localShadowCopyFrame = frame;
	LocalShadowsPasses::Get().SetFrame({ copies.data(), localShadowStatRendered }, std::as_bytes(std::span(localShadowFrameData.data(), localShadowFrameData.size())));
}

std::array<LightLimitFix::LocalShadowData, LightLimitFix::SHADOW_MASK_CHANNEL_COUNT> LightLimitFix::DrawnShadowLights()
{
	std::array<LocalShadowData, SHADOW_MASK_CHANNEL_COUNT> shadows{};
	const auto* lightSet = DCLF::Features::Shadows::Native::RenderSet();
	if (!lightSet)
		return shadows;
	const auto engine = RenderGraph::Frame::Revision::Adopted().Get(RenderGraph::Frame::Vars::EngineShadowMap());
	const float texel = 1.0f / static_cast<float>(std::max(engine.size.width, 1u));
	const auto& eye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	for (const auto& light : lightSet->lights) {
		if (light.maskIndex >= shadows.size() || !DCLF::Features::Shadows::Native::DrewLocalMap(light))
			continue;
		auto& data = shadows[light.maskIndex];
		data = LookupOf(light, 1.0f);
		data.Params2.z = static_cast<float>(light.descriptors[0].slice);
		data.Params2.w = texel;
		PlaceAt(eye, data);
	}
	return shadows;
}

void LightLimitFix::EarlyPrepass()
{
	if (!localShadowsAtStartup)
		return;

	ZoneScoped;
	// Without a pick this frame, the cache's frame starts here.
	if (!std::exchange(localShadowTrackedForPick, false) && TrackLocalShadowCasters()) {
		// A light whose sphere is on screen counts as in range.
		for (auto& caster : localShadowCasters)
			if (caster.lastOnScreenFrame == localShadowFrame)
				caster.lastEligibleFrame = localShadowFrame;
	}
	CopyLocalShadowMaps();
	PublishLocalShadowRotation();
}

#undef I18N_KEY_PREFIX
