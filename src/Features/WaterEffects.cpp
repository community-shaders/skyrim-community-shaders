#include "WaterEffects.h"

#include <DDSTextureLoader.h>

#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

void WaterEffects::SetupResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	winrt::com_ptr<ID3D11Resource> causticsTexture;
	DirectX::CreateDDSTextureFromFile(device, context, L"Data\\Shaders\\WaterEffects\\watercaustics.dds", causticsTexture.put(), causticsView.put());
	Util::SetResourceName(causticsTexture.get(), "WaterEffects::Caustics");
	Util::SetResourceName(causticsView.get(), "WaterEffects::Caustics SRV");
}

void WaterEffects::SnapshotWaterSurfaces()
{
	if (snapshotFrame == frameCounter)
		return;

	auto* waterSystem = RE::TESWaterSystem::GetSingleton();
	if (!waterSystem)
		return;
	snapshotFrame = frameCounter;
	waterSurfaceSnapshot.clear();

	// Engine mutates this list: take its lock (as UnifiedWater does).
	RE::BSSpinLockGuard guard(waterSystem->lock);

	waterSurfaceSnapshot.reserve(waterSystem->waterObjects.size());

	for (auto& objectPtr : waterSystem->waterObjects) {
		auto* object = objectPtr.get();
		if (!object)
			continue;

		const float normalZ = object->plane.normal.z;
		if (std::abs(normalZ) < 0.5f)
			continue;  // not a horizontal reflecting surface

		// Shape transform arbitrates the plane sign (seen both ways).
		float surfaceZ = -object->plane.constant / normalZ;
		if (object->shape) {
			const float shapeZ = object->shape->world.translate.z;
			const float planePlusZ = object->plane.constant / normalZ;
			if (std::abs(shapeZ - surfaceZ) >= 1.0f && std::abs(shapeZ - planePlusZ) < 1.0f)
				surfaceZ = planePlusZ;  // the plane uses the opposite constant sign
			else
				surfaceZ = shapeZ;
		}

		if (!std::isfinite(surfaceZ) || surfaceZ < -1.0e6f || surfaceZ > 1.0e6f)
			continue;  // never let a bogus surface stomp the heightfield

		WaterSurfaceSnapshot snapshot{ surfaceZ, {}, 0.0f, 0.0f, 0.0f, false };

		for (auto& boundPtr : object->multiBounds) {
			auto* aabb = boundPtr.get();
			if (!aabb)
				continue;

			const RE::NiPoint3& center = aabb->center;
			const RE::NiPoint3& size = aabb->size;

			// `size` may be full or half extent: probe at 0.75 settles it.
			float halfX = std::abs(size.x);
			float halfY = std::abs(size.y);
			const float probeX = center.x + 0.75f * size.x;
			const float probeY = center.y + 0.75f * size.y;
			if (!aabb->GetWithinPoint(RE::NiPoint3{ probeX, center.y, center.z }))
				halfX *= 0.5f;
			if (!aabb->GetWithinPoint(RE::NiPoint3{ center.x, probeY, center.z }))
				halfY *= 0.5f;

			snapshot.rects.push_back({ center.x, center.y, halfX, halfY });
		}

		// Rects far below mesh bound: writer stored unit sizes, use a disc.
		float meshRadius = 0.0f;
		float meshCenterX = 0.0f;
		float meshCenterY = 0.0f;
		if (object->shape) {
			meshRadius = object->shape->worldBound.radius;
			meshCenterX = object->shape->worldBound.center.x;
			meshCenterY = object->shape->worldBound.center.y;
		}

		float rectUnion = 0.0f;
		for (const auto& rect : snapshot.rects) {
			const float reach = std::max(
				std::abs(rect.centerX - meshCenterX) + rect.halfX,
				std::abs(rect.centerY - meshCenterY) + rect.halfY);
			rectUnion = std::max(rectUnion, reach);
		}

		const bool rectsUsable = !snapshot.rects.empty() && rectUnion >= 8.0f;
		if (!rectsUsable || (meshRadius > 0.0f && rectUnion < 0.25f * meshRadius)) {
			if (meshRadius > 0.0f && meshRadius < 8192.0f) {
				snapshot.sphereX = meshCenterX;
				snapshot.sphereY = meshCenterY;
				snapshot.sphereRadius = meshRadius;
				snapshot.hasSphere = true;
				if (!rectsUsable)
					snapshot.rects.clear();
			} else if (!rectsUsable) {
				continue;
			}
		}

		if (!snapshot.rects.empty() || snapshot.hasSphere)
			waterSurfaceSnapshot.push_back(std::move(snapshot));
	}

}

void WaterEffects::Prepass()
{
	auto context = globals::d3d::context;
	auto srv = causticsView.get();
	context->PSSetShaderResources(65, 1, &srv);
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}
