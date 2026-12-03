#include "LightLimitFix.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"
#include "StallProbe.h"
#include "Snapshot/Publication.h"
#include "RenderGraph/Engine/Native/RenderScene.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"

#include "CSEditor/EditorWindow.h"
#include "DrawcallLimitFix.h"
#include "Effects11.h"
#include "LightLimitFix/Common.h"
#include "LightLimitFix/LightAttach.h"
#include "LightLimitFix/ORGLightCulling.h"
#include "LightLimitFix/ORGLocalShadows.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "Utils/ColorSpace.h"
#include <bitset>

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "Shadercache.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/Logging.h"

#include <bit>
#include <numbers>

#include "DrawcallLimitFix/Core/Settings/Switches.h"
#include "DrawcallLimitFix/Integrations/LightLimitFix/LocalShadowViews.h"
#include "Simulation/Lane.h"
#include "Simulation/Publication.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"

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
	return ORGLocalShadows::On() && globals::features::drawcallLimitFix.loaded && DCLF::SwitchValue(DCLF::Switch::Dclf) != "0";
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
		ImGui::TextDisabled("%s", T(TKEY("local_shadows_follow_dclf"), "Drawcall Limit Fix chooses which lights draw shadow maps each frame. The cache keeps the maps of the lights it drew, without rotating the lights."));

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
	// The buffers hold the display size's grid. A dynamic resolution culls a smaller grid in them.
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
		// With Drawcall Limit Fix the cache follows the views it draws, so the caster rotation stays out of its light selection.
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
		DCLF::ScenePublish::NoteLightWritten(niLight);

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
		logger::debug("[LLF] FormID: 0x{:08X} | Light*: {:p} | Name: {} - light uninitialised", userData ? userData->formID : 0, static_cast<void*>(niLight), niLight->name);
		runtimeData->flags.set(LightFlags::Initialised);
	}

	const auto& editorRef = EditorWindow::GetSingleton()->lightEditor;
	editorRef.ApplyOverrides(niLight, runtimeData);

	LightData light{};
	light.lightFlags = runtimeData->flags;
	const auto workingColor = globals::features::linearLighting.LightColorToWorking(niLight, false, a_published ? &a_published->diffuse : nullptr);
	light.color = { workingColor.red, workingColor.green, workingColor.blue };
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
	const bool observeScene = a_capture && Simulation::Publication::Observes(Simulation::Publication::Family::Scene);
	const bool readScene = a_capture && Simulation::Publication::Reads(Simulation::Publication::Family::Scene);
	auto add = [&](const RE::NiPointer<RE::BSLight>& e) {
		auto* bsLight = e.get();
		auto* niLight = bsLight ? bsLight->light.get() : nullptr;
		if (!niLight)
			return;
		// Free: a light the lane writes takes its values from the scene family's record at the last seal (snapscene2.md); the
		// main thread's lights (the player's, projectiles') and lights added after the seal are read live.
		DCLF::ScenePublish::LightRecord record{};
		const bool published = readScene && DCLF::ScenePublish::ReadLight(*bsLight, record);
		if (published ? record.hidden : !IsValidLight(bsLight))
			return;
		// Observe mode: the light against the scene family's record of it at the last seal (snapscene.md).
		if (observeScene)
			DCLF::ScenePublish::ObserveLight(*bsLight);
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
		a_lights.push_back({ niLight->world.rotate, niLight->world.translate, niLight->GetLightRuntimeData().radius.x, light, niLight,
			niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden) });
	}
}

namespace
{
	/**
	* @brief Native with Motion Interpolation on: the captured lights' positions and the caster tracking's actors, blended to the render's
	* presentation time on their capture's clocks (presentation-interpolation.md section 5). A light on an actor then moves with the
	* body DCLF draws, which blends on the same clocks and pairs. Render owner.
	*/
	Snapshot::PresentationTrack& LightTrack()
	{
		static Snapshot::PresentationTrack track;
		return track;
	}

	// Actors are keyed apart from lights (BSLight pointers).
	constexpr std::uint64_t kActorKey = 1ull << 63;

	std::uint64_t LightKey(const RE::BSLight* a_light)
	{
		return reinterpret_cast<std::uintptr_t>(a_light);
	}

	/** @brief Starts this render's blend and feeds a capture it has not seen. False when nothing blends. */
	bool SyncLightTrack(const LightLimitFixLights& a_lights)
	{
		using Clock = Simulation::Publication::Clock;
		if (!Snapshot::PresentationClock::Available() || !Snapshot::FrameCamera::Owned())
			return false;
		// The frame camera's take starts the render's presentation clocks.
		(void)Snapshot::FrameCamera::View();
		auto& track = LightTrack();
		track.BeginRender(Snapshot::PresentationClock::Current());
		// The adopted snapshot has Motion Interpolation off: the lights as captured.
		if (!Snapshot::PresentationClock::Current().enabled) {
			Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Lights, 0);
			return false;
		}
		if (track.BeginFeed(a_lights.id + 1)) {
			for (const auto& light : a_lights.lights) {
				if (light.clock >= a_lights.times.size())
					continue;
				const float position[3]{ light.position.x, light.position.y, light.position.z };
				track.Feed(LightKey(light.light), static_cast<Clock>(light.clock), a_lights.times[light.clock], position);
			}
			for (const auto& actor : a_lights.actors) {
				const auto clock = actor.player ? Clock::Main : Clock::Lane;
				const float position[3]{ actor.position.x, actor.position.y, actor.position.z };
				track.Feed(kActorKey | actor.formID, clock, a_lights.times[static_cast<std::size_t>(clock)], position);
			}
			track.EndFeed();
			Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Lights, track.Size());
		}
		return true;
	}

	/** @brief a_key's position at the presentation time, or a_newest without a blend. */
	RE::NiPoint3 BlendedPosition(std::uint64_t a_key, const RE::NiPoint3& a_newest)
	{
		float position[3];
		if (!LightTrack().Evaluate(a_key, position))
			return a_newest;
		return { position[0], position[1], position[2] };
	}
}

void LightLimitFix::UpdateLights()
{
	// Native's render half: the lights its game half took. Otherwise (guest, a frame the engine's own skeleton draws) read now.
	static std::vector<CapturedLight> readNow;
	const std::vector<CapturedLight>* sceneLights = nullptr;
	bool blendLights = false;
	if (const auto& prepared = RenderGraph::Engine::Native::Scene::Current(); prepared.valid && prepared.pointLights) {
		sceneLights = &prepared.pointLights->lights;
		blendLights = SyncLightTrack(*prepared.pointLights);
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
			strictLightDataTemp.WorldEyePosition = { eyePosition.x, eyePosition.y, eyePosition.z, 0.0f };
	}

	static eastl::vector<LightData> lightsData;
	lightsData.clear();
	lightsData.reserve(MAX_LIGHTS);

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

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow);
		// A shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights; use the light LOD fade instead.
		if (a_captured.shadowLight && IsLocalShadowCacheActive()) {
			const float radius = a_captured.lightRadius;
			light.fade *= GetLightLODDimmer(position.GetSquaredDistance(eyePositionCached) - radius * radius);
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
			if (!IsLocalShadowCacheActive()) {
				AssignShadowMask(light, a_captured.maskIndex);
			} else if (const auto* caster = FindLocalShadowCaster(shadowLight); caster && caster->slice >= 0 && caster->lastRenderedFrame != 0) {
				light.localShadowIndex = static_cast<uint32_t>(caster->slice);
				light.lightFlags.set(LightFlags::LocalShadow);
				// Shadowless spots were dropped, so they fade in whole; other casters fade in their shadow instead.
				if (a_captured.frustum)
					light.fade *= GetLocalShadowFadeIn(*caster, localShadowFrame);
			} else if (a_captured.shadowMapRendered) {
				// Lights without a cached slice (cache full or not yet copied) fall back to the engine shadow mask.
				AssignShadowMask(light, a_captured.maskIndex);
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
		}
	};

	for (const auto& captured : *sceneLights)
		addLight(captured);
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
				light.color = { Util::ColorSpace::LinearToGameGamma(light.color.x), Util::ColorSpace::LinearToGameGamma(light.color.y), Util::ColorSpace::LinearToGameGamma(light.color.z) };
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

	auto renderSize = Util::ConvertToDynamic(Util::DisplaySize());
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
	struct VertexColor
	{
		std::uint8_t data[4];
	};

	bool TryGetAlphaWeightedVertexColor(const std::uint8_t* a_rawVertexData, std::uint32_t a_vertexSize, std::uint32_t a_colorOffset, std::uint32_t a_vertexCount, RE::NiColorA& a_outVertexColor)
	{
		if (!a_rawVertexData || a_vertexSize < sizeof(VertexColor) || a_vertexCount == 0)
			return false;
		if (a_colorOffset > (a_vertexSize - sizeof(VertexColor)))
			return false;

		float weightedR = 0.f, weightedG = 0.f, weightedB = 0.f;
		float totalAlpha = 0.f;
		std::uint8_t maxAlpha = 0;

		for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
			const auto byteOffset = static_cast<std::size_t>(a_vertexSize) * v + a_colorOffset;
			const auto* vertex = reinterpret_cast<const VertexColor*>(a_rawVertexData + byteOffset);
			const float alpha = vertex->data[3];
			float color[]{ vertex->data[0] / 255.0f, vertex->data[1] / 255.0f, vertex->data[2] / 255.0f };
			globals::features::linearLighting.SRGBToWorking(color);
			weightedR += color[0] * alpha;
			weightedG += color[1] * alpha;
			weightedB += color[2] * alpha;
			totalAlpha += alpha;
			if (vertex->data[3] > maxAlpha)
				maxAlpha = vertex->data[3];
		}

		if (totalAlpha == 0.f)
			return false;

		a_outVertexColor = { weightedR / totalAlpha, weightedG / totalAlpha, weightedB / totalAlpha, maxAlpha / 255.0f };
		return true;
	}

	std::optional<std::string> GetLowercaseStem(const char* a_path)
	{
		std::filesystem::path p(a_path);
		auto stem = p.stem().string();
		if (stem.empty())
			return std::nullopt;
		std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return stem;
	}

	/** @brief Finds the one call to BSBatchRenderer::RenderPassImmediately in BSShaderAccumulator::RenderPersistentPassList; 0 if not exactly one. */
	std::uintptr_t FindPersistentPassListDrawCall()
	{
		constexpr std::size_t scanBytes = 0x200;
		constexpr std::size_t callSize = 5;
		const auto function = REL::RelocationID(100840, 107630).address();
		const auto target = REL::RelocationID(100854, 107644).address();

		std::uintptr_t found = 0;
		for (auto site = function; site + callSize <= function + scanBytes; ++site) {
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
				continue;
			if (site + callSize + *reinterpret_cast<const std::int32_t*>(site + 1) != target)
				continue;
			if (found)
				return 0;
			found = site;
		}
		return found;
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

LightLimitFix::VertexColorCacheEntry LightLimitFix::GetParticleLightConfig(RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return {};

	if (!settings.EnableParticleLights)
		return {};

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty || shaderProperty->lightData)
		return {};

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return {};

	auto parent = a_pass->geometry->parent;
	if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get())
		return {};

	auto* node = a_pass->geometry;
	auto& linearLighting = globals::features::linearLighting;
	const bool colorManagementEnabled = linearLighting.IsLinearLightingActive();
	const bool acesCgEnabled = colorManagementEnabled && linearLighting.IsACEScgActive();

	{
		std::shared_lock lock{ particleLightsMutex };
		auto it = vertexColorCache.find(node);
		if (it != vertexColorCache.end() &&
			(!it->second.valid || (it->second.colorManagementEnabled == colorManagementEnabled && it->second.acescgEnabled == acesCgEnabled))) {
			return it->second;
		}
	}

	auto cacheInvalid = [&](RE::BSGeometry* a_node) {
		VertexColorCacheEntry invalid{};
		invalid.valid = false;
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[a_node] = invalid;
		return invalid;
	};

	if (material->sourceTexturePath.empty())
		return cacheInvalid(node);

	auto textureName = GetLowercaseStem(material->sourceTexturePath.c_str());
	if (!textureName)
		return cacheInvalid(node);

	auto& configs = particleLightConfigs.configs;
	auto configIt = configs.find(*textureName);
	if (configIt == configs.end())
		return cacheInvalid(node);

	ParticleLightConfig config = configIt->second;

	VertexColorCacheEntry entry{};
	entry.valid = true;
	entry.colorManagementEnabled = colorManagementEnabled;
	entry.acescgEnabled = acesCgEnabled;
	entry.config = config;
	entry.baseColor = { 1, 1, 1, 1 };
	if (auto rendererData = a_pass->geometry->GetGeometryRuntimeData().rendererData) {
		if (auto triShape = a_pass->geometry->AsTriShape()) {
			const std::uint32_t vertexSize = rendererData->vertexDesc.GetSize();
			if (rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_COLORS) && rendererData->rawVertexData && vertexSize > 0u) {
				const std::uint32_t offset = rendererData->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_COLOR);
				const std::uint32_t vertexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().vertexCount);

				RE::NiColorA weightedVC{};
				if (TryGetAlphaWeightedVertexColor(rendererData->rawVertexData, vertexSize, offset, vertexCount, weightedVC)) {
					entry.baseColor.red *= weightedVC.red;
					entry.baseColor.green *= weightedVC.green;
					entry.baseColor.blue *= weightedVC.blue;
					if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha))
						entry.baseColor.alpha *= weightedVC.alpha;
				}
			}
		}
	}

	{
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[node] = entry;
	}
	return entry;
}

bool LightLimitFix::QueueParticleLight(RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty)
		return false;

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return false;

	RE::NiColorA color = a_reference.baseColor;
	auto materialColor = globals::features::linearLighting.SRGBToWorking({ material->baseColor.red, material->baseColor.green, material->baseColor.blue });
	color.red *= materialColor.red * material->baseColorScale;
	color.green *= materialColor.green * material->baseColorScale;
	color.blue *= materialColor.blue * material->baseColorScale;

	if (auto emittance = shaderProperty->emittanceColor) {
		auto emittanceColor = globals::features::linearLighting.SRGBToWorking(*emittance);
		color.red *= emittanceColor.red;
		color.green *= emittanceColor.green;
		color.blue *= emittanceColor.blue;
	}

	ResolvedParticleLight resolved;
	resolved.position = a_pass->geometry->world.translate;
	resolved.color = color;
	resolved.radius = a_pass->geometry->worldBound.radius;

	std::unique_lock lock{ particleLightsMutex };
	queuedParticleLights.push_back(resolved);

	return true;
}

bool LightLimitFix::CheckParticleLights(RE::BSRenderPass* a_pass, uint32_t)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!settings.EnableParticleLights || !a_pass || !a_pass->geometry || !a_pass->shaderProperty ||
		!a_pass->shaderProperty->flags.all(Flag::kSoftEffect, Flag::kZBufferTest))
		return true;

	return CheckParticleLightPass(a_pass);
}

bool LightLimitFix::CheckParticleLightPass(RE::BSRenderPass* a_pass)
{
	auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (!alphaProperty || alphaProperty->alphaFlags != 4109)
		return true;

	auto reference = GetParticleLightConfig(a_pass);
	if (reference.valid) {
		if (QueueParticleLight(a_pass, reference))
			return !(settings.EnableParticleLightsCulling && reference.config.cull);
	}
	return true;
}

void LightLimitFix::AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData)
{
	particleLightCount = 0;
	if (!settings.EnableParticleLights)
		return;

	std::unique_lock lock{ particleLightsMutex };

	currentParticleLights.clear();
	std::swap(currentParticleLights, queuedParticleLights);

	auto& effects11 = globals::features::effects11;

	for (const auto& pl : currentParticleLights) {
		if (a_lightsData.size() >= MAX_LIGHTS)
			break;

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

template <int N>
void LightLimitFix::Hooks::BSBatchRenderer_RenderPassImmediately<N>::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	if (globals::features::lightLimitFix.CheckParticleLights(a_pass, a_technique))
		func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

void LightLimitFix::Hooks::BSGeometry_Destroy::thunk(RE::BSGeometry* This)
{
	{
		std::unique_lock lock{ globals::features::lightLimitFix.particleLightsMutex };
		globals::features::lightLimitFix.vertexColorCache.erase(This);
	}
	func(This);
}

namespace
{
	struct LocalShadowRenderInfo
	{
		uint32_t engineSlice = UINT32_MAX;
		uint32_t maskIndex = LightLimitFix::NO_SHADOW_MASK_INDEX;
		int32_t renderTarget = -1;
		float biasScale = 0.0f;
		DirectX::XMFLOAT4X4 lightTransform{};
		bool parabolic = false;
		bool frustum = false;
		uint32_t maps = 0;         // shadowMapCount
		float spotFalloff = 0.0f;  // a frustum light's falloff
	};

	/** @brief Typeless parent of a cache format, which is always R16_UNORM or R32_FLOAT. */
	DXGI_FORMAT GetTypelessCacheFormat(DXGI_FORMAT a_cacheFormat)
	{
		assert(a_cacheFormat == DXGI_FORMAT_R16_UNORM || a_cacheFormat == DXGI_FORMAT_R32_FLOAT);
		return a_cacheFormat == DXGI_FORMAT_R16_UNORM ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
	}

	bool ReadLocalShadowRenderInfo(RE::BSShadowLight* a_light, LocalShadowRenderInfo& a_info)
	{
		auto& runtimeData = a_light->GetRuntimeData();
		if (runtimeData.shadowmapDescriptors.empty())
			return false;
		auto& descriptor = runtimeData.shadowmapDescriptors[0];
		a_info.engineSlice = descriptor.shadowmapIndex;
		a_info.renderTarget = static_cast<int32_t>(descriptor.renderTarget);
		a_info.maskIndex = runtimeData.maskIndex;
		a_info.biasScale = runtimeData.shadowBiasScale;
		static_assert(sizeof(a_info.lightTransform) == sizeof(descriptor.lightTransform));
		std::memcpy(&a_info.lightTransform, &descriptor.lightTransform, sizeof(a_info.lightTransform));
		a_info.parabolic = a_light->GetIsParabolicLight();
		a_info.frustum = a_light->GetIsFrustumLight();
		a_info.maps = a_light->shadowMapCount;
		if (a_info.frustum)
			a_info.spotFalloff = static_cast<RE::BSShadowFrustumLight*>(a_light)->GetShadowFrustumLightRuntimeData().falloff;
		return true;
	}

	/** @brief The same from the casters' light set (native's render side). */
	bool ReadLocalShadowRenderInfo(const DCLF::Features::Shadows::Native::ShadowLight& a_light, LocalShadowRenderInfo& a_info)
	{
		using DCLF::Features::Shadows::Native::LightKind;
		if (a_light.descriptors.empty())
			return false;
		const auto& descriptor = a_light.descriptors[0];
		a_info.engineSlice = descriptor.slice;
		a_info.renderTarget = descriptor.target;
		a_info.maskIndex = a_light.maskIndex;
		a_info.biasScale = a_light.biasScale;
		static_assert(sizeof(a_info.lightTransform) == sizeof(descriptor.lightTransform));
		std::memcpy(&a_info.lightTransform, descriptor.lightTransform.data(), sizeof(a_info.lightTransform));
		a_info.parabolic = a_light.kind == LightKind::Parabolic;
		a_info.frustum = a_light.kind == LightKind::Frustum;
		a_info.maps = a_light.maps;
		a_info.spotFalloff = a_light.spotFalloff;
		return true;
	}
}

uint32_t LightLimitFix::GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight)
{
	return a_shadowLight ? a_shadowLight->GetRuntimeData().maskIndex : NO_SHADOW_MASK_INDEX;
}

float LightLimitFix::GetLightLODDimmer(float a_distanceSquared)
{
	static float& lightFadeStart = *reinterpret_cast<float*>(REL::RelocationID(527668, 414582).address());
	static float& lightFadeEnd = *reinterpret_cast<float*>(REL::RelocationID(527669, 414583).address());

	if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
		return 1.0f;
	return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
}

bool LightLimitFix::IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight)
{
	if (GetShadowMaskIndex(a_shadowLight) >= SHADOW_MASK_CHANNEL_COUNT)
		return false;
	// RemoveLight nulls a light's accumulator entries without resetting maskIndex, so a re-added light keeps a stale channel.
	const auto& accumulated = a_shadowSceneNode->GetRuntimeData().shadowLightsAccum;
	return std::find(accumulated.begin(), accumulated.end(), a_shadowLight) != accumulated.end();
}

void LightLimitFix::TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight)
{
	AssignShadowMask(a_light, GetShadowMaskIndex(a_shadowLight));
}

void LightLimitFix::AssignShadowMask(LightData& a_light, uint32_t a_maskIndex)
{
	if (a_maskIndex < SHADOW_MASK_CHANNEL_COUNT) {
		a_light.shadowMaskIndex = a_maskIndex;
		a_light.lightFlags.set(LightFlags::Shadow);
	}
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindLocalShadowCaster(RE::BSShadowLight* a_light)
{
	if (auto it = localShadowCasterLookup.find(a_light); it != localShadowCasterLookup.end() && it->second < localShadowCasters.size())
		return &localShadowCasters[it->second];
	return nullptr;
}

uint32_t LightLimitFix::GetEngineLocalShadowBudget()
{
	static const auto& sunShadowSkipped = *reinterpret_cast<const uint8_t*>(REL::RelocationID(528095, 415040).address());
	return sunShadowSkipped ? SHADOW_MASK_CHANNEL_COUNT : SHADOW_MASK_CHANNEL_COUNT - 1;
}

bool LightLimitFix::TrackLocalShadowCasters()
{
	if (!loaded)
		return false;

	if (localShadowOnGraph)
		FollowLocalShadowGraph();
	if (!IsLocalShadowCacheActive())
		return false;

	// Native's render half: the inputs its game half took, with the snapshot's camera. Otherwise read now.
	static std::vector<CapturedActor> actorsNow;
	static std::vector<CapturedShadowLight> lightsNow;
	const std::vector<CapturedActor>* actors = &actorsNow;
	const std::vector<CapturedShadowLight>* shadowLights = &lightsNow;
	bool hasCamera = false;
	RE::NiTransform cameraWorld;
	RE::NiFrustum cameraFrustum;
	bool blendInputs = false;
	if (const auto& prepared = RenderGraph::Engine::Native::Scene::Current(); prepared.valid && prepared.pointLights && prepared.pointLights->casterInputs) {
		actors = &prepared.pointLights->actors;
		shadowLights = &prepared.pointLights->shadowLights;
		// The lights and actors where they are drawn this render, so the caster selection follows the drawn scene.
		blendInputs = SyncLightTrack(*prepared.pointLights);
		// The render frame's camera: the snapshot's, turned by late look.
		if (const auto* view = &Snapshot::FrameCamera::View(); view->valid) {
			hasCamera = true;
			cameraWorld.rotate = view->rotation;
			cameraWorld.translate = view->position;
			cameraWorld.scale = 1.0f;
			cameraFrustum = view->frustum;
		}
	} else {
		auto smState = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState);
		if (!smState || !smState->shadowSceneNode[0])
			return false;
		ReadCasterInputs(smState->shadowSceneNode[0], actorsNow, lightsNow);
		if (const auto* camera = CS_ENGINE_READ(Camera, RecordTime, RE::Main::WorldRootCamera())) {
			hasCamera = true;
			cameraWorld = camera->world;
			cameraFrustum = camera->GetRuntimeData2().viewFrustum;
		}
	}

	ZoneScoped;

	localShadowFrame++;
	const uint32_t frame = localShadowFrame;

	if (frame == 1) {
		auto eyePosition = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		localShadowCameraPosition = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	localShadowActors.clear();
	localShadowActorHistoryNext.clear();
	for (const auto& actor : *actors) {
		// The speed is the captured positions' (a step's travel); the place is where the body is drawn.
		float speed = 0.0f;
		if (auto it = localShadowActorHistory.find(actor.formID); it != localShadowActorHistory.end())
			speed = std::min(it->second.GetDistance(actor.position), LOCAL_SHADOW_ACTOR_MAX_SPEED);
		localShadowActorHistoryNext.insert_or_assign(actor.formID, actor.position);
		if (actor.dead && speed < LOCAL_SHADOW_ACTOR_REST_SPEED)
			continue;
		localShadowActors.push_back({ blendInputs ? BlendedPosition(kActorKey | actor.formID, actor.position) : actor.position, speed });
	}
	std::swap(localShadowActorHistory, localShadowActorHistoryNext);

	RE::NiFrustumPlanes viewFrustum{};
	if (hasCamera)
		Util::ComputeFrustumPlanes(viewFrustum, cameraFrustum, cameraWorld);
	// The rotation takes the camera from UpdateCamera, which no hook sees while the cache follows Drawcall Limit Fix.
	if (hasCamera && localShadowFollowsDCLF)
		localShadowCameraPosition = cameraWorld.translate;

	for (const auto& entry : *shadowLights) {
		auto* light = entry.light;
		auto* niLight = entry.niLight;

		LocalShadowCaster* caster = FindLocalShadowCaster(light);
		if (!caster) {
			localShadowCasterLookup[light] = static_cast<uint32_t>(localShadowCasters.size());
			caster = &localShadowCasters.emplace_back();
			caster->light = light;
		}

		const RE::NiPoint3 position = blendInputs ? BlendedPosition(LightKey(light), entry.position) : entry.position;
		const float teleportDistance = std::max(LOCAL_SHADOW_TELEPORT_DISTANCE, entry.radius * LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION);
		const bool teleported = caster->lastRenderedFrame != 0 &&
		                        caster->renderedPosition.GetSquaredDistance(position) > teleportDistance * teleportDistance;
		if (caster->niLight != niLight || teleported) {
			const int32_t slice = caster->slice;
			*caster = LocalShadowCaster{};
			caster->light = light;
			caster->slice = slice;
		}
		caster->niLight = niLight;

		caster->lastSeenFrame = frame;
		caster->position = position;
		caster->rotation = entry.rotation;
		caster->radius = entry.radius;
		caster->hidden = entry.hidden;
		if (!hasCamera || Util::IsSphereInFrustum(viewFrustum, caster->position, caster->radius))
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

void LightLimitFix::ScheduleLocalShadowCasters()
{
	localShadowAllowed.clear();
	localShadowSelecting = false;

	if (!TrackLocalShadowCasters())
		return;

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

	static eastl::vector<uint32_t> order;
	static eastl::vector<uint32_t> newcomers;
	order.clear();
	newcomers.clear();
	bool needsSweep = false;
	for (uint32_t i = 0; i < localShadowCasters.size(); i++) {
		auto& caster = localShadowCasters[i];
		caster.score = -1.0f;
		caster.importance = caster.radius / std::max(caster.position.GetDistance(localShadowCameraPosition), caster.radius);
		if (caster.hidden || caster.radius <= 0.0f)
			continue;
		if (caster.lastEvaluatedFrame == 0 || frame - caster.lastEvaluatedFrame > LOCAL_SHADOW_SWEEP_INTERVAL)
			needsSweep = true;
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

		if (frame < caster.rejectUntilFrame && !(moved && caster.rejectStreak <= 1))
			continue;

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

	localShadowEngineBudget = GetEngineLocalShadowBudget();
	size_t engineCapacity = localShadowEngineBudget;
	// The engine stops evaluating lights once its budget fills, so a sweep leaves one channel free to reach every light.
	if (needsSweep && order.size() >= engineCapacity && engineCapacity > 1)
		engineCapacity--;
	const size_t allowedCount = std::min<size_t>(order.size(), engineCapacity);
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

	for (size_t i = 0; i < allowedCount; i++)
		localShadowAllowed.push_back(localShadowCasters[order[i]].light);

	localShadowSelecting = true;
}

bool LightLimitFix::FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result)
{
	if (!localShadowSelecting || !a_light)
		return a_result;

	if (a_camera)
		localShadowCameraPosition = a_camera->world.translate;

	auto* caster = FindLocalShadowCaster(a_light);
	if (!caster)
		return a_result;

	caster->lastEvaluatedFrame = localShadowFrame;
	if (a_result)
		caster->lastEligibleFrame = localShadowFrame;

	if (!a_result)
		return false;

	for (auto allowed : localShadowAllowed) {
		if (allowed == a_light)
			return true;
	}
	return false;
}

void LightLimitFix::ReleaseLocalShadowResources()
{
	if (localShadowCache || localShadowBuffer) {
		ID3D11ShaderResourceView* nullViews[2] = {};
		globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(nullViews), nullViews);
	}
	localShadowCache = nullptr;
	localShadowBuffer = nullptr;
	localShadowCacheSlots = 0;
	localShadowRequestedSlots = 0;
	localShadowCacheResolution = 0;
	localShadowEngineResolution = 0;
	localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	localShadowSliceOwner.clear();
	for (auto& caster : localShadowCasters) {
		caster.slice = -1;
		caster.lastRenderedFrame = 0;
	}
}

void LightLimitFix::FollowLocalShadowGraph()
{
	const auto shape = ORGLocalShadows::Get().Adopted();
	if (shape.slots == localShadowCacheSlots && shape.resolution == localShadowCacheResolution && shape.engineResolution == localShadowEngineResolution &&
		shape.engineSlices == localShadowEngineSlices)
		return;
	localShadowCacheSlots = shape.slots;
	localShadowRequestedSlots = shape.slots;
	localShadowCacheResolution = shape.resolution;
	localShadowEngineResolution = shape.engineResolution;
	localShadowEngineSlices = shape.engineSlices;
	localShadowCacheFormat = shape.slots ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_UNKNOWN;
	localShadowSliceOwner.assign(shape.slots, nullptr);
	for (auto& caster : localShadowCasters) {
		caster.slice = -1;
		caster.lastRenderedFrame = 0;
	}
	if (shape.slots)
		logger::info("[LLF] Local shadow cache: {} slots at {}x{} (R32_FLOAT), engine shadow maps {}x{} ({} slices), render graph copy, from the adopted frame revision",
			shape.slots, shape.resolution, shape.resolution, shape.engineResolution, shape.engineResolution, shape.engineSlices);
	else
		logger::info("[LLF] Local shadow cache: off in the adopted frame revision");
}

void LightLimitFix::EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps)
{
	D3D11_TEXTURE2D_DESC engineDesc{};
	a_engineShadowMaps->GetDesc(&engineDesc);

	const uint32_t engineResolution = std::max(engineDesc.Width, 1u);
	const uint32_t cacheResolution = LocalShadowResolutionFor(settings.LocalShadowResolution.Get(), engineResolution);
	const uint32_t requestedSlots = LocalShadowSlotsFor(settings.LocalShadowSlots.Get());

	auto device = globals::d3d::device;

	DXGI_FORMAT cacheFormat = DXGI_FORMAT_R32_FLOAT;
	if (engineDesc.Format == DXGI_FORMAT_R16_TYPELESS || engineDesc.Format == DXGI_FORMAT_D16_UNORM || engineDesc.Format == DXGI_FORMAT_R16_UNORM) {
		UINT formatSupport = 0;
		if (SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &formatSupport)) && (formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
			cacheFormat = DXGI_FORMAT_R16_UNORM;
	}

	// A typed depth format (D16_UNORM, D32_FLOAT) cannot be copied into a color format, only its typeless parent can.
	localShadowDirectCopy = cacheResolution == engineResolution && engineDesc.Height == engineDesc.Width &&
	                        (engineDesc.Format == cacheFormat || engineDesc.Format == GetTypelessCacheFormat(cacheFormat));
	localShadowEngineMipLevels = std::max(engineDesc.MipLevels, 1u);
	localShadowEngineSlices = engineDesc.ArraySize;

	// Without LocalShadowCopyCS a downsampled cache can never be filled, so don't hold its memory
	if (!localShadowDirectCopy && !EnsureLocalShadowCopyShader()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	const uint32_t renderFrame = globals::state->frameCount;
	const bool retryDue = !localShadowCache && renderFrame - localShadowAllocFailedFrame >= LOCAL_SHADOW_ALLOC_RETRY_FRAMES;
	if (!retryDue && requestedSlots == localShadowRequestedSlots && cacheResolution == localShadowCacheResolution && engineResolution == localShadowEngineResolution && cacheFormat == localShadowCacheFormat)
		return;

	ReleaseLocalShadowResources();

	uint32_t slots = requestedSlots;

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = cacheResolution;
	texDesc.Height = cacheResolution;
	texDesc.MipLevels = 1;
	texDesc.Format = cacheFormat;
	texDesc.SampleDesc.Count = 1;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	ID3D11Texture2D* cacheTexture = nullptr;
	while (true) {
		texDesc.ArraySize = slots;
		cacheTexture = nullptr;
		if (SUCCEEDED(device->CreateTexture2D(&texDesc, nullptr, &cacheTexture)) && cacheTexture)
			break;
		cacheTexture = nullptr;
		if (slots <= MIN_LOCAL_SHADOW_SLOTS)
			break;
		slots = std::max(slots / 2, MIN_LOCAL_SHADOW_SLOTS);
	}

	localShadowRequestedSlots = requestedSlots;
	localShadowCacheResolution = cacheResolution;
	localShadowEngineResolution = engineResolution;
	localShadowCacheFormat = cacheFormat;

	if (!cacheTexture) {
		localShadowAllocFailedFrame = renderFrame;
		logger::warn("[LLF] Local shadow cache: could not allocate {} slots at {}x{}; using the game's shadow masks instead", requestedSlots, cacheResolution, cacheResolution);
		return;
	}

	localShadowCache = eastl::make_unique<Texture2D>(cacheTexture, ORGLocalShadows::kCacheId.data());

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = cacheFormat;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	srvDesc.Texture2DArray.MostDetailedMip = 0;
	srvDesc.Texture2DArray.MipLevels = 1;
	srvDesc.Texture2DArray.FirstArraySlice = 0;
	srvDesc.Texture2DArray.ArraySize = slots;
	localShadowCache->CreateSRV(srvDesc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = cacheFormat;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
	uavDesc.Texture2DArray.MipSlice = 0;
	uavDesc.Texture2DArray.FirstArraySlice = 0;
	uavDesc.Texture2DArray.ArraySize = slots;
	localShadowCache->CreateUAV(uavDesc);

	D3D11_BUFFER_DESC bufferDesc{};
	bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
	bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bufferDesc.StructureByteStride = sizeof(LocalShadowData);
	bufferDesc.ByteWidth = slots * sizeof(LocalShadowData);

	D3D11_SHADER_RESOURCE_VIEW_DESC bufferSrvDesc{};
	bufferSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	bufferSrvDesc.Buffer.FirstElement = 0;
	bufferSrvDesc.Buffer.NumElements = slots;

	localShadowBuffer = eastl::make_unique<Buffer>(bufferDesc, nullptr, ORGLocalShadows::kDataId.data());
	localShadowBuffer->CreateSRV(bufferSrvDesc);

	localShadowSliceOwner.assign(slots, nullptr);
	localShadowCacheSlots = slots;

	logger::info("[LLF] Local shadow cache: {} slots (requested {}) at {}x{} ({}), engine shadow maps {}x{} (format {}, {} slices), {}", slots, requestedSlots, cacheResolution, cacheResolution,
		cacheFormat == DXGI_FORMAT_R16_UNORM ? "R16_UNORM" : "R32_FLOAT", engineResolution, engineResolution, static_cast<uint32_t>(engineDesc.Format), engineDesc.ArraySize,
		localShadowDirectCopy ? "direct copy" : "compute copy");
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
	return !IsLocalShadowCasterInView(*a_owner, a_frame) || a_owner->hidden || a_owner->radius <= 0.0f || a_frame < a_owner->rejectUntilFrame;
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

void LightLimitFix::CopyLocalShadowMaps()
{
	localShadowStatRendered = 0;
	localShadowStatCached = 0;

	// Native's render side reads the casters' light set; the engine's lights are read otherwise.
	const auto* lightSet = DCLF::Features::Shadows::Native::RenderSet();
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto* smState = lightSet ? nullptr : CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState);
	auto* shadowSceneNode = smState ? smState->shadowSceneNode[0] : nullptr;
	if (!renderer || (!lightSet && !shadowSceneNode))
		return;

	auto& depthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	if (!depthStencil.texture || !depthStencil.depthSRV)
		return;

	// On the render graph the cache is the adopted revision's. D3D11 makes its own in the frame.
	auto& graphShadows = ORGLocalShadows::Get();
	if (localShadowOnGraph) {
		FollowLocalShadowGraph();
		if (!localShadowCacheSlots)
			return;
	} else {
		EnsureLocalShadowResources(depthStencil.texture);
		if (!localShadowCache || !localShadowBuffer || (!localShadowDirectCopy && (!localShadowCopyCS || !localShadowCopyCB)))
			return;
	}
	localShadowFrameCopies.clear();

	const uint32_t frame = localShadowFrame;
	const uint32_t scale = std::max(localShadowEngineResolution / localShadowCacheResolution, 1u);
	assert(std::has_single_bit(scale));

	static Util::OnceFlag loggedMapping;

	const uint32_t engineSliceCount = std::min(ENGINE_SHADOW_MAP_SLICES, localShadowEngineSlices);

	struct PendingLocalShadowCopy
	{
		RE::BSShadowLight* light;
		LocalShadowCaster* caster;
		LocalShadowRenderInfo info;
	};
	static eastl::vector<PendingLocalShadowCopy> pending;
	pending.clear();
	uint32_t sliceClaims[ENGINE_SHADOW_MAP_SLICES] = {};

	// The lights whose shadow maps this frame drew: Drawcall Limit Fix's views while the cache follows it, else the engine's selection.
	struct DrawnLight
	{
		RE::BSShadowLight* light;
		const LocalShadowDrawnView* view;  // DCLF's, which names the target and slice it drew into
	};
	static eastl::vector<DrawnLight> drawn;
	drawn.clear();
	if (localShadowFollowsDCLF) {
		for (const auto& view : localShadowDrawnViews)
			drawn.push_back({ view.light, &view });
	} else if (shadowSceneNode) {
		auto& runtimeData = shadowSceneNode->GetRuntimeData();
		auto* sunLight = static_cast<RE::BSShadowLight*>(runtimeData.sunShadowDirLight);
		for (auto& entry : runtimeData.activeShadowLights) {
			auto* light = entry.get();
			if (light && light != sunLight && IsShadowMapRendered(shadowSceneNode, light))
				drawn.push_back({ light, nullptr });
		}
	}

	for (const auto& entry : drawn) {
		auto* light = entry.light;
		auto* caster = FindLocalShadowCaster(light);
		if (!caster || caster->lastRenderedFrame == frame)
			continue;

		// The projection and bias are the light's own. DCLF draws its views with the engine's camera, into the slice it names.
		LocalShadowRenderInfo info{};
		if (lightSet) {
			const auto* captured = lightSet->Find(light);
			if (!captured || !ReadLocalShadowRenderInfo(*captured, info))
				continue;
		} else if (!ReadLocalShadowRenderInfo(light, info))
			continue;
		if (entry.view) {
			info.renderTarget = static_cast<int32_t>(entry.view->target);
			info.engineSlice = entry.view->slice;
		}

		if (info.renderTarget != static_cast<int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS))
			continue;

		if (info.engineSlice >= engineSliceCount) {
			static Util::FrameThrottle missingSliceLog{ LOCAL_SHADOW_LOG_INTERVAL_FRAMES };
			if (missingSliceLog.Ready(frame))
				logger::debug("[LLF] Shadow caster without a usable engine slice (shadowmapIndex {}, maskIndex {}, renderTarget {})", info.engineSlice, info.maskIndex, info.renderTarget);
			continue;
		}
		if (loggedMapping.First())
			logger::info("[LLF] Local shadow slice mapping: shadowmapIndex {}, maskIndex {}, renderTarget {}, parabolic {}, shadowMapCount {}", info.engineSlice, info.maskIndex, info.renderTarget, info.parabolic, info.maps);

		sliceClaims[info.engineSlice]++;
		pending.push_back({ light, caster, info });
	}

	for (auto& entry : pending) {
		auto* light = entry.light;
		auto* caster = entry.caster;
		const auto& info = entry.info;
		const uint32_t engineSlice = info.engineSlice;

		if (sliceClaims[engineSlice] > 1) {
			static Util::FrameThrottle collisionLog{ LOCAL_SHADOW_LOG_INTERVAL_FRAMES };
			if (collisionLog.Ready(frame))
				logger::debug("[LLF] Engine shadow slice {} claimed by {} casters this frame; skipping the copy", engineSlice, sliceClaims[engineSlice]);
			continue;
		}

		if (caster->slice < 0) {
			caster->slice = AcquireLocalShadowSlice(light, frame);
			if (caster->slice < 0) {
				caster->slotDeniedFrame = frame;
				continue;
			}
		}
		localShadowFrameCopies.push_back({ engineSlice, static_cast<uint32_t>(caster->slice) });

		DirectX::XMMATRIX projection = DirectX::XMLoadFloat4x4(&info.lightTransform);
		DirectX::XMStoreFloat4x4(&caster->shadowProj, projection);

		uint32_t type = LOCAL_SHADOW_TYPE_SPOT;
		float spotFalloff = LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF;
		if (info.parabolic) {
			type = info.maps == 2 ? LOCAL_SHADOW_TYPE_OMNI : LOCAL_SHADOW_TYPE_HEMISPHERE;
		} else if (info.frustum) {
			if (std::isfinite(info.spotFalloff) && info.spotFalloff > 0.0f)
				spotFalloff = info.spotFalloff;
		}

		const float biasTexelScale = static_cast<float>(scale);
		caster->shadowParams = { static_cast<float>(type), caster->radius, info.biasScale * LOCAL_SHADOW_DEPTH_BIAS * biasTexelScale, 1.0f };
		caster->shadowParams2 = { spotFalloff, 0.0f, 0.0f, 0.0f };
		if (caster->lastRenderedFrame != 0)
			caster->intervalEma += LOCAL_SHADOW_INTERVAL_EMA_WEIGHT * (std::min(static_cast<float>(frame - caster->lastRenderedFrame), LOCAL_SHADOW_INTERVAL_EMA_MAX) - caster->intervalEma);
		else
			caster->shadowReadyFrame = frame;
		caster->lastRenderedFrame = frame;
		caster->renderedPosition = caster->position;
		caster->renderedRotation = caster->rotation;
		caster->rejectStreak = 0;
		localShadowStatRendered++;
	}

	if (localShadowStatRendered < localShadowEngineBudget) {
		for (auto* allowed : localShadowAllowed) {
			auto* caster = FindLocalShadowCaster(allowed);
			if (!caster || caster->lastRenderedFrame == frame || caster->slotDeniedFrame == frame)
				continue;
			caster->rejectStreak = std::min(caster->rejectStreak + 1, LOCAL_SHADOW_REJECT_MAX_STREAK);
			caster->rejectUntilFrame = frame + std::min(LOCAL_SHADOW_REJECT_BASE_FRAMES << caster->rejectStreak, LOCAL_SHADOW_REJECT_MAX_FRAMES);
		}
	}

	const auto& eye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	// The update's seconds: native's game step (0 on a repeated snapshot, summed over dropped ones), guest's read now.
	float frameTime = 0.0f;
	if (lightSet)
		frameTime = std::clamp(Snapshot::GameStep(), 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME);
	else if (globals::game::deltaTime)
		frameTime = std::clamp(CS_ENGINE_READ(Timer, RecordTime, Simulation::Lane::FrameSeconds()), 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME);
	// Unwritten slots are zero; no light flagged LocalShadow points at them.
	localShadowFrameData.assign(localShadowCacheSlots, LocalShadowData{});
	for (auto& caster : localShadowCasters) {
		if (caster.slice < 0 || caster.lastRenderedFrame == 0 || static_cast<uint32_t>(caster.slice) >= localShadowCacheSlots)
			continue;
		LocalShadowData data{};
		data.ShadowProj = caster.shadowProj;
		for (int column = 0; column < 4; column++)
			data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(eye.x) * caster.shadowProj.m[0][column] + static_cast<double>(eye.y) * caster.shadowProj.m[1][column] + static_cast<double>(eye.z) * caster.shadowProj.m[2][column] + static_cast<double>(caster.shadowProj.m[3][column]));
		data.Params = caster.shadowParams;
		if (static_cast<uint32_t>(caster.shadowParams.x) != LOCAL_SHADOW_TYPE_SPOT)
			data.Params.w = GetLocalShadowFadeIn(caster, frame);
		data.Params2 = caster.shadowParams2;
		if (caster.dynamic) {
			const float expectedInterval = std::max(caster.intervalEma, static_cast<float>(frame - caster.lastRenderedFrame) + 1.0f);
			data.Params2.y = std::min((expectedInterval - 1.0f) * (caster.actorSpeed + LOCAL_SHADOW_ANIMATION_SPEED * frameTime), LOCAL_SHADOW_MAX_SLACK);
		}
		data.Origin = { eye.x, eye.y, eye.z, 0.0f };
		localShadowFrameData[caster.slice] = data;
		localShadowStatCached++;
	}

	// The frame's description goes to the path that holds the cache.
	if (!localShadowOnGraph) {
		// Engine target fields can be tripwire handles: the D3D11 copy goes through DXVK, which takes the wrapped objects.
		CommitLocalShadowFrameD3D11(RenderGraph::Engine::Tripwire::Unwrap(depthStencil.texture), RenderGraph::Engine::Tripwire::Unwrap(depthStencil.depthSRV));
		return;
	}
	std::array<ORGLocalShadows::Copy, ORGLocalShadows::kMaxCopies> copies{};
	const size_t copyCount = std::min(localShadowFrameCopies.size(), copies.size());
	for (size_t i = 0; i < copyCount; ++i)
		copies[i] = { localShadowFrameCopies[i].sourceSlice, localShadowFrameCopies[i].targetSlot };
	graphShadows.SetFrame({ copies.data(), copyCount }, std::as_bytes(std::span(localShadowFrameData.data(), localShadowFrameData.size())));
}

void LightLimitFix::CommitLocalShadowFrameD3D11(ID3D11Texture2D* a_engineShadowMaps, ID3D11ShaderResourceView* a_engineShadowMapsSRV)
{
	auto context = globals::d3d::context;
	const bool profileCopies = !localShadowFrameCopies.empty();
	if (profileCopies)
		globals::profiler->BeginPass("LightLimitFix::LocalShadowCopy");
	if (localShadowDirectCopy) {
		for (const auto& copy : localShadowFrameCopies)
			context->CopySubresourceRegion(localShadowCache->resource.get(), D3D11CalcSubresource(0, copy.targetSlot, 1), 0, 0, 0,
				a_engineShadowMaps, D3D11CalcSubresource(0, copy.sourceSlice, localShadowEngineMipLevels), nullptr);
	} else if (!localShadowFrameCopies.empty()) {
		const uint32_t scale = std::max(localShadowEngineResolution / localShadowCacheResolution, 1u);
		const uint32_t threadsPerTexel = std::min(scale, LOCAL_SHADOW_COPY_GROUP_SIZE);
		const uint32_t groups = (localShadowCacheResolution * threadsPerTexel + LOCAL_SHADOW_COPY_GROUP_SIZE - 1) / LOCAL_SHADOW_COPY_GROUP_SIZE;

		ID3D11ShaderResourceView* srv = a_engineShadowMapsSRV;
		ID3D11UnorderedAccessView* uav = localShadowCache->uav.get();
		ID3D11Buffer* buffer = localShadowCopyCB->CB();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetConstantBuffers(0, 1, &buffer);
		context->CSSetShader(localShadowCopyCS, nullptr, 0);

		for (const auto& copy : localShadowFrameCopies) {
			LocalShadowCopyCB copyData{ copy.sourceSlice, copy.targetSlot, scale, localShadowCacheResolution };
			localShadowCopyCB->Update(copyData);
			context->Dispatch(groups, groups, 1);
		}

		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetShaderResources(0, 1, &nullSrv);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		context->CSSetShader(nullptr, nullptr, 0);
	}
	if (profileCopies)
		globals::profiler->EndPass();

	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(localShadowBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	std::memcpy(mapped.pData, localShadowFrameData.data(), localShadowFrameData.size() * sizeof(LocalShadowData));
	context->Unmap(localShadowBuffer->resource.get(), 0);
}

void LightLimitFix::BindLocalShadowResources()
{
	ID3D11ShaderResourceView* views[2] = { GetLocalShadowDataSRV(), GetLocalShadowCacheSRV() };
	if (!views[0] || !views[1])
		return;
	globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(views), views);
}

ID3D11ShaderResourceView* LightLimitFix::GetLocalShadowDataSRV() const
{
	if (localShadowOnGraph)
		return ORGLocalShadows::Get().GetDataSRV();
	return localShadowBuffer ? localShadowBuffer->srv.get() : nullptr;
}

ID3D11ShaderResourceView* LightLimitFix::GetLocalShadowCacheSRV() const
{
	if (localShadowOnGraph)
		return ORGLocalShadows::Get().GetCacheSRV();
	return localShadowCache ? localShadowCache->srv.get() : nullptr;
}

bool LightLimitFix::EnsureLocalShadowCopyShader()
{
	if (!localShadowCopyCSCompiled) {
		localShadowCopyCSCompiled = true;
		std::vector<std::pair<const char*, const char*>> defines;
		localShadowCopyCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\LocalShadowCopyCS.hlsl", defines, "cs_5_0");
		if (!localShadowCopyCB)
			localShadowCopyCB = new ConstantBuffer(ConstantBufferDesc<LocalShadowCopyCB>(), "LightLimitFix::LocalShadowCopyCB");
	}
	return localShadowCopyCS && localShadowCopyCB;
}

void LightLimitFix::EarlyPrepass()
{
	// The graph's cache follows the adopted revision, which turns it off by itself.
	if (localShadowOnGraph ? !localShadowHooksInstalled : !IsLocalShadowsEnabled()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "LightLimitFix Local Shadows");
	globals::state->BeginPerfEvent("LightLimitFix Local Shadows");
	if (localShadowFollowsDCLF)
		FollowDCLFShadowViews();
	CopyLocalShadowMaps();
	BindLocalShadowResources();
	globals::state->EndPerfEvent();
}

void LightLimitFix::FollowDCLFShadowViews()
{
	localShadowDrawnViews.clear();
	if (!TrackLocalShadowCasters())
		return;
	namespace Integration = DCLF::Integrations::LightLimitFix;
	static std::vector<Integration::LocalShadowView> views;
	Integration::DrawnLocalShadowViews(views);
	const uint32_t frame = localShadowFrame;
	for (const auto& view : views) {
		auto* light = const_cast<RE::BSShadowLight*>(view.light);
		auto* caster = FindLocalShadowCaster(light);
		// A light the scene node no longer lists has no caster to cache.
		if (!caster)
			continue;
		caster->lastEvaluatedFrame = frame;
		caster->lastEligibleFrame = frame;
		localShadowDrawnViews.push_back({ light, view.target, view.slice });
	}
	// No hook sees the engine's range test, so a light whose sphere is on screen counts as in range.
	for (auto& caster : localShadowCasters) {
		if (caster.lastOnScreenFrame != frame)
			continue;
		caster.lastEvaluatedFrame = frame;
		caster.lastEligibleFrame = frame;
	}
}

void LightLimitFix::Hooks::CalculateActiveShadowCasterLights::thunk()
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	lightLimitFix.ScheduleLocalShadowCasters();
	func();
	lightLimitFix.localShadowSelecting = false;
}

void LightLimitFix::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	lightLimitFix.localShadowFirstPersonPass = lightLimitFix.IsLocalShadowCacheActive();
	func(a1, a2);
	lightLimitFix.localShadowFirstPersonPass = false;
}

bool LightLimitFix::Hooks::BSShadowParabolicLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	const bool result = func(This, a_camera);
	return globals::features::lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

bool LightLimitFix::Hooks::BSShadowFrustumLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	const bool result = func(This, a_camera);
	return globals::features::lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

void LightLimitFix::Hooks::Install()
{
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);

	stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
	stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A));
	stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));

	stl::write_thunk_call<RenderPass1>(REL::RelocationID(100877, 107673).address() + REL::Relocate(0x1E5, 0x1EE));
	stl::write_thunk_call<RenderPass2>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
	stl::write_thunk_call<RenderPass3>(REL::RelocationID(100871, 107667).address() + REL::Relocate(0xEE, 0xED));
	// SE's RenderPersistentPassList calls the RenderPass3 function; only AE inlines the draw loop.
	if (REL::Module::IsAE()) {
		if (const auto persistentPassCall = FindPersistentPassListDrawCall(); persistentPassCall && SKSE::GetTrampoline().free_size() >= 14)
			stl::write_thunk_call<RenderPass4>(persistentPassCall);
		else
			logger::warn("[LLF] Persistent pass list hook not installed; particle lights inside alpha groups will not be detected");
	}
	stl::detour_thunk<BSGeometry_Destroy>(REL::RelocationID(69535, 70936));

	logger::info("[LLF] Installed hooks");
}

void LightLimitFix::Hooks::InstallLocalShadows(bool a_rotation)
{
	if (a_rotation) {
		stl::detour_thunk<CalculateActiveShadowCasterLights>(REL::RelocationID(100419, 107137));
		stl::write_vfunc<0x10, BSShadowParabolicLight_UpdateCamera>(RE::VTABLE_BSShadowParabolicLight[0]);
		stl::write_vfunc<0x10, BSShadowFrustumLight_UpdateCamera>(RE::VTABLE_BSShadowFrustumLight[0]);
	}
	stl::detour_thunk<Main_RenderFirstPersonView>(REL::RelocationID(100411, 107129));

	logger::info("[LLF] Installed local shadow hooks ({})", a_rotation ? "with the caster rotation" : "following Drawcall Limit Fix's shadow views");
}

#undef I18N_KEY_PREFIX
