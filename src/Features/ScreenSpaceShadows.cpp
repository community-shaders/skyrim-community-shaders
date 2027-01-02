#include "ScreenSpaceShadows.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/LightLimitFix.h"
#include "Features/ScreenSpaceShadows/LocalContactShadows.h"
#include "Features/ScreenSpaceShadows/ScreenSpaceShadowsPasses.h"
#include "I18n/I18n.h"
#include "RenderGraph/Frame/Variables.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.screen_space_shadows."

#pragma warning(push)
#pragma warning(disable: 4838 4244)
#include "ScreenSpaceShadows/bend_sss_cpu.h"
#pragma warning(pop)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::BendSettings,
	Enable,
	SampleCount,
	SurfaceThickness,
	BilinearThreshold,
	ShadowContrast)

ScreenSpaceShadows::ScreenSpaceShadows()
{
	CS_BIND_SETTINGS("ScreenSpaceShadows", bendSettings, Enable, SampleCount);
	CS_BIND_SETTINGS("ScreenSpaceShadows", localContact, LocalContactEnable, LocalContactStrength);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::LocalContactSettings,
	LocalContactEnable,
	LocalContactStrength)

void ScreenSpaceShadows::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable"), bendSettings.Enable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable screen-space contact shadows from the sun/moon direction."));

	Util::SliderInt(T(TKEY("sample_count"), "Sample Count Multiplier"), bendSettings.SampleCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("sample_count_tooltip"), "Multiplier for shadow ray sample count. Higher values increase shadow reach at the cost of performance. Adapts to render resolution."));

	ImGui::SliderFloat(T(TKEY("surface_thickness"), "Surface Thickness"), &bendSettings.SurfaceThickness, 0.005f, 0.05f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("surface_thickness_tooltip"), "Assumed thickness of surfaces for shadow detection. Lower values produce thinner, more precise shadows."));

	ImGui::SliderFloat(T(TKEY("bilinear_threshold"), "Bilinear Threshold"), &bendSettings.BilinearThreshold, 0.02f, 1.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("bilinear_threshold_tooltip"), "Depth threshold for edge detection during bilinear interpolation. Higher values smooth more aggressively across edges."));

	ImGui::SliderFloat(T(TKEY("shadow_contrast"), "Shadow Contrast"), &bendSettings.ShadowContrast, 0.0f, 4.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("shadow_contrast_tooltip"), "Contrast boost for the shadow transition. Higher values produce harder shadow edges."));

	ImGui::SeparatorText(T(TKEY("local_contact_header"), "Local Light Contact Shadows"));
	Util::Checkbox(T(TKEY("local_contact_enable"), "Enable Local Light Contact Shadows"), localContact.LocalContactEnable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("local_contact_enable_tooltip"), "Traces the depth buffer toward nearby lights to darken them with small contact detail. Needs Light Limit Fix. Costs GPU time."));
	{
		Util::DisableGuard disable(!localContact.LocalContactEnable);
		Util::SliderFloat(T(TKEY("local_contact_strength"), "Strength"), localContact.LocalContactStrength, 0.0f, 1.0f);
	}
}

void ScreenSpaceShadows::GatherContactLights(LocalContactData& a_data)
{
	static constexpr float kRange = 0.5f;  // Fraction of a light's radius its contact shadows reach.

	const auto& llf = globals::features::lightLimitFix;
	// The camera the frame is drawn with.
	const auto& camera = Snapshot::FrameCamera::View();
	RE::NiFrustumPlanes frustum{};
	if (camera.valid) {
		RE::NiTransform world;
		world.rotate = camera.rotation;
		world.translate = camera.position;
		world.scale = 1.0f;
		Util::ComputeFrustumPlanes(frustum, camera.frustum, world);
	}

	struct Candidate
	{
		const LightLimitFix::ContactLight* light;
		float distance;
	};
	static std::vector<Candidate> candidates;
	candidates.clear();
	for (const auto& light : llf.contactLights)
		candidates.push_back({ &light, light.position.Length() });

	// With more lights than fit, fade the farthest ones out before they are dropped. Lights out of view count too, so
	// that turning the camera does not change the fade.
	float cutoff = FLT_MAX;
	if (candidates.size() > MAX_CONTACT_LIGHTS) {
		std::ranges::nth_element(candidates, candidates.begin() + MAX_CONTACT_LIGHTS, {}, &Candidate::distance);
		cutoff = candidates[MAX_CONTACT_LIGHTS].distance;
		candidates.resize(MAX_CONTACT_LIGHTS);
	}
	// Rays are dealt out in list order, and the engine reorders its lights. Their positions give an order that stays put.
	std::ranges::sort(candidates, {}, [](const Candidate& candidate) {
		const auto& position = candidate.light->position;
		return std::tuple(position.x, position.y, position.z);
	});
	for (const auto& [light, distance] : candidates) {
		const float range = kRange * light->radius;
		const RE::NiPoint3 position = llf.eyePositionCached + RE::NiPoint3(light->position.x, light->position.y, light->position.z);
		if (distance - range >= CONTACT_MAX_DISTANCE || (camera.valid && !Util::IsSphereInFrustum(frustum, position, range)))
			continue;
		auto& entry = a_data.lights[a_data.constants.LightCount++];
		entry.Position = light->position;
		entry.InvRange = 1.0f / range;
		entry.Intensity = light->intensity;
		entry.Strength = std::clamp(4.0f * (1.0f - distance / cutoff), 0.0f, 1.0f);
		// 24 units (a third of a metre) for a candle, 48 for a forge or larger. Longer rays cast furniture across the room, and
		// those shadows vanish as soon as the object leaves the screen.
		entry.Reach = std::clamp(light->radius * (24.0f / 256.0f), 24.0f, 48.0f);
	}
}

uint ScreenSpaceShadows::ScaleSampleCount(uint a_multiplier, float2 a_renderSize)
{
	// Scale sample count based on both dimensions relative to 1920x1080 reference
	float2 referenceRes = { 1920.0f, 1080.0f };
	float referenceArea = referenceRes.x * referenceRes.y;
	float currentArea = a_renderSize.x * a_renderSize.y;
	float areaScale = std::sqrt(currentArea / referenceArea);
	uint scaledSampleCount = static_cast<uint>(std::round(std::clamp(a_multiplier, 1u, 4u) * 60 * areaScale));

	// Quantize to steps of 8 to prevent frequent recompilation from small DRS oscillations
	scaledSampleCount = ((scaledSampleCount + 7u) / 8u) * 8u;
	scaledSampleCount = std::max(scaledSampleCount, 8u);

	return scaledSampleCount;
}

bool ScreenSpaceShadows::SunShadowsRead()
{
	const auto& core = Snapshot::Core();
	const auto& snapshot = Snapshot::Current();
	return core.fullSky && !(core.noSky && snapshot && snapshot->interior);
}

ScreenSpaceShadows::Dispatches ScreenSpaceShadows::BuildDispatches() const
{
	const auto& direction = Snapshot::Core().dirLightDirection;
	float3 light = { direction.x, direction.y, direction.z };
	light.Normalize();
	float4 lightProjection = float4(-light.x, -light.y, -light.z, 0.0f);

	auto viewProjMat = Snapshot::FrameCamera::Main().GetCameraViewProj().Transpose();
	auto projectedLight = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewProjMat);
	float lightProjectionF[4] = { projectedLight.x, projectedLight.y, projectedLight.z, projectedLight.w };

	float2 renderSize = Util::RenderSize();
	int viewportSize[2] = { (int)renderSize.x, (int)renderSize.y };

	int minRenderBounds[2] = { 0, 0 };
	int maxRenderBounds[2] = { viewportSize[0], viewportSize[1] };

	auto dispatchList = Bend::BuildDispatchList(lightProjectionF, viewportSize, minRenderBounds, maxRenderBounds);

	Dispatches dispatches;
	dispatches.count = static_cast<uint32_t>(std::clamp(dispatchList.DispatchCount, 0, static_cast<int>(Dispatches::kMax)));
	for (uint32_t i = 0; i < dispatches.count; i++) {
		auto& dispatchData = dispatchList.Dispatch[i];
		auto& data = dispatches.constants[i];
		data.LightCoordinate = float4(dispatchList.LightCoordinate_Shader);
		data.WaveOffset = int2(dispatchData.WaveOffset_Shader);

		data.FarDepthValue = 1.0f;
		data.NearDepthValue = 0.0f;

		data.InvDepthTextureSize = float2{ 1.0f / (float)viewportSize[0], 1.0f / (float)viewportSize[1] };

		data.SurfaceThickness = bendSettings.SurfaceThickness;
		data.BilinearThreshold = bendSettings.BilinearThreshold;
		data.ShadowContrast = bendSettings.ShadowContrast;

		// Each group shades the texels of two neighbouring rays
		dispatches.groups[i][0] = static_cast<uint32_t>(dispatchData.WaveCount[0] / 2);
		dispatches.groups[i][1] = static_cast<uint32_t>(dispatchData.WaveCount[1]);
		dispatches.groups[i][2] = static_cast<uint32_t>(dispatchData.WaveCount[2]);
	}
	return dispatches;
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	localContact = o_json;
	// Malformed or hand-edited values: keep every setting in its slider range.
	localContact.LocalContactStrength = std::clamp(static_cast<float>(localContact.LocalContactStrength), 0.0f, 1.0f);
}

void ScreenSpaceShadows::SaveSettings(json& o_json)
{
	o_json = bendSettings;
	o_json.update(json(localContact));
}

void ScreenSpaceShadows::RestoreDefaultSettings()
{
	bendSettings = {};
	localContact = {};
}

bool ScreenSpaceShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

void ScreenSpaceShadows::SetupResources()
{
	ScreenSpaceShadowsPasses::Get().Setup();
	LocalContactShadows::Get().Setup();
}
#undef I18N_KEY_PREFIX
