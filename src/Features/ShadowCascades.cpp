#include "ShadowCascades.h"

#include "Globals.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.shadow_cascades."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ShadowCascades::Settings,
	StableNearCascade,
	MaxReuseFrames,
	ReuseMargin,
	MinCasterTexels)

namespace
{
	// BSShadowDirectionalLight::UpdateCamera writes each cascade's custom culling planes and enables them.
	RE::NiFrustumPlanes& CullPlanes(RE::BSShadowLight::ShadowmapDescriptor& desc)
	{
		return desc.cullingProcess->customCullPlanes;
	}

	RE::NiPoint3 Column(const RE::NiMatrix3& m, int c)
	{
		return { m.entry[0][c], m.entry[1][c], m.entry[2][c] };
	}

	// Gamebryo cameras look along their world X axis with Y up and Z right.
	RE::NiPoint3 ViewAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 0); }
	RE::NiPoint3 UpAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 1); }
	RE::NiPoint3 RightAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 2); }

	float SignedDistance(const RE::NiPlane& plane, const RE::NiPoint3& p)
	{
		return plane.normal.Dot(p) - plane.constant;
	}

	/** Plane keeping the points where dot(axis, p) >= offset, in the engine's inside-sign convention. */
	RE::NiPlane InsidePlane(const RE::NiPoint3& axis, float offset, float insideSign)
	{
		RE::NiPlane plane;
		plane.normal = axis * insideSign;
		plane.constant = offset * insideSign;
		return plane;
	}
}

std::pair<std::string, std::vector<std::string>> ShadowCascades::GetFeatureSummary()
{
	return { T(TKEY("description"), "Makes the sun's shadow cascades cheaper and steadier while keeping the game's own shadow maps."),
		{ T(TKEY("key_feature_1"), "Reuses distant cascades across frames instead of culling and drawing them every frame"),
			T(TKEY("key_feature_2"), "Texel-snapped, rotation-stable cascades that do not shimmer when the camera moves"),
			T(TKEY("key_feature_3"), "Skips casters too small to show in the cascade they would be drawn into") } };
}

void ShadowCascades::RestoreDefaultSettings()
{
	settings = {};
	for (auto& state : cascades)
		state.valid = false;
}

void ShadowCascades::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ReuseMargin = std::clamp(settings.ReuseMargin, 0.0f, 1.0f);
	for (auto& frames : settings.MaxReuseFrames)
		frames = std::min(frames, 120u);
	for (auto& texels : settings.MinCasterTexels)
		texels = std::clamp(texels, 0.0f, 32.0f);
	for (auto& state : cascades)
		state.valid = false;
}

void ShadowCascades::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ShadowCascades::DrawSettings()
{
	bool changed = false;
	ImGui::SeparatorText(T(TKEY("reuse"), "Cascade Reuse"));
	const uint32_t minFrames = 0, maxFrames = 60;
	const char* reuseTooltip = T(TKEY("max_reuse_frames_tooltip"), "Frames the cascade may keep its previous shadows before it is drawn again. 0 draws it every frame. A cascade is also drawn again as soon as the sun moves or the view leaves its margin.");
	changed |= ImGui::SliderScalar(T(TKEY("near_reuse_frames"), "Near Cascade Reuse Frames"), ImGuiDataType_U32, &settings.MaxReuseFrames[0], &minFrames, &maxFrames);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", reuseTooltip);
	changed |= ImGui::SliderScalar(T(TKEY("middle_reuse_frames"), "Middle Cascade Reuse Frames"), ImGuiDataType_U32, &settings.MaxReuseFrames[1], &minFrames, &maxFrames);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", reuseTooltip);
	changed |= ImGui::SliderScalar(T(TKEY("far_reuse_frames"), "Far Cascade Reuse Frames"), ImGuiDataType_U32, &settings.MaxReuseFrames[2], &minFrames, &maxFrames);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", reuseTooltip);
	changed |= ImGui::SliderFloat(T(TKEY("reuse_margin"), "Reuse Margin"), &settings.ReuseMargin, 0.0f, 0.5f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("reuse_margin_tooltip"), "Extra area drawn around a reused cascade so the camera can move before it must be drawn again. Larger margins redraw less often but spread the shadow map over more area."));
	changed |= ImGui::Checkbox(T(TKEY("stable_near_cascade"), "Stable Near Cascade"), &settings.StableNearCascade);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("stable_near_cascade_tooltip"), "Fits the nearest cascade to a rotation-stable square so its shadows stop shimmering when the camera turns, at the cost of some near shadow resolution."));

	ImGui::SeparatorText(T(TKEY("casters"), "Casters"));
	changed |= ImGui::SliderFloat3(T(TKEY("min_caster_texels"), "Min Caster Size (texels)"), settings.MinCasterTexels.data(), 0.0f, 8.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("min_caster_texels_tooltip"), "Objects narrower than this many shadow map texels are not drawn into a cascade, nearest first. 0 keeps every caster."));

	if (changed)
		for (auto& state : cascades)
			state.valid = false;
}

void ShadowCascades::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	for (uint32_t i = 0; i < kMaxCascades; ++i) {
		const auto& s = cascades[i];
		const uint64_t total = drawCount[i] + reuseCount[i];
		ImGui::Text(T(TKEY("debug_cascade"), "Cascade %u: %s, drawn %llu, reused %llu (%.0f%%), reused for %u frames"),
			i, s.reused ? T(TKEY("debug_reused"), "reused") : T(TKEY("debug_drawn"), "drawn"),
			drawCount[i], reuseCount[i], total ? 100.0 * double(reuseCount[i]) / double(total) : 0.0, s.framesReused);
		ImGui::Text(T(TKEY("debug_extent"), "    Half extent %.0f, %.2f units per texel"), s.halfExtent, s.texelSize);
	}
	if (Util::Button(T(TKEY("debug_reset_counters"), "Reset Counters"))) {
		drawCount = {};
		reuseCount = {};
	}
}

#undef I18N_KEY_PREFIX

void ShadowCascades::PostPostLoad()
{
	Hooks::Install();
}

void ShadowCascades::OnSceneTransitionReset(bool)
{
	for (auto& state : cascades)
		state.valid = false;
}

uint32_t ShadowCascades::GetShadowMapSize()
{
	if (!shadowMapSize) {
		auto& depth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM];
		if (auto* texture = REX::W32::AsReal(depth.texture)) {
			D3D11_TEXTURE2D_DESC desc;
			texture->GetDesc(&desc);
			shadowMapSize = desc.Width;
		}
	}
	return shadowMapSize;
}

ShadowCascades::Fit ShadowCascades::FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far)
{
	// Perspective frustum sides are stored at unit distance. The sphere through the slice's near and far
	// corners sits at z = (n + f)(1 + k) / 2 along the view axis, clamped to the far plane.
	const auto& frustum = viewCamera->GetRuntimeData2().viewFrustum;
	const float tanX = std::max(std::abs(frustum.fLeft), std::abs(frustum.fRight));
	const float tanY = std::max(std::abs(frustum.fTop), std::abs(frustum.fBottom));
	const float k = tanX * tanX + tanY * tanY;
	const float n = std::max(a_near, 0.0f), f = std::max(a_far, n + 1.0f);

	float z = 0.5f * (n + f) * (1.0f + k);
	float radius;
	if (z >= f) {
		z = f;
		radius = f * std::sqrt(k);
	} else
		radius = std::sqrt((f - z) * (f - z) + f * f * k);

	const auto centre = viewCamera->world.translate + ViewAxis(viewCamera) * z;
	return { centre.Dot(RightAxis(lightCamera)), centre.Dot(UpAxis(lightCamera)), centre.Dot(ViewAxis(lightCamera)), radius };
}

void ShadowCascades::PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit, float halfExtent, CascadeState& state) const
{
	auto* camera = desc.camera.get();
	const auto right = RightAxis(camera), up = UpAxis(camera), view = ViewAxis(camera);

	// Snapping the centre to whole texels keeps every texel on the same world footprint from frame to frame.
	const float texel = 2.0f * halfExtent / float(shadowMapSize);
	const float u = std::floor(fit.u / texel + 0.5f) * texel;
	const float v = std::floor(fit.v / texel + 0.5f) * texel;
	const float depth = camera->world.translate.Dot(view);

	auto& frustum = camera->GetRuntimeData2().viewFrustum;
	const float sx = frustum.fRight >= frustum.fLeft ? 1.0f : -1.0f;
	const float sy = frustum.fTop >= frustum.fBottom ? 1.0f : -1.0f;
	frustum.fLeft = -sx * halfExtent;
	frustum.fRight = sx * halfExtent;
	frustum.fTop = sy * halfExtent;
	frustum.fBottom = -sy * halfExtent;

	// The whole slice is used; the engine stores the viewport bottom-up.
	desc.port = RE::NiRect<int32_t>(0, int32_t(shadowMapSize), int32_t(shadowMapSize), 0);
	camera->GetRuntimeData2().port = RE::NiRect<float>(0.0f, 1.0f, 1.0f, 0.0f);

	camera->local.translate = right * u + up * v + view * depth;
	RE::NiUpdateData updateData;
	camera->Update(updateData);

	// Cull to the drawn square, not the view slice, so the margin holds every caster it will show.
	auto& planes = CullPlanes(desc);
	const auto centre = right * fit.u + up * fit.v + view * fit.w;
	uint32_t inside = 0;
	for (const auto& plane : planes.cullingPlanes)
		inside += SignedDistance(plane, centre) >= 0.0f;
	const float sign = inside >= 3 ? 1.0f : -1.0f;

	const float depthMin = depth + frustum.fNear, depthMax = depth + frustum.fFar;
	using P = RE::NiFrustumPlanes::Planes;
	planes.cullingPlanes[P::kNear] = InsidePlane(view, depthMin, sign);
	planes.cullingPlanes[P::kFar] = InsidePlane(view * -1.0f, -depthMax, sign);
	planes.cullingPlanes[P::kLeft] = InsidePlane(right, u - halfExtent, sign);
	planes.cullingPlanes[P::kRight] = InsidePlane(right * -1.0f, -(u + halfExtent), sign);
	planes.cullingPlanes[P::kTop] = InsidePlane(up * -1.0f, -(v + halfExtent), sign);
	planes.cullingPlanes[P::kBottom] = InsidePlane(up, v - halfExtent, sign);
	planes.activePlanes.set(RE::NiFrustumPlanes::ActivePlane::kNear, RE::NiFrustumPlanes::ActivePlane::kFar,
		RE::NiFrustumPlanes::ActivePlane::kLeft, RE::NiFrustumPlanes::ActivePlane::kRight,
		RE::NiFrustumPlanes::ActivePlane::kTop, RE::NiFrustumPlanes::ActivePlane::kBottom);
	desc.cullingProcess->doCustomCullPlanes = true;

	state.u = u;
	state.v = v;
	state.halfExtent = halfExtent;
	state.w = fit.w;
	state.texelSize = texel;
	state.sign = sign;
}

void ShadowCascades::RejectAllCasters(RE::BSShadowLight::ShadowmapDescriptor& desc, float sign)
{
	// Two opposed planes leave an empty volume, so the cull rejects the scene root and visits nothing.
	auto& planes = CullPlanes(desc);
	using P = RE::NiFrustumPlanes::Planes;
	const RE::NiPoint3 axis{ 0.0f, 0.0f, 1.0f };
	planes.cullingPlanes[P::kNear] = InsidePlane(axis, 1e30f, sign);
	planes.cullingPlanes[P::kFar] = InsidePlane(axis * -1.0f, 1e30f, sign);
	planes.activePlanes.set(RE::NiFrustumPlanes::ActivePlane::kNear, RE::NiFrustumPlanes::ActivePlane::kFar);
	desc.cullingProcess->doCustomCullPlanes = true;
}

void ShadowCascades::OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!viewCamera || !shadowSceneNode || shadowSceneNode->GetRuntimeData().sunShadowDirLight != light || !GetShadowMapSize())
		return;
	if (sunLight != light) {
		sunLight = light;
		for (auto& state : cascades)
			state.valid = false;
	}

	auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
	const auto& sun = light->GetShadowDirectionalLightRuntimeData();
	const uint32_t count = std::min<uint32_t>(descriptors.size(), kMaxCascades);

	for (uint32_t i = 0; i < kMaxCascades; ++i) {
		auto& state = cascades[i];
		state.reused = false;
		state.accumulator = nullptr;
		if (i >= count)
			state.valid = false;
	}

	for (uint32_t i = 0; i < count; ++i) {
		auto& desc = descriptors[i];
		auto& state = cascades[i];
		auto* camera = desc.camera.get();
		state.accumulator = desc.shaderAccumulator.get();
		if (!camera || !desc.cullingProcess || camera->parent) {
			state.valid = false;
			continue;
		}

		const uint32_t maxReuse = settings.MaxReuseFrames[i];
		const bool stable = maxReuse > 0 || (i == 0 && settings.StableNearCascade);
		if (!stable) {
			// The engine's own fit: record its texel size for the caster cull.
			const auto& frustum = camera->GetRuntimeData2().viewFrustum;
			const int32_t width = desc.port.GetWidth();
			state.texelSize = width ? std::abs(frustum.fRight - frustum.fLeft) / float(width) : 0.0f;
			state.valid = false;
			continue;
		}

		const Fit fit = FitSlice(viewCamera, camera, sun.startSplitDistances[i], sun.endSplitDistances[i]);
		const float halfExtent = fit.radius * (1.0f + (maxReuse ? settings.ReuseMargin : 0.0f));

		// The margin is the slack: the slice may drift that far, along the sun too, before it must be redrawn.
		const float slack = state.halfExtent - fit.radius;
		const bool covered = state.valid && std::abs(fit.u - state.u) <= slack && std::abs(fit.v - state.v) <= slack && std::abs(fit.w - state.w) <= slack;
		// The engine nudges the sun vector every frame; redraw once it has turned about a texel at the slice's edge.
		const float maxTurn = state.texelSize / fit.radius;
		const bool sunSame = state.valid && 1.0f - state.sunVector.Dot(sun.sunVector) <= 0.5f * maxTurn * maxTurn;
		if (maxReuse && covered && sunSame && state.framesReused < maxReuse) {
			state.reused = true;
			++state.framesReused;
			RejectAllCasters(desc, state.sign);
			++reuseCount[i];
			continue;
		}

		PlaceCascade(desc, fit, halfExtent, state);
		state.sunVector = sun.sunVector;
		state.framesReused = 0;
		state.valid = true;
		++drawCount[i];
	}
}

bool ShadowCascades::TrySkipCascade(const RE::BSShadowDirectionalLight* light, RE::BSShadowLight::ShadowmapDescriptor& desc, uint32_t& renderedCount)
{
	if (light != sunLight || desc.shadowmapIndex >= kMaxCascades)
		return false;
	const auto& state = cascades[desc.shadowmapIndex];
	if (!state.reused)
		return false;
	// The slice keeps its depth, so it keeps the transform it was drawn with as well.
	desc.lightTransform = state.lightTransform;
	++renderedCount;
	return true;
}

void ShadowCascades::CascadeDrawn(const RE::BSShadowDirectionalLight* light, const RE::BSShadowLight::ShadowmapDescriptor& desc)
{
	if (light == sunLight && desc.shadowmapIndex < kMaxCascades)
		cascades[desc.shadowmapIndex].lightTransform = desc.lightTransform;
}

bool ShadowCascades::CullsCaster(const RE::BSGeometry* geometry, const RE::BSShaderAccumulator* accumulator) const
{
	if (!geometry || !accumulator)
		return false;
	for (uint32_t i = 0; i < kMaxCascades; ++i) {
		const auto& state = cascades[i];
		if (state.accumulator != accumulator)
			continue;
		const float minTexels = settings.MinCasterTexels[i];
		return minTexels > 0.0f && state.texelSize > 0.0f && 2.0f * geometry->worldBound.radius < minTexels * state.texelSize;
	}
	return false;
}

bool ShadowCascades::Hooks::BSShadowDirectionalLight_UpdateCamera::thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const bool result = func(light, viewCamera);
	if (auto& feature = globals::features::shadowCascades; feature.loaded)
		feature.OnCamerasUpdated(light, viewCamera);
	return result;
}

void ShadowCascades::Hooks::Install()
{
	stl::write_vfunc<0x10, BSShadowDirectionalLight_UpdateCamera>(RE::VTABLE_BSShadowDirectionalLight[0]);
	logger::info("[Shadow Cascades] Installed hooks");
}
