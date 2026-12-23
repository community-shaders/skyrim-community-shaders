#include "LightLimitFix.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"
#include "StallProbe.h"
#include "Snapshot/Publication.h"
#include "RenderGraph/Native/RenderScene.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"

#include "CSEditor/EditorWindow.h"
#include "DrawcallLimitFix.h"
#include "Effects11.h"
#include "LightLimitFix/Common.h"
#include "LightLimitFix/LightAttach.h"
#include "LightLimitFix/LightLimitFixInternal.h"
#include "LightLimitFix/ORGLightCulling.h"
#include "LightLimitFix/ORGLocalShadows.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "ScreenSpaceShadows.h"
#include "Utils/ColorSpace.h"
#include <bitset>

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Shadercache.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/Logging.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

#include <bit>
#include <numbers>

#include "DrawcallLimitFix/Integrations/LightLimitFix/LocalShadowViews.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Publication.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/Switches.h"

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
	settings.EnableLocalShadows.Bind(CS::SettingRegistry::Declare("LightLimitFix.EnableLocalShadows"));
	settings.LocalShadowSlots.Bind(CS::SettingRegistry::Declare("LightLimitFix.LocalShadowSlots"));
	settings.LocalShadowResolution.Bind(CS::SettingRegistry::Declare("LightLimitFix.LocalShadowResolution"));
}

uint32_t LightLimitFix::LocalShadowSlotsFor(uint32_t a_setting)
{
	return std::clamp(a_setting, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS);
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

bool LightLimitFix::LocalShadowsFollowDCLF()
{
	// DCLF draws only on the render graph. CS_DCLF=0: DCLF installs nothing, so the engine still selects and draws the shadow lights.
	return ORGLocalShadows::On() && globals::features::drawcallLimitFix.loaded && DrawcallLimitFix::SwitchedOn();
}

void LightLimitFix::DrawLocalShadowSettings()
{
	ImGui::SeparatorText(T(TKEY("local_shadows"), "Local Light Shadows"));

	Util::Checkbox(T(TKEY("enable_local_shadows"), "(Experimental) Enable Local Light Shadows"), settings.EnableLocalShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_local_shadows_tooltip"),
							  "Keeps a cache of the shadow maps the game renders for shadow-casting lights and rotates which lights the game renders each frame.\n"
							  "More than four lights can cast shadows at once at the same rendering cost as vanilla. Lights with characters inside their radius are refreshed every frame, nearest to the camera first."));
	}

	if (LocalShadowsFollowDCLF())
		ImGui::TextDisabled("%s", T(TKEY("local_shadows_follow_dclf"), "Drawcall Limit Fix draws the shadow maps. The cache rotates which lights it draws each frame and keeps the maps of the lights it drew."));

	if (settings.EnableLocalShadows && !localShadowHooksInstalled)
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("local_shadows_restart_to_enable"), "Requires restart to enable Local Light Shadows."));

	if (settings.EnableLocalShadows) {
		const uint64_t slotsMegabytes = (settings.LocalShadowSlots.Get() * GetLocalShadowSlotBytes(localShadowCacheResolution, localShadowCacheFormat)) >> 20;
		const std::string slotsFormat = localShadowCacheResolution ? std::vformat(T(TKEY("local_shadow_slots_format"), "%d ({} MB)"), std::make_format_args(slotsMegabytes)) : "%d";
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
	ImGui::Checkbox(T(TKEY("enable_particle_lights"), "Enable Particle Lights"), &settings.EnableParticleLights);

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
	if (localShadowCache || localShadowOnGraph) {
		const uint64_t cacheMegabytes = (localShadowCacheSlots * GetLocalShadowSlotBytes(localShadowCacheResolution, localShadowCacheFormat)) >> 20;
		ImGui::Text("%s", std::vformat(T(TKEY("shadow_cache_stats"), "Shadow Cache : {} x {}x{}, {} MB"),
							  std::make_format_args(localShadowCacheSlots, localShadowCacheResolution, localShadowCacheResolution, cacheMegabytes))
							  .c_str());
	}

	ImGui::Spacing();

	ImGui::Checkbox(T(TKEY("enable_lights_vis"), "Enable Lights Visualisation"), &settings.EnableLightsVisualisation);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_lights_vis_tooltip"), "Enables visualization of the light limit\n"));
	}

	{
		const char* comboOptions[] = {
			T(TKEY("lights_vis_mode_light_limit"), "Light Limit"),
			T(TKEY("lights_vis_mode_strict_lights"), "Strict Lights Count"),
			T(TKEY("lights_vis_mode_clustered_lights"), "Clustered Lights Count"),
			T(TKEY("lights_vis_mode_shadow_mask"), "Shadow Mask")
		};
		ImGui::Combo(T(TKEY("lights_vis_mode"), "Lights Visualisation Mode"), (int*)&settings.LightsVisualisationMode, comboOptions, 4);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("lights_vis_mode_tooltip"),
								  " - Visualise the light limit. Red when the \"strict\" light limit is reached (portal-strict lights).\n"
								  " - Visualise the number of strict lights.\n"
								  " - Visualise the number of clustered lights.\n"
								  " - Visualize the Shadow Mask.\n"));
		}
	}
}

void LightLimitFix::Reset()
{
	// The visualisation adds its own define next to the user's Shader Defines, so the user's setting is never changed.
	// Done here rather than in the menu so the define also follows presets, loaded settings and test steps.
	if (lightsVisualisationDefine == static_cast<bool>(settings.EnableLightsVisualisation))
		return;
	lightsVisualisationDefine = settings.EnableLightsVisualisation;
	globals::state->SetFeatureDefine("LLFDEBUG", lightsVisualisationDefine);
	globals::shaderCache->Clear(RE::BSShader::Type::Lighting);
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
	// On the graph the readers take the adopted revision's grid, as the culling does. The frame packs this block before Prepass
	// refreshes clusterSize, so on a revision's first frame the member still holds the old grid. Its readers would then index a new
	// grid version by the old layout, and read entries the culling never wrote.
	std::array<uint32_t, 3> grid{ clusterSize[0], clusterSize[1], clusterSize[2] };
	(void)ORGLightCulling::Get().AdoptedClusterGrid(grid);
	std::copy(grid.begin(), grid.end(), perFrame.ClusterSize);
	if (localShadowOnGraph ? !IsLocalShadowCacheActive() : !IsLocalShadowsEnabled())
		return perFrame;
	perFrame.EnableLocalShadows = true;

	auto sanitize = [](float a_value, float a_min, float a_max) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_min;
	};

	const float texelSize = 1.0f / static_cast<float>(std::max(localShadowCacheResolution, 1u));
	if (!poissonRadiusScaleLookedUp)
		if (auto* iniSettings = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniSettingCollection)) {
			poissonRadiusScaleLookedUp = true;
			poissonRadiusScaleSetting = iniSettings->GetSetting("fPoissonRadiusScale:Display");
			if (!poissonRadiusScaleSetting)
				if (auto* iniPrefSettings = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniPrefSettingCollection))
					poissonRadiusScaleSetting = iniPrefSettings->GetSetting("fPoissonRadiusScale:Display");
		}
	const float poissonRadiusScale = poissonRadiusScaleSetting ? sanitize(poissonRadiusScaleSetting->data.f, 0.0f, LOCAL_SHADOW_MAX_POISSON_RADIUS) : LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
	const float filterRadius = localShadowEngineResolution ? poissonRadiusScale / static_cast<float>(localShadowEngineResolution) : poissonRadiusScale * texelSize;

	perFrame.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples)];
	perFrame.LocalShadowFilterRadius = filterRadius * sanitize(settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX);
	perFrame.LocalShadowTexelSize = texelSize;
	return perFrame;
}

void LightLimitFix::SetupResources()
{
	const auto* graphicsState = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState);
	float2 screenSize{ (float)graphicsState->screenWidth, (float)graphicsState->screenHeight };
	clusterSize[0] = ((uint)screenSize.x + 63) / 64;
	clusterSize[1] = ((uint)screenSize.y + 63) / 64;
	clusterSize[2] = 32;
	legacyClusterCount = clusterSize[0] * clusterSize[1] * clusterSize[2];

	// Culling runs on the render graph in graph mode. The D3D11 set is for the D3D11 mode, so it is
	// made only when that needs it.
	// The buffers hold the display size's grid. Under an upscaler the render size culls a smaller grid in them.
	if (!ORGLightCulling::Get().Setup({ clusterSize[0], clusterSize[1], clusterSize[2] }, MAX_LIGHTS, sizeof(LightData), CLUSTER_MAX_LIGHTS))
		EnsureLegacyCulling();

	// The local shadow cache is declared once on the render graph and follows its settings through the frame revisions.
	// Without the graph it stays on D3D11, made in the frame (EnsureLocalShadowResources).
	if (localShadowHooksInstalled && ORGLocalShadows::On())
		localShadowOnGraph = ORGLocalShadows::Get().Setup(static_cast<uint32_t>(sizeof(LocalShadowData)), MAX_LOCAL_SHADOW_SLOTS);

	strictLightDataCB = new ConstantBuffer(ConstantBufferDesc<StrictLightDataCB>(), "LLF::StrictLightDataCB");
}

void LightLimitFix::EnsureLegacyCulling()
{
	if (lights)
		return;
	const uint clusterCount = legacyClusterCount;
	logger::info("[LLF] D3D11 light culling resources created ({} clusters)", clusterCount);

	{
		std::vector<std::pair<const char*, const char*>> clusterDefines;
		clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", clusterDefines, "cs_5_0");
		clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", clusterDefines, "cs_5_0");

		lightBuildingCB = new ConstantBuffer(ConstantBufferDesc<LightBuildingCB>(), "LLF::LightBuildingCB");
		lightCullingCB = new ConstantBuffer(ConstantBufferDesc<LightCullingCB>(), "LLF::LightCullingCB");
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DEFAULT;
		sbDesc.CPUAccessFlags = 0;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.Flags = 0;

		std::uint32_t numElements = clusterCount;

		sbDesc.StructureByteStride = sizeof(ClusterAABB);
		sbDesc.ByteWidth = sizeof(ClusterAABB) * numElements;
		clusters = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::Clusters");
		srvDesc.Buffer.NumElements = numElements;
		clusters->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		clusters->CreateUAV(uavDesc);

		numElements = 1;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexCounter = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightIndexCounter");
		srvDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateUAV(uavDesc);

		numElements = clusterCount * CLUSTER_MAX_LIGHTS;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexList = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightIndexList");
		srvDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateUAV(uavDesc);

		numElements = clusterCount;
		sbDesc.StructureByteStride = sizeof(LightGrid);
		sbDesc.ByteWidth = sizeof(LightGrid) * numElements;
		lightGrid = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightGrid");
		srvDesc.Buffer.NumElements = numElements;
		lightGrid->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightGrid->CreateUAV(uavDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(LightData);
		sbDesc.ByteWidth = sizeof(LightData) * MAX_LIGHTS;
		lights = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::Lights");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_LIGHTS;
		lights->CreateSRV(srvDesc);
	}
}

void LightLimitFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LightLimitFix::LoadSettings(json& o_json)
{
	settings = o_json;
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

void LightLimitFix::BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass)
{
	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	strictLightDataTemp.NumStrictLights = 0;
	strictLightDataTemp.ShadowBitMask = 0;
	strictLightDataTemp.FirstPerson = localShadowFirstPersonPass ? 1u : 0u;

	strictLightDataTemp.RoomIndex = GetRoomIndex(a_pass->geometry);
}

int LightLimitFix::GetRoomIndex(RE::NiAVObject* a_object) const
{
	return GetRoomIndexForRoom(GetRoomNode(a_object));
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

uint LightLimitFix::GetShadowBitMask(const RE::BSRenderPass* a_pass)
{
	uint mask = 0;
	for (uint32_t i = 0; i < a_pass->numShadowLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
		const auto maskIndex = GetShadowMaskIndex(shadowLight);
		if (maskIndex < SHADOW_MASK_CHANNEL_COUNT)
			mask |= (1u << maskIndex);
	}
	return mask;
}

void LightLimitFix::BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass)
{
	auto accumulator = *CS_ENGINE_READ(Accumulator, CapturePoint, globals::game::currentAccumulator).get();
	bool inWorld = accumulator->GetRuntimeData().activeShadowSceneNode == CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState)->shadowSceneNode[0];

	strictLightDataTemp.NumStrictLights = inWorld ? 0 : (a_pass->numLights - 1);

	uint32_t writeIdx = 0;
	for (uint32_t i = 0; i < strictLightDataTemp.NumStrictLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto niLight = bsLight->light.get();
		if (!niLight)
			continue;

		auto light = ProcessLight(bsLight, niLight);

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow);
		light.fade *= bsLight->lodDimmer;

		auto& effects11 = globals::features::effects11;
		if (inWorld && effects11.enableEffect)
			effects11.OverridePointLightColor(light.color);

		SetLightPosition(light, niLight->world.translate, inWorld);

		if (i < a_pass->numShadowLights) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
			light.lightFlags.set(LightFlags::ShadowCaster);
			TryAssignShadowMask(light, shadowLight);
		}

		strictLightDataTemp.StrictLights[writeIdx++] = light;
	}
	strictLightDataTemp.NumStrictLights = writeIdx;
	strictLightDataTemp.ShadowBitMask |= GetShadowBitMask(a_pass);
}

void LightLimitFix::BSLightingShader_SetupGeometry_After(RE::BSRenderPass*)
{
	auto shaderCache = globals::shaderCache;
	auto context = globals::d3d::context;
	auto smState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);

	if (!shaderCache->IsEnabled())
		return;

	auto accumulator = *CS_ENGINE_READ(Accumulator, CapturePoint, globals::game::currentAccumulator).get();

	auto shadowSceneNode = smState->shadowSceneNode[0];

	const auto isEmpty = strictLightDataTemp.NumStrictLights == 0;
	const bool isWorld = accumulator->GetRuntimeData().activeShadowSceneNode == shadowSceneNode;
	const auto roomIndex = strictLightDataTemp.RoomIndex;
	const auto shadowBitMask = strictLightDataTemp.ShadowBitMask;
	const bool isFirstPerson = strictLightDataTemp.FirstPerson != 0;
	const bool worldEyeMoved = isFirstPerson && eyePositionCached != previousWorldEyePosition;

	if (!isEmpty || (isEmpty && !wasEmpty) || isWorld != wasWorld || previousRoomIndex != roomIndex || shadowBitMask != previousShadowBitMask || isFirstPerson != wasFirstPerson || worldEyeMoved) {
		strictLightDataCB->Update(strictLightDataTemp);
		wasEmpty = isEmpty;
		wasWorld = isWorld;
		previousRoomIndex = roomIndex;
		previousShadowBitMask = shadowBitMask;
		wasFirstPerson = isFirstPerson;
		previousWorldEyePosition = eyePositionCached;
	}

	if (frameChecker.IsNewFrame()) {
		ID3D11Buffer* buffer = { strictLightDataCB->CB() };
		context->PSSetConstantBuffers(3, 1, &buffer);
	}
}

void LightLimitFix::SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached)
{
	RE::NiPoint3 eyePosition;

	if (a_cached) {
		eyePosition = eyePositionCached;
	} else {
		eyePosition = Util::GetEyePosition();
	}

	auto worldPos = a_initialPosition - eyePosition;
	a_light.positionWS.data.x = worldPos.x;
	a_light.positionWS.data.y = worldPos.y;
	a_light.positionWS.data.z = worldPos.z;
}

void LightLimitFix::Prepass()
{
	auto context = globals::d3d::context;

	auto state = globals::state;

	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "LightLimitFix Prepass");
	state->BeginPerfEvent("LightLimitFix Prepass");
	UpdateLights();

	ID3D11ShaderResourceView* views[3]{ GetLightsSRV(), GetLightIndexListSRV(), GetLightGridSRV() };
	context->PSSetShaderResources(35, ARRAYSIZE(views), views);

	state->EndPerfEvent();
}

ID3D11ShaderResourceView* LightLimitFix::GetLightsSRV() const
{
	if (ORGLightCulling::Get().IsActive())
		return ORGLightCulling::Get().GetLightsSRV();
	return lights ? lights->srv.get() : nullptr;
}

ID3D11ShaderResourceView* LightLimitFix::GetLightIndexListSRV() const
{
	if (ORGLightCulling::Get().IsActive())
		return ORGLightCulling::Get().GetLightIndexListSRV();
	return lightIndexList ? lightIndexList->srv.get() : nullptr;
}

ID3D11ShaderResourceView* LightLimitFix::GetLightGridSRV() const
{
	if (ORGLightCulling::Get().IsActive())
		return ORGLightCulling::Get().GetLightGridSRV();
	return lightGrid ? lightGrid->srv.get() : nullptr;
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
	Hooks::Install();
	LightAttach::Install();
	if (settings.EnableLocalShadows) {
		// With Drawcall Limit Fix the cache follows the views it draws, and the caster rotation orders DCLF's light selection instead
		// of filtering the engine's.
		localShadowFollowsDCLF = LocalShadowsFollowDCLF();
		Hooks::InstallLocalShadows(!localShadowFollowsDCLF);
		localShadowHooksInstalled = true;
		if (localShadowFollowsDCLF)
			logger::info("[LLF] Local light shadows follow Drawcall Limit Fix's shadow views");
	}

	stl::detour_thunk<CreatePointLight>(REL::RelocationID(17208, 17610));
	stl::detour_thunk<BSLight_GetLuminance>(REL::RelocationID(101303, 108292));
}

RE::NiPointLight* LightLimitFix::CreatePointLight::thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly)
{
	const auto niLight = func(ligh, refr, root, forceDynamic, useLightRadius, affectRequesterOnly);

	if (ligh && root && niLight)
		SetExtLightData(niLight, ligh);
	// GenDynamic writes the light's fade and attenuation after it queued the light, and the extension data above: the scene family's
	// record of it is read again here, on the creating thread.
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
	editorRef.ApplyOverrides(niLight, runtimeData);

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
		light.fade *= 4;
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
	const float luminance = (runtimeData->diffuse.red + runtimeData->diffuse.green + runtimeData->diffuse.blue) * runtimeData->fade * 4 * attenuation * (1.0f / 3.0f);
	bsLight->luminance = luminance;

	return luminance;
}

void LightLimitFix::DataLoaded()
{
	auto iMagicLightMaxCount = CS_ENGINE_READ(Ini, Other, globals::game::gameSettingCollection)->GetSetting("iMagicLightMaxCount");
	iMagicLightMaxCount->data.i = MAXINT32;
	logger::info("[LLF] Unlocked magic light limit");
}

void LightLimitFix::ClearShaderCache()
{
	if (clusterBuildingCS) {
		clusterBuildingCS->Release();
		clusterBuildingCS = nullptr;
	}
	if (clusterCullingCS) {
		clusterCullingCS->Release();
		clusterCullingCS = nullptr;
	}
	if (localShadowCopyCS) {
		localShadowCopyCS->Release();
		localShadowCopyCS = nullptr;
	}
	localShadowCopyCSCompiled = false;
	// The D3D11 culling shaders exist only while the fallback set does.
	if (!lights)
		return;
	std::vector<std::pair<const char*, const char*>> clusterDefines;
	clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", clusterDefines, "cs_5_0");
	clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", clusterDefines, "cs_5_0");
}

void LightLimitFix::ReadLights(RE::ShadowSceneNode* a_node, std::vector<CapturedLight>& a_out, bool a_capture)
{
	a_out.clear();
	if (!a_node)
		return;
	// A held torch's light hangs under the player's third- or first-person 3D. Only the local contact shadows ask.
	const RE::NiAVObject* playerRoots[2]{};
	if (auto* player = CS_ENGINE_READ(Player, RecordTime, RE::PlayerCharacter::GetSingleton())) {
		playerRoots[0] = player->Get3D(false);
		playerRoots[1] = player->Get3D(true);
	}
	auto add = [&](const RE::NiPointer<RE::BSLight>& e) {
		auto* bsLight = e.get();
		auto* niLight = bsLight ? bsLight->light.get() : nullptr;
		if (!niLight)
			return;
		// A light the simulation's step writes takes its values from the scene family's record at the last seal. The main thread's lights
		// (the player's, projectiles') are read here on it, and so is every light in plain D3D11, which keeps no records of them.
		SceneRenderer::ScenePublish::LightRecord record{};
		const bool published = a_capture && SceneRenderer::ScenePublish::ReadLight(*bsLight, record);
		if (published ? record.hidden : !IsValidLight(bsLight))
			return;
		auto& light = a_out.emplace_back();
		light.light = bsLight;
		if (published) {
			const PublishedLightValues values{ { record.diffuse[0], record.diffuse[1], record.diffuse[2] }, record.radius, record.fade };
			light.data = ProcessLight(bsLight, niLight, &values);
			light.position = { record.position[0], record.position[1], record.position[2] };
			// The LOD dimmer is the main thread's (BSLight::CullAndFade, once a drawn frame), read here on it.
			light.lodDimmer = bsLight->lodDimmer;
			// An inverse-square light's radius is the one ProcessLight computes and stores in the NiLight; the record holds the engine's.
			light.lightRadius = light.data.lightFlags.any(LightFlags::InverseSquare) && bsLight->pointLight ? light.data.radius : record.radius;
			if (a_capture)
				light.clock = static_cast<std::uint8_t>(Simulation::Publication::Clock::Lane);
		} else {
			light.data = ProcessLight(bsLight, niLight);
			light.position = niLight->world.translate;
			light.lodDimmer = bsLight->lodDimmer;
			light.lightRadius = niLight->GetLightRuntimeData().radius.x;
			if (a_capture)
				light.clock = static_cast<std::uint8_t>(Simulation::Publication::Clock::Main);
		}
		// The presentation measurement: a light the player or the watched NPC carries (its first reference up the tree).
		if (a_capture && StallProbe::On())
			for (const RE::NiAVObject* at = niLight; at; at = at->parent)
				if (const auto* reference = at->GetUserData()) {
					const auto formID = reference->GetFormID();
					light.probe = static_cast<std::uint8_t>(formID == 0x14 ? 1 : formID && formID == StallProbe::WatchedNpc() ? 2 : 0);
					break;
				}
		light.lodFade = bsLight->lodFade;
		light.affectWater = bsLight->affectWater;
		// The player's lights are the main thread's, never the simulation step's.
		if (!published)
			for (const RE::NiAVObject* parent = niLight->parent; parent && !light.playerAttached; parent = parent->parent)
				light.playerAttached = parent == playerRoots[0] || parent == playerRoots[1];
		light.global = IsGlobalLight(bsLight);
		if (!light.global) {
			for (const auto& roomPtr : bsLight->rooms)
				if (roomPtr)
					light.rooms.push_back(roomPtr);
			for (const auto& portalPtr : bsLight->portals)
				if (auto* node = portalPtr->portalSharedNode.get())
					light.rooms.push_back(node);
		}
		if (bsLight->IsShadowLight()) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
			light.shadowLight = true;
			light.frustum = shadowLight->GetIsFrustumLight();
			light.maskIndex = GetShadowMaskIndex(shadowLight);
			light.shadowMapRendered = IsShadowMapRendered(a_node, shadowLight);
		}
	};
	for (auto& e : a_node->GetRuntimeData().activeLights)
		add(e);
	for (auto& e : a_node->GetRuntimeData().activeShadowLights)
		add(e);
}

namespace
{
	// Moves when a reference's 3D joins a parent: a light without a fixture may have one now. Any thread attaches.
	std::atomic<std::uint32_t> s_attachGeneration{ 1 };

	void OnChildAttached(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
	{
		const auto* child = static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_ChildEvent*>(a_event)->child);
		if (child && child->GetUserData())
			s_attachGeneration.fetch_add(1, std::memory_order_relaxed);
	}
}

void LightLimitFix::FollowAttachedFixtures()
{
	SceneRenderer::SceneWriter::Follow(SWF_EVENT_CHILD_ATTACHED, &OnChildAttached);
}

void LightLimitFix::CaptureFixtures(std::vector<CapturedLight>& a_lights)
{
	const auto& shadows = globals::features::screenSpaceShadows;
	if (!shadows.loaded || !shadows.localContact.LocalContactEnable) {
		capturedFixtures.clear();
		return;
	}
	const std::uint32_t attached = s_attachGeneration.load(std::memory_order_relaxed);
	++fixtureCapture;
	const auto take = [](CapturedLight& a_light, const CapturedFixture& a_entry) {
		const auto reference = a_entry.ref.get();
		const auto* bound = ScreenSpaceShadows::GetFixtureBound(reference.get(), a_light.lightRadius);
		if (!bound || a_light.position.GetDistance(bound->center) > bound->radius)
			return false;
		a_light.fixtureOffset = bound->center - a_light.position;
		a_light.fixtureRadius = bound->radius;
		return true;
	};
	const auto search = [&](CapturedLight& a_light, CapturedFixture& a_entry) {
		a_entry.ref = ScreenSpaceShadows::FindLightFixture(a_light.position, a_light.lightRadius);
		a_entry.searched = attached;
		take(a_light, a_entry);
	};
	for (auto& light : a_lights) {
		auto& entry = capturedFixtures[light.light->light.get()];
		entry.seen = fixtureCapture;
		// A known fixture stays while the light is within its sphere, so flicker cannot switch it.
		if (entry.searched == 0 || (entry.ref && !take(light, entry)))
			search(light, entry);
	}
	// A search walks every reference of the light's cell, and a cell that loads attaches in every frame. The start moves on, so every
	// light gets its turn.
	std::uint32_t searchesLeft = 4;
	for (std::size_t i = 0; i < a_lights.size() && searchesLeft; ++i) {
		const std::size_t at = (fixtureCursor + i) % a_lights.size();
		auto& entry = capturedFixtures[a_lights[at].light->light.get()];
		if (a_lights[at].fixtureRadius > 0.0f || entry.searched == attached)
			continue;
		search(a_lights[at], entry);
		if (--searchesLeft == 0)
			fixtureCursor = at + 1;
	}
	std::erase_if(capturedFixtures, [&](const auto& a_item) { return a_item.second.seen != fixtureCapture; });
}

std::shared_ptr<const LightLimitFixLights> LightLimitFix::CaptureLights(const Snapshot::FrameSnapshot& a_snapshot)
{
	const Snapshot::EngineReads::CaptureScope scope;
	auto captured = std::make_shared<LightLimitFixLights>();
	// A light's scene record is the newest step's (ScenePublish::ReadLight), the step this snapshot took.
	captured->id = a_snapshot.id;
	captured->times[static_cast<std::size_t>(Simulation::Publication::Clock::Main)] = Snapshot::PresentationClock::MainTime(a_snapshot);
	if (a_snapshot.sim)
		captured->times[static_cast<std::size_t>(Simulation::Publication::Clock::Lane)] = Snapshot::PresentationClock::LaneTime(*a_snapshot.sim);
	if (auto* smState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState)) {
		ReadLights(smState->shadowSceneNode[0], captured->lights, true);
		CaptureFixtures(captured->lights);
		if (localShadowHooksInstalled) {
			captured->casterInputs = true;
			ReadCasterInputs(smState->shadowSceneNode[0], captured->actors, captured->shadowLights);
		}
	}
	return captured;
}

void LightLimitFix::ReadCasterInputs(RE::ShadowSceneNode* a_node, std::vector<CapturedActor>& a_actors, std::vector<CapturedShadowLight>& a_lights)
{
	a_actors.clear();
	a_lights.clear();
	auto addActor = [&](RE::Actor* a_actor) {
		if (a_actor && a_actor->Get3D())
			a_actors.push_back({ a_actor->GetPosition(), a_actor->GetFormID(), a_actor->IsDead(), a_actor->IsPlayerRef() });
	};
	addActor(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()));
	if (auto processLists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton())) {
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
		// The engine enables a caster at its pinned origin only through the EnableLight hook; Drawcall Limit Fix's shadow
		// views always draw from the rest position.
		const auto& lightLimitFix = globals::features::lightLimitFix;
		const bool canPin = lightLimitFix.localShadowPinInstalled || lightLimitFix.localShadowFollowsDCLF;
		const bool pinned = canPin && GetShadowRestPosition(*niLight, origin);
		a_lights.push_back({ niLight->world.rotate, origin, niLight->GetLightRuntimeData().radius.x, light, niLight,
			niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden), pinned });
	}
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

using LLFDetail::BlendedPosition;
using LLFDetail::LightKey;
using LLFDetail::SyncLightTrack;

void LightLimitFix::UpdateLights()
{
	// CS's frame: the lights its game half took. Otherwise (a frame the engine draws) read now.
	static std::vector<CapturedLight> readNow;
	const std::vector<CapturedLight>* sceneLights = nullptr;
	bool blendLights = false;
	// The shadow lights this render picked from the game half's candidates: their channels are the render's, and a candidate it did not
	// pick has no shadow map.
	const DCLF::Features::Shadows::Native::LightSet* pickedSet = nullptr;
	// Native: plain lights dim by their distance from the drawn eye. The engine's dimmer (BSLight::CullAndFade, AE 0x141508eb0) is
	// written only for lights in the game camera's frustum, so a light late look turns into view would keep a stale value.
	bool drawnDimmers = false;
	const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
	const bool captured = prepared.valid && prepared.pointLights;
	if (captured) {
		sceneLights = &prepared.pointLights->lights;
		blendLights = SyncLightTrack(*prepared.pointLights);
		drawnDimmers = true;
		pickedSet = DCLF::Features::Shadows::Native::RenderSet();
	} else {
		auto smState = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState);
		ReadLights(smState->shadowSceneNode[0], readNow);
		sceneLights = &readNow;
	}

	// Cache camera position from the FrameBuffer snapshot; shadowState::posAdjust can be stale in first-person

	{
		auto eyePosition = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		eyePositionCached = { eyePosition.x, eyePosition.y, eyePosition.z };
		if (IsLocalShadowsEnabled())
			strictLightDataTemp.WorldEyePosition = float4{ eyePosition.x, eyePosition.y, eyePosition.z, 0.0f };
	}

	// Under CS_DCLF_STATS: the plain lights in the drawn view whose engine dimmer is not the drawn eye's.
	static const bool dimmerStats = ::Switches::On("CS_DCLF_STATS");
	DCLF::ShadowCameras::Planes drawnPlanes{};
	if (drawnDimmers && dimmerStats) {
		const auto& drawn = Snapshot::FrameCamera::View();
		if (drawn.valid) {
			RE::NiTransform world;
			world.rotate = drawn.rotation;
			world.translate = drawn.position;
			world.scale = 1.0f;
			DCLF::ShadowCameras::FrustumPlanes(drawn.frustum, world, drawnPlanes);
		}
	}
	std::uint32_t staleDimmers = 0;

	static eastl::vector<LightData> lightsData;
	lightsData.clear();
	lightsData.reserve(MAX_LIGHTS);
	this->sceneLights.clear();
	lightFixtures.clear();

	// Process point lights

	nextRoomNodes.clear();

	// The rooms each kept light reaches, by its index in lightsData. Their bits are set once every room has its number (below).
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
		// Native: at the presentation time, as the body or object it rides on is drawn.
		const RE::NiPoint3 position = blendLights ? BlendedPosition(LightKey(a_captured.light), a_captured.position) : a_captured.position;
		if (a_captured.probe) {
			const bool player = a_captured.probe == 1;
			StallProbe::OnDrawnPoint(player ? StallProbe::WatchedPoint::PlayerLight : StallProbe::WatchedPoint::NpcLight, position);
			StallProbe::OnDrawnPoint(player ? StallProbe::WatchedPoint::PlayerLightNewest : StallProbe::WatchedPoint::NpcLightNewest, a_captured.position);
		}

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow, LightFlags::NoWater, LightFlags::PlayerAttached);
		if (!a_captured.affectWater)
			light.lightFlags.set(LightFlags::NoWater);
		if (a_captured.playerAttached)
			light.lightFlags.set(LightFlags::PlayerAttached);
		// A shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights; use the light LOD fade instead.
		if (a_captured.shadowLight && IsLocalShadowCacheActive()) {
			const float radius = a_captured.lightRadius;
			light.fade *= GetLightLODDimmer(position.GetSquaredDistance(eyePositionCached) - radius * radius);
		} else if (drawnDimmers && !a_captured.shadowLight) {
			// CullAndFade's dimmer without its view test: 1, or the LOD fade by the distance from the drawn eye.
			const float radius = a_captured.lightRadius;
			const float dimmer = a_captured.lodFade ? GetLightLODDimmer(position.GetSquaredDistance(eyePositionCached) - radius * radius) : 1.0f;
			if (drawnPlanes.mask && std::abs(dimmer - a_captured.lodDimmer) > 0.05f) {
				const float centre[3] = { position.x, position.y, position.z };
				staleDimmers += DCLF::ShadowCameras::SphereInside(centre, radius, drawnPlanes) ? 1u : 0u;
			}
			light.fade *= dimmer;
		} else {
			light.fade *= a_captured.lodDimmer;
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
			uint32_t maskIndex = a_captured.maskIndex;
			bool shadowMapRendered = a_captured.shadowMapRendered;
			if (pickedSet) {
				const auto* kept = pickedSet->Find(shadowLight);
				maskIndex = kept ? kept->maskIndex : NO_SHADOW_MASK_INDEX;
				shadowMapRendered = kept && kept->maskIndex < SHADOW_MASK_CHANNEL_COUNT;
			}
			if (!IsLocalShadowCacheActive()) {
				AssignShadowMask(light, maskIndex);
			} else if (const auto* caster = FindLocalShadowCaster(shadowLight); caster && caster->slice >= 0 && caster->lastRenderedFrame != 0) {
				light.localShadowIndex = static_cast<uint32_t>(caster->slice);
				light.lightFlags.set(LightFlags::LocalShadow);
				// Shadowless spots were dropped, so they fade in whole; other casters fade in their shadow instead.
				if (a_captured.frustum)
					light.fade *= GetLocalShadowFadeIn(*caster, localShadowFrame);
			} else if (shadowMapRendered) {
				// Lights without a cached slice (cache full or not yet copied) fall back to the engine shadow mask.
				AssignShadowMask(light, maskIndex);
			}
			// Shadowless spots would light their whole radius, so drop them; with the cache, other casters render unshadowed.
			if (light.lightFlags.none(LightFlags::LocalShadow, LightFlags::Shadow) && (!IsLocalShadowCacheActive() || a_captured.frustum))
				return;
		}

		SetLightPosition(light, position);

		if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
			for (auto* room : currentLightRooms)
				lightRooms.push_back({ static_cast<uint32_t>(lightsData.size()), room });
			lightsData.push_back(light);
			if (!captured)
				this->sceneLights.push_back(a_captured.light->light.get());
			const auto fixture = position + a_captured.fixtureOffset - eyePositionCached;
			lightFixtures.push_back({ fixture.x, fixture.y, fixture.z, a_captured.fixtureRadius });
		}
	};

	for (const auto& captured : *sceneLights)
		addLight(captured);
	if (drawnPlanes.mask) {
		static std::uint32_t renders = 0, stale = 0, staleLights = 0;
		stale += staleDimmers ? 1u : 0u;
		staleLights += staleDimmers;
		if (++renders >= 600) {
			logger::info("[LLF] light dimmers: {} of {} renders drew a plain light whose engine dimmer (from the game camera's cull) is not the drawn eye's, {} lights in all",
				stale, renders, staleLights);
			renders = stale = staleLights = 0;
		}
	}
	// A room keeps its number while any light reaches it. DCLF's objects carry the number from its copy of this map, which reaches
	// their draws a few frames late: a renumbered room would gate them as another room until then. A newly reached room takes the
	// lowest free number. The shader's room flags hold 128 rooms: a room past them has no number, and its objects are not gated (-1).
	{
		std::bitset<kRoomNumbers> taken;
		for (auto& [node, number] : nextRoomNodes)
			if (const auto kept = roomNodes.find(node); kept != roomNodes.end() && kept->second < kRoomNumbers) {
				number = kept->second;
				taken.set(number);
			}
		std::size_t free = 0;
		for (auto& [node, number] : nextRoomNodes) {
			if (number != kNoRoomNumber)
				continue;
			while (free < kRoomNumbers && taken.test(free))
				++free;
			if (free == kRoomNumbers)
				break;
			number = static_cast<uint8_t>(free);
			taken.set(free);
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
	lightFixtures.resize(lightCount);

	UpdateClusterParameters();
	// On the graph, the Prepass anchor's culling also moves the lights into the buffer pixel shaders read (t35).
	if (CullOnRenderGraph(lightsData))
		return;

	EnsureLegacyCulling();
	auto context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped;
	DX::ThrowIfFailed(context->Map(lights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	size_t bytes = sizeof(LightData) * lightCount;
	memcpy_s(mapped.pData, bytes, lightsData.data(), bytes);
	context->Unmap(lights->resource.get(), 0);

	UpdateStructure();
}

void LightLimitFix::UpdateClusterParameters()
{
	lightsNear = Snapshot::Core().cameraNear;
	lightsFar = Snapshot::Core().cameraFar;

	// On the graph the grid is the adopted revision's, so the culling and this frame's readers agree on it.
	std::array<uint32_t, 3> adoptedGrid{};
	if (ORGLightCulling::Get().AdoptedClusterGrid(adoptedGrid)) {
		std::copy(adoptedGrid.begin(), adoptedGrid.end(), clusterSize);
		return;
	}

	auto renderSize = Util::RenderSize();
	clusterSize[0] = ((uint)renderSize.x + 63) / 64;
	clusterSize[1] = ((uint)renderSize.y + 63) / 64;
	clusterSize[2] = 32;
}

bool LightLimitFix::CullOnRenderGraph(const eastl::vector<LightData>& a_lightsData)
{
	auto& orgCulling = ORGLightCulling::Get();
	if (!orgCulling.IsActive())
		return false;

	ORGLightCulling::FrameInputs inputs{};
	inputs.lights = a_lightsData.data();
	inputs.lightCount = lightCount;
	std::copy(clusterSize, clusterSize + 3, inputs.clusterSize);
	inputs.lightsNear = lightsNear;
	inputs.lightsFar = lightsFar;
	// The same matrices the D3D11 shaders read from the FrameBuffer cbuffer (row-major).
	std::memcpy(inputs.cameraProjInverse.data(), &Snapshot::FrameCamera::Main().GetCameraProjInverse(), sizeof(float) * 16);
	std::memcpy(inputs.cameraView.data(), &Snapshot::FrameCamera::Main().GetCameraView(), sizeof(float) * 16);

	// The Prepass anchor's commit writes these into its run. Its passes report their own GPU time (RenderGraphRuntime::ProfilerName).
	return orgCulling.SetFrame(inputs);
}

void LightLimitFix::UpdateStructure()
{
	auto context = globals::d3d::context;

	{
		LightBuildingCB updateData{};
		updateData.LightsNear = lightsNear;
		updateData.LightsFar = lightsFar;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightBuildingCB->Update(updateData);

		ID3D11Buffer* buffer = lightBuildingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11UnorderedAccessView* clusters_uav = clusters->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &clusters_uav, nullptr);

		context->CSSetShader(clusterBuildingCS, nullptr, 0);
		globals::profiler->BeginPass("LightLimitFix::ClusterBuild");
		context->Dispatch((clusterSize[0] * clusterSize[1] * clusterSize[2] + 63) / 64, 1, 1);
		globals::profiler->EndPass();

		ID3D11UnorderedAccessView* null_uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
	}

	{
		LightCullingCB updateData{};
		updateData.LightCount = lightCount;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightCullingCB->Update(updateData);

		UINT counterReset[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewUint(lightIndexCounter->uav.get(), counterReset);

		ID3D11Buffer* buffer = lightCullingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11ShaderResourceView* srvs[] = { clusters->srv.get(), lights->srv.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11UnorderedAccessView* uavs[] = { lightIndexCounter->uav.get(), lightIndexList->uav.get(), lightGrid->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(clusterCullingCS, nullptr, 0);
		globals::profiler->BeginPass("LightLimitFix::ClusterCull");
		context->Dispatch((clusterSize[0] + 15) / 16, (clusterSize[1] + 15) / 16, (clusterSize[2] + 3) / 4);
		globals::profiler->EndPass();
	}

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* null_buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &null_buffer);

	ID3D11ShaderResourceView* null_srvs[2] = { nullptr };
	context->CSSetShaderResources(0, 2, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[3] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 3, null_uavs, nullptr);
}

void LightLimitFix::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	func(This, Pass, RenderFlags);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
}

void LightLimitFix::Hooks::BSEffectShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

void LightLimitFix::Hooks::BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

namespace
{
}

float LightLimitFix::GetLightLODDimmer(float a_distanceSquared)
{
	static float& lightFadeStart = *reinterpret_cast<float*>(REL::RelocationID(527668, 414582).address());
	static float& lightFadeEnd = *reinterpret_cast<float*>(REL::RelocationID(527669, 414583).address());

	if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
		return 1.0f;
	return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
}

void LightLimitFix::Hooks::Install()
{
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
	NativeHooks::ReplacedBy<BSLightingShader_SetupGeometry, BSEffectShader_SetupGeometry, BSWaterShader_SetupGeometry>("the scene lights (LightLimitFix::CaptureLights)");

	stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
	stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A));
	stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));
	NativeHooks::NotNeeded<ValidLight1, ValidLight2, ValidLight3>("they filter the engine's lights per object, which native does not select");

	stl::detour_thunk<BSGeometry_Destroy>(REL::RelocationID(69535, 70936));

	logger::info("[LLF] Installed hooks");
}

void LightLimitFix::Hooks::InstallLocalShadows(bool a_rotation)
{
	if (a_rotation) {
		stl::detour_thunk<CalculateActiveShadowCasterLights>(REL::RelocationID(100419, 107137));
		stl::write_vfunc<0x10, BSShadowParabolicLight_UpdateCamera>(RE::VTABLE_BSShadowParabolicLight[0]);
		stl::write_vfunc<0x10, BSShadowFrustumLight_UpdateCamera>(RE::VTABLE_BSShadowFrustumLight[0]);
		NativeHooks::ReplacedBy<CalculateActiveShadowCasterLights, BSShadowParabolicLight_UpdateCamera, BSShadowFrustumLight_UpdateCamera>(
			"the shadow light selection (Features/LocalLights/LightSelection.cpp)");
	}
	stl::detour_thunk<Main_RenderFirstPersonView>(REL::RelocationID(100411, 107129));
	NativeHooks::NotNeeded<Main_RenderFirstPersonView>("the engine's pass moves the eye the shaders rebuild world positions from; native's first-person view carries its own");

	const auto enableLightCall = REL::RelocationID(100419, 107137).address() + Util::VersionedRelocation::Select(0x259, 0x259, 0x239);
	if (Util::VersionedRelocation::IsCallHookedByPlugin(enableLightCall) || Util::VersionedRelocation::IsCallTo(enableLightCall, REL::RelocationID(99708, 106342).address())) {
		stl::write_thunk_call<ShadowSceneNode_EnableLight>(enableLightCall);
		NativeHooks::ReplacedBy<ShadowSceneNode_EnableLight>("the shadow light selection (Features/LocalLights/LightSelection.cpp)");
		globals::features::lightLimitFix.localShadowPinInstalled = true;
	} else {
		logger::warn("[LLF] Unexpected code at the shadow light enable call, flickering shadows are not pinned");
	}

	logger::info("[LLF] Installed local shadow hooks ({})", a_rotation ? "with the caster rotation" : "following Drawcall Limit Fix's shadow views, which the rotation orders");
}

#undef I18N_KEY_PREFIX
