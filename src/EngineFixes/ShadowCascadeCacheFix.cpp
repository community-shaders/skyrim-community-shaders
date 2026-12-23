#include "ShadowCascadeCacheFix.h"

#include "EnginePorts/Engine.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "State.h"

std::array<ShadowCascadeCacheFix::CascadeState, ShadowCascadeCacheFix::kMaxCascades> ShadowCascadeCacheFix::cascades{};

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

uint32_t ShadowCascadeCacheFix::GetShadowMapSize()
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

ShadowCascadeCacheFix::Fit ShadowCascadeCacheFix::FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far)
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

void ShadowCascadeCacheFix::PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit, float halfExtent, CascadeState& state)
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
	// The engine's own near plane is kept as it is: casters between it and the sun (tree canopies
	// above a low camera) are still drawn, flattened onto the near plane, and must not be culled.
	auto& planes = CullPlanes(desc);
	const auto centre = right * fit.u + up * fit.v + view * fit.w;
	uint32_t inside = 0;
	for (const auto& plane : planes.cullingPlanes)
		inside += SignedDistance(plane, centre) >= 0.0f;
	const float sign = inside >= 3 ? 1.0f : -1.0f;

	using A = RE::NiFrustumPlanes::ActivePlane;
	const float depthMax = depth + frustum.fFar;
	using P = RE::NiFrustumPlanes::Planes;
	planes.cullingPlanes[P::kFar] = InsidePlane(view * -1.0f, -depthMax, sign);
	planes.cullingPlanes[P::kLeft] = InsidePlane(right, u - halfExtent, sign);
	planes.cullingPlanes[P::kRight] = InsidePlane(right * -1.0f, -(u + halfExtent), sign);
	planes.cullingPlanes[P::kTop] = InsidePlane(up * -1.0f, -(v + halfExtent), sign);
	planes.cullingPlanes[P::kBottom] = InsidePlane(up, v - halfExtent, sign);
	planes.activePlanes.set(A::kFar, A::kLeft, A::kRight, A::kTop, A::kBottom);
	desc.cullingProcess->doCustomCullPlanes = true;

	state.u = u;
	state.v = v;
	state.halfExtent = halfExtent;
	state.w = fit.w;
	state.texelSize = texel;
	state.sign = sign;
}

void ShadowCascadeCacheFix::RejectAllCasters(RE::BSShadowLight::ShadowmapDescriptor& desc, float sign)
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

void ShadowCascadeCacheFix::OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!viewCamera || !shadowSceneNode || shadowSceneNode->GetRuntimeData().sunShadowDirLight != light || !GetShadowMapSize())
		return;
	// A load screen swaps the loaded cells under the cached slices, so draw everything fresh after one.
	if (sunLight != light || globals::state->IsMainOrLoadingMenuOpen()) {
		sunLight = light;
		for (auto& state : cascades)
			state.valid = false;
	}

	auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
	const auto& sun = light->GetShadowDirectionalLightRuntimeData();
	const uint32_t count = std::min<uint32_t>(descriptors.size(), kMaxCascades);
	cascadeCount = count;

	for (uint32_t i = 0; i < kMaxCascades; ++i) {
		auto& state = cascades[i];
		state.reused = false;
		if (i >= count)
			state.valid = false;
	}

	std::array<Fit, kMaxCascades> fits{};
	std::array<bool, kMaxCascades> placeable{};
	std::array<bool, kMaxCascades> reusable{};
	// Set when a cached cascade is redrawn this frame, so a cascade whose reuse just ran out waits one frame.
	bool cachedRedraw = false;

	for (uint32_t i = 0; i < count; ++i) {
		auto& desc = descriptors[i];
		auto& state = cascades[i];
		state.accumulator = desc.shaderAccumulator.get();
		auto* camera = desc.camera.get();
		if (!camera || !desc.cullingProcess || camera->parent) {
			state.valid = false;
			continue;
		}
		placeable[i] = true;

		const Fit& fit = fits[i] = FitSlice(viewCamera, camera, sun.startSplitDistances[i], sun.endSplitDistances[i]);

		// The margin is the slack: the slice may drift that far, along the sun too, before it must be redrawn.
		const float slack = state.halfExtent - fit.radius;
		const bool covered = state.valid && std::abs(fit.u - state.u) <= slack && std::abs(fit.v - state.v) <= slack && std::abs(fit.w - state.w) <= slack;
		// The engine nudges the sun vector every frame; redraw once it has turned about a texel at the slice's edge.
		const float maxTurn = state.texelSize / fit.radius;
		const bool sunSame = state.valid && 1.0f - state.sunVector.Dot(sun.sunVector) <= 0.5f * maxTurn * maxTurn;
		reusable[i] = kMaxReuseFrames[i] && covered && sunSame;
		if (kMaxReuseFrames[i] && !reusable[i])
			cachedRedraw = true;
	}

	for (uint32_t i = 0; i < count; ++i) {
		if (!placeable[i])
			continue;
		auto& desc = descriptors[i];
		auto& state = cascades[i];
		const uint32_t maxReuse = kMaxReuseFrames[i];

		// Staggers timed redraws so two cached cascades never redraw on the same frame; a cascade that no
		// longer covers its slice is always redrawn at once, and a deferred one waits at most a frame.
		const bool defer = cachedRedraw && state.framesReused == maxReuse;
		if (reusable[i] && (state.framesReused < maxReuse || defer)) {
			state.reused = true;
			++state.framesReused;
			RejectAllCasters(desc, state.sign);
			continue;
		}
		if (maxReuse)
			cachedRedraw = true;

		const Fit& fit = fits[i];
		const float halfExtent = fit.radius * (1.0f + (maxReuse ? kReuseMargin : 0.0f));
		PlaceCascade(desc, fit, halfExtent, state);
		state.sunVector = sun.sunVector;
		state.framesReused = 0;
		state.valid = true;
	}
}

bool ShadowCascadeCacheFix::TrySkipCascade(const RE::BSShadowDirectionalLight* light, RE::BSShadowLight::ShadowmapDescriptor& desc, uint32_t& renderedCount)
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

void ShadowCascadeCacheFix::CascadeDrawn(const RE::BSShadowDirectionalLight* light, const RE::BSShadowLight::ShadowmapDescriptor& desc)
{
	if (light != sunLight || desc.shadowmapIndex >= kMaxCascades)
		return;
	auto& state = cascades[desc.shadowmapIndex];
	state.lightTransform = desc.lightTransform;
	++state.drawCount;
}

bool ShadowCascadeCacheFix::SkipsTerrain(const RE::BSShaderAccumulator* accumulator)
{
	if (!accumulator || cascadeCount < 2 || cascades[cascadeCount - 1].accumulator != accumulator)
		return false;
	auto& terrainShadows = globals::features::terrainShadows;
	return terrainShadows.settings.ReplaceFarCascadeTerrain && terrainShadows.IsShadowMapReady();
}

bool ShadowCascadeCacheFix::BSShadowDirectionalLight_UpdateCamera::thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const bool result = func(light, viewCamera);
	OnCamerasUpdated(light, viewCamera);
	return result;
}

void ShadowCascadeCacheFix::Install()
{
	// The graph modes place the sun's cascades themselves and refit them to the drawn camera (DCLF::Features::Shadows::Native).
	if (RenderGraph::Engine::GraphMode())
		return;
	stl::write_vfunc<0x10, BSShadowDirectionalLight_UpdateCamera>(RE::VTABLE_BSShadowDirectionalLight[0]);
}
