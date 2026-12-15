#include "WaterEffects.h"

#include <DDSTextureLoader.h>

#include "Deferred.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "UnifiedWater.h"
#include "Utils/Game.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>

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

	D3D11_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MinLOD = 0;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, causticsSampler.put()));
	Util::SetResourceName(causticsSampler.get(), "WaterEffects::Caustics Sampler");

	frameCB = new ConstantBuffer(ConstantBufferDesc<FrameCB>(), "WaterEffects::FrameCB");
	pointLightCB = new ConstantBuffer(ConstantBufferDesc<PointLightCB>(), "WaterEffects::PointLightCB");

	SetupWaterMask();
}

namespace
{
	constexpr float kMaskExposureBias = 2.0f;
	constexpr int kMaskCoarsePerCell = 16;
	constexpr int kMaskCoarseStride = WaterEffects::MaskTexelsPerCell / kMaskCoarsePerCell;
	constexpr float kMaskCoarseDecision = 140.0f;
	constexpr std::int64_t kMaskSlotEmpty = std::numeric_limits<std::int64_t>::min();
	constexpr int kMaskTilesPerFrame = 16;
	constexpr int kMaskTilesPerFrameCatchUp = 96;
	// .x: no plane (dry) vs not queried (none).
	constexpr float kHeightDry = -3.3e38f;
	constexpr float kHeightNone = -3.4e38f;
	constexpr int kHeightCellsPerFrame = 512;

	// 5 m cap: a light radius alone would dominate the room.
	constexpr float kPointLightReachCapUnits = 5.0f * 70.0f;

	std::int64_t MaskCellKey(int a_cellX, int a_cellY)
	{
		return (static_cast<std::int64_t>(a_cellX) << 32) | static_cast<std::uint32_t>(a_cellY);
	}

	// Must match the shader's `int2(cell) & 31`.
	int MaskSlotOf(int a_cell)
	{
		return static_cast<int>(static_cast<std::uint32_t>(a_cell) & static_cast<std::uint32_t>(WaterEffects::MaskSlots - 1));
	}

	void FillWaterCellHeight(std::span<float> a_data, int a_slotX, int a_slotY, int a_cellX, int a_cellY, bool a_tileValid)
	{
		float height = kHeightDry;
		if (auto* tes = globals::game::tes) {
			const float cellOriginX = static_cast<float>(a_cellX) * 4096.0f;
			const float cellOriginY = static_cast<float>(a_cellY) * 4096.0f;
			const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();
			RE::TESObjectCELL* cell = tes->GetCell(RE::NiPoint3{ cellOriginX + 2048.0f, cellOriginY + 2048.0f, camPos.z });
			if (cell && cell->IsExteriorCell() && cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater)) {
				const float waterZ = cell->GetExteriorWaterHeight();
				if (std::isfinite(waterZ) && waterZ > -1.0e6f)
					height = waterZ;
			}
		}
		const size_t index = static_cast<size_t>(a_slotY) * WaterEffects::MaskSlots + a_slotX;
		a_data[index * 2] = height;
		a_data[index * 2 + 1] = a_tileValid ? 1.0f : 0.0f;
	}

	// False leaves both outputs null.
	bool CreateMaskTexture(ID3D11Device* a_device, UINT a_size, DXGI_FORMAT a_format, const char* a_texName, const char* a_srvName, bool a_isMask, winrt::com_ptr<ID3D11Texture2D>& a_tex, winrt::com_ptr<ID3D11ShaderResourceView>& a_view)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_size;
		desc.Height = a_size;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc = { 1, 0 };
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, a_tex.put()))) {
			if (a_isMask)
				logger::error("[WaterEffects] Failed to create the exposed-water mask texture");
			else
				logger::error("[WaterEffects] Failed to create the cell water height texture");
			a_tex = nullptr;
			a_view = nullptr;
			return false;
		}
		Util::SetResourceName(a_tex.get(), a_texName);
		if (FAILED(a_device->CreateShaderResourceView(a_tex.get(), nullptr, a_view.put()))) {
			if (a_isMask)
				logger::error("[WaterEffects] Failed to create the exposed-water mask SRV");
			else
				logger::error("[WaterEffects] Failed to create the cell water height SRV");
			a_tex = nullptr;
			a_view = nullptr;
			return false;
		}
		Util::SetResourceName(a_view.get(), a_srvName);
		return true;
	}
}

void WaterEffects::SetupWaterMask()
{
	auto device = globals::d3d::device;
	if (!device)
		return;

	if (!CreateMaskTexture(device, MaskResolution, DXGI_FORMAT_R32_FLOAT, "WaterEffects::WaterMask", "WaterEffects::WaterMask SRV",
			true, waterMaskTex, waterMaskView))
		return;

	CreateMaskTexture(device, MaskSlots, DXGI_FORMAT_R32G32_FLOAT, "WaterEffects::WaterCellHeight", "WaterEffects::WaterCellHeight SRV",
		false, waterCellHeightTex, waterCellHeightView);

	// Sentinel, not zero (zero reads as water at Z = 0).
	waterMaskData.fill(kHeightNone);
	waterMaskSlotCell.fill(kMaskSlotEmpty);
	for (size_t i = 0; i < waterCellHeightData.size(); i += 2) {
		waterCellHeightData[i] = kHeightNone;
		waterCellHeightData[i + 1] = 0.0f;
	}
	waterCellHeightSlotCell.fill(kMaskSlotEmpty);
	waterMaskReady = false;
}

bool WaterEffects::BuildWaterMaskTile(int a_slotX, int a_slotY, int a_cellX, int a_cellY)
{
	auto* tes = globals::game::tes;
	if (!tes)
		return false;

	const int texelX0 = a_slotX * MaskTexelsPerCell;
	const int texelY0 = a_slotY * MaskTexelsPerCell;

	// Sentinel, not zero (zero reads as water at Z = 0).
	for (int y = 0; y < MaskTexelsPerCell; ++y) {
		auto* row = waterMaskData.data() + static_cast<size_t>(texelY0 + y) * MaskResolution + texelX0;
		std::fill(row, row + MaskTexelsPerCell, kHeightNone);
	}

	const float cellOriginX = static_cast<float>(a_cellX) * 4096.0f;
	const float cellOriginY = static_cast<float>(a_cellY) * 4096.0f;
	const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();

	RE::TESObjectCELL* cell = tes->GetCell(RE::NiPoint3{ cellOriginX + 2048.0f, cellOriginY + 2048.0f, camPos.z });
	if (!cell)
		return false;

	// Unloaded cells look like empty ocean: require attachment.
	if (!cell->IsAttached())
		return false;

	if (cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater)) {
		const float waterZ = cell->GetExteriorWaterHeight();
		if (std::isfinite(waterZ) && waterZ > -1.0e6f) {
			// No record = open water. Do not gate on loadedData (retries forever).
			const bool cellHasLandRecord = cell->GetRuntimeData().cellLand != nullptr;

			auto fillBlock = [&](int a_baseTexelX, int a_baseTexelY, int a_stride, float a_value) {
				for (int y = 0; y < a_stride; ++y) {
					auto* row = waterMaskData.data() + static_cast<size_t>(texelY0 + a_baseTexelY + y) * MaskResolution + texelX0 + a_baseTexelX;
					std::fill(row, row + a_stride, a_value);
				}
			};

			for (int coarseY = 0; coarseY < kMaskCoarsePerCell; ++coarseY) {
				for (int coarseX = 0; coarseX < kMaskCoarsePerCell; ++coarseX) {
					const int baseTexelX = coarseX * kMaskCoarseStride;
					const int baseTexelY = coarseY * kMaskCoarseStride;

					const float coarseWX = cellOriginX + (baseTexelX + kMaskCoarseStride * 0.5f) * 64.0f;
					const float coarseWY = cellOriginY + (baseTexelY + kMaskCoarseStride * 0.5f) * 64.0f;

					if (!cellHasLandRecord) {
						fillBlock(baseTexelX, baseTexelY, kMaskCoarseStride, waterZ);
						continue;
					}

					float coarseLandZ = 0.0f;
					if (!tes->GetLandHeight(RE::NiPoint3{ coarseWX, coarseWY, waterZ }, coarseLandZ)) {
						fillBlock(baseTexelX, baseTexelY, kMaskCoarseStride, waterZ);
						continue;
					}

					const float coarseDelta = coarseLandZ - waterZ;
					if (coarseDelta < -kMaskCoarseDecision) {
						fillBlock(baseTexelX, baseTexelY, kMaskCoarseStride, waterZ);
						continue;
					}
					if (coarseDelta > kMaskCoarseDecision)
						continue;  // definitely land, already the sentinel

					for (int y = 0; y < kMaskCoarseStride; ++y) {
						const float wy = cellOriginY + (baseTexelY + y + 0.5f) * 64.0f;
						auto* row = waterMaskData.data() + static_cast<size_t>(texelY0 + baseTexelY + y) * MaskResolution + texelX0 + baseTexelX;
						for (int x = 0; x < kMaskCoarseStride; ++x) {
							const float wx = cellOriginX + (baseTexelX + x + 0.5f) * 64.0f;
							float landZ = 0.0f;
							if (!tes->GetLandHeight(RE::NiPoint3{ wx, wy, waterZ }, landZ) || landZ < waterZ - kMaskExposureBias)
								row[x] = waterZ;
						}
					}
				}
			}
		}
	}

	// Skip the cell's own plane: it would reclaim land proved dry above.
	float tileCellWaterZ = kHeightNone;
	if (cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater)) {
		const float recordZ = cell->GetExteriorWaterHeight();
		if (std::isfinite(recordZ) && recordZ > -1.0e6f)
			tileCellWaterZ = recordZ;
	}
	for (const auto& surface : waterSurfaceSnapshot) {
		const float surfaceZ = surface.surfaceZ;
		if (!std::isfinite(surfaceZ) || surfaceZ <= kHeightNone)
			continue;

		bool cellScaleCoverage = surface.hasSphere && surface.sphereRadius >= 1024.0f;
		for (const auto& rect : surface.rects) {
			if (rect.halfX >= 1024.0f || rect.halfY >= 1024.0f) {
				cellScaleCoverage = true;
				break;
			}
		}
		if (cellScaleCoverage && tileCellWaterZ > kHeightNone && std::abs(surfaceZ - tileCellWaterZ) < 1.0f)
			continue;  // the engine's own cell mesh; the record raster owns it

		auto raiseTexel = [&](int a_localX, int a_localY, float a_z) {
			auto& texel = waterMaskData[static_cast<size_t>(texelY0 + a_localY) * MaskResolution + texelX0 + a_localX];
			if (a_z > texel) {
				// Dry texels must pass the terrain test too.
				if (texel <= kHeightNone) {
					float landZ = 0.0f;
					const float wx = cellOriginX + (a_localX + 0.5f) * 64.0f;
					const float wy = cellOriginY + (a_localY + 0.5f) * 64.0f;
					if (tes->GetLandHeight(RE::NiPoint3{ wx, wy, a_z }, landZ) && landZ >= a_z - kMaskExposureBias)
						return;  // the terrain rises through this surface: no water here
				}
				texel = a_z;
			}
		};

		// Clipped candidate range: one pass for a cell-sized plane.
		auto rasterize = [&](float a_centerX, float a_centerY, float a_extentX, float a_extentY, auto&& a_inside) {
			const int x0 = std::max(0, static_cast<int>(std::ceil((a_centerX - a_extentX - cellOriginX) / 64.0f - 0.5f)));
			const int x1 = std::min(MaskTexelsPerCell - 1, static_cast<int>(std::floor((a_centerX + a_extentX - cellOriginX) / 64.0f - 0.5f)));
			const int y0 = std::max(0, static_cast<int>(std::ceil((a_centerY - a_extentY - cellOriginY) / 64.0f - 0.5f)));
			const int y1 = std::min(MaskTexelsPerCell - 1, static_cast<int>(std::floor((a_centerY + a_extentY - cellOriginY) / 64.0f - 0.5f)));
			for (int y = y0; y <= y1; ++y) {
				const float wy = cellOriginY + (y + 0.5f) * 64.0f;
				for (int x = x0; x <= x1; ++x) {
					const float wx = cellOriginX + (x + 0.5f) * 64.0f;
					if (a_inside(wx, wy))
						raiseTexel(x, y, surfaceZ);
				}
			}
		};

		for (const auto& rect : surface.rects)
			rasterize(rect.centerX, rect.centerY, rect.halfX, rect.halfY,
				[&](float a_wx, float a_wy) { return std::abs(a_wx - rect.centerX) <= rect.halfX && std::abs(a_wy - rect.centerY) <= rect.halfY; });

		if (surface.hasSphere)
			rasterize(surface.sphereX, surface.sphereY, surface.sphereRadius, surface.sphereRadius,
				[&](float a_wx, float a_wy) {
					const float dx = a_wx - surface.sphereX;
					const float dy = a_wy - surface.sphereY;
					return dx * dx + dy * dy <= surface.sphereRadius * surface.sphereRadius;
				});
	}

	return true;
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

void WaterEffects::UpdateWaterMask()
{
	if (!waterMaskTex || !waterMaskView)
		return;

	auto* tes = globals::game::tes;
	if (!tes || Util::IsInterior()) {
		waterMaskReady = false;
		return;
	}

	{
		const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();
		auto* cell = tes->GetCell(RE::NiPoint3{ camPos.x, camPos.y, camPos.z });
		if (cell) {
			auto* worldSpace = cell->GetRuntimeData().worldSpace;
			if (worldSpace && worldSpace != maskWorldSpace) {
				maskWorldSpace = worldSpace;
				waterMaskReady = false;
			}
		}
	}

	if (!waterMaskReady) {
		waterMaskData.fill(kHeightNone);
		waterMaskSlotCell.fill(kMaskSlotEmpty);
		const bool hasHeight = waterCellHeightTex && waterCellHeightView;
		if (hasHeight) {
			for (size_t i = 0; i < waterCellHeightData.size(); i += 2) {
				waterCellHeightData[i] = kHeightNone;
				waterCellHeightData[i + 1] = 0.0f;
			}
			waterCellHeightSlotCell.fill(kMaskSlotEmpty);
		}
		waterMaskSlotCursor = 0;
		waterMaskReady = true;
	}

	const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();
	const int camCellX = static_cast<int>(std::floor(camPos.x / 4096.0f));
	const int camCellY = static_cast<int>(std::floor(camPos.y / 4096.0f));

	// Teleports need the larger budget. Heights count without attachment.
	const bool hasHeight = waterCellHeightTex && waterCellHeightView;
	bool heightDirty = false;
	const int slotCount = MaskSlots * MaskSlots;
	int missing = 0;
	for (int offY = 0; offY < MaskSlots; ++offY) {
		for (int offX = 0; offX < MaskSlots; ++offX) {
			const int cellX = camCellX + offX - MaskRadius;
			const int cellY = camCellY + offY - MaskRadius;
			const int index = MaskSlotOf(cellY) * MaskSlots + MaskSlotOf(cellX);
			const std::int64_t key = MaskCellKey(cellX, cellY);
			if (waterMaskSlotCell[static_cast<size_t>(index)] != key ||
				(hasHeight && waterCellHeightSlotCell[static_cast<size_t>(index)] != key))
				++missing;
		}
	}
	if (missing == 0)
		return;

	SnapshotWaterSurfaces();

	const int budget = missing > slotCount / 2 ? kMaskTilesPerFrameCatchUp : kMaskTilesPerFrame;

	int attempts = 0;
	int heightsFilled = 0;
	for (int n = 0; n < slotCount; ++n) {
		const int cursor = (waterMaskSlotCursor + n) % slotCount;
		const int cellX = camCellX + cursor % MaskSlots - MaskRadius;
		const int cellY = camCellY + cursor / MaskSlots - MaskRadius;

		// Slot from the cell coord, never the loop offset (shader does the same).
		const int slotX = MaskSlotOf(cellX);
		const int slotY = MaskSlotOf(cellY);
		const int index = slotY * MaskSlots + slotX;
		const std::int64_t key = MaskCellKey(cellX, cellY);

		if (hasHeight && heightsFilled < kHeightCellsPerFrame &&
			waterCellHeightSlotCell[static_cast<size_t>(index)] != key) {
			++heightsFilled;
			FillWaterCellHeight(waterCellHeightData, slotX, slotY, cellX, cellY,
				waterMaskSlotCell[static_cast<size_t>(index)] == key);
			waterCellHeightSlotCell[static_cast<size_t>(index)] = key;
			heightDirty = true;
		} else if (hasHeight && heightsFilled >= kHeightCellsPerFrame &&
				   waterCellHeightSlotCell[static_cast<size_t>(index)] != key) {
			// Budget deferred the fill: the shader must not see the previous cell's height.
			auto& height = waterCellHeightData[static_cast<size_t>(index) * 2];
			auto& valid = waterCellHeightData[static_cast<size_t>(index) * 2 + 1];
			if (height != kHeightNone || valid != 0.0f) {
				height = kHeightNone;
				valid = 0.0f;
				heightDirty = true;
			}
		}

		if (waterMaskSlotCell[static_cast<size_t>(index)] == key)
			continue;
		if (attempts >= budget)
			continue;  // the height is still filled; the tile is retried on a later frame

		++attempts;
		if (!BuildWaterMaskTile(slotX, slotY, cellX, cellY))
			continue;  // not loaded yet: retried on a later frame

		waterMaskSlotCell[static_cast<size_t>(index)] = key;
		if (hasHeight) {
			waterCellHeightData[static_cast<size_t>(index) * 2 + 1] = 1.0f;
			heightDirty = true;
		}

		D3D11_BOX tileBox{};
		tileBox.left = static_cast<UINT>(slotX * MaskTexelsPerCell);
		tileBox.right = tileBox.left + static_cast<UINT>(MaskTexelsPerCell);
		tileBox.top = static_cast<UINT>(slotY * MaskTexelsPerCell);
		tileBox.bottom = tileBox.top + static_cast<UINT>(MaskTexelsPerCell);
		tileBox.front = 0;
		tileBox.back = 1;
		globals::d3d::context->UpdateSubresource(waterMaskTex.get(), 0, &tileBox,
			waterMaskData.data() + static_cast<size_t>(tileBox.top) * MaskResolution + tileBox.left, MaskResolution * sizeof(float), 0);
	}
	waterMaskSlotCursor = (waterMaskSlotCursor + attempts) % slotCount;

	if (heightDirty) {
		globals::d3d::context->UpdateSubresource(waterCellHeightTex.get(), 0, nullptr,
			waterCellHeightData.data(), MaskSlots * 2 * sizeof(float), 0);
	}
}

void WaterEffects::Prepass()
{
	auto context = globals::d3d::context;
	auto srv = causticsView.get();
	context->PSSetShaderResources(65, 1, &srv);
}

void WaterEffects::UpdatePointLightCB()
{
	PointLightCB data{};

	const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();

	struct Candidate
	{
		RE::NiPointLight* light;
		float fade;
		float dist2;
	};
	std::array<Candidate, 64> candidates{};
	int candidateCount = 0;

	// Both lists; dedupe by pointer (a torch lives in activeShadowLights).
	auto addLight = [&](const RE::NiPointer<RE::BSLight>& a_bsLightPtr) {
		auto* bsLight = a_bsLightPtr.get();
		if (!bsLight || !bsLight->light)
			return;
		auto* light = skyrim_cast<RE::NiPointLight*>(bsLight->light.get());
		if (!light || !light->parent || light->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return;  // a detached light keeps its last transform after its emitter is gone
		for (int i = 0; i < candidateCount; ++i) {
			if (candidates[i].light == light)
				return;
		}
		if (candidateCount >= static_cast<int>(candidates.size()))
			return;

		const auto& runtime = light->GetLightRuntimeData();
		const float luminance = runtime.diffuse.red + runtime.diffuse.green + runtime.diffuse.blue;
		if (luminance <= 1e-4f || runtime.fade <= 1e-4f)
			return;
		if (!(runtime.radius.x > 1.0f) || !std::isfinite(runtime.radius.x))
			return;

		const auto& translate = light->world.translate;
		if (!std::isfinite(translate.x) || !std::isfinite(translate.y) || !std::isfinite(translate.z))
			return;
		const float dx = translate.x - camPos.x;
		const float dy = translate.y - camPos.y;
		const float dz = translate.z - camPos.z;

		candidates[candidateCount++] = { light, runtime.fade * bsLight->lodDimmer, dx * dx + dy * dy + dz * dz };
	};

	if (auto* smState = globals::game::smState) {
		if (auto* shadowSceneNode = smState->shadowSceneNode[0]) {
			for (auto& bsLightPtr : shadowSceneNode->GetRuntimeData().activeLights)
				addLight(bsLightPtr);
			for (auto& bsLightPtr : shadowSceneNode->GetRuntimeData().activeShadowLights)
				addLight(bsLightPtr);
		}
	}

	std::sort(candidates.begin(), candidates.begin() + candidateCount,
		[](const Candidate& a, const Candidate& b) { return a.dist2 < b.dist2; });

	// Snapshot before selection: the mask path never runs indoors or when settled,
	// and the reach test below needs the surface heights.
	if (candidateCount > 0)
		SnapshotWaterSurfaces();

	int lightCount = 0;
	for (int i = 0; i < candidateCount && lightCount < PointLightSlots; ++i) {
		auto* light = candidates[i].light;
		const auto colour = globals::features::linearLighting.LightColorToWorking(light);
		const float fade = candidates[i].fade;
		const float r = colour.red * fade;
		const float g = colour.green * fade;
		const float b = colour.blue * fade;
		if (r + g + b <= 1e-4f)
			continue;

		const auto& translate = light->world.translate;
		const float reach = std::min(light->GetLightRuntimeData().radius.x, kPointLightReachCapUnits);

		// Keep only lights above a water surface within their capped reach. The shader drops the rest per surface.
		bool reachesSurface = false;
		for (const auto& surface : waterSurfaceSnapshot) {
			if (surface.surfaceZ < translate.z && translate.z - surface.surfaceZ < reach) {
				reachesSurface = true;
				break;
			}
		}
		if (!reachesSurface)
			continue;

		data.Lights[lightCount][0] = translate.x;
		data.Lights[lightCount][1] = translate.y;
		data.Lights[lightCount][2] = translate.z;
		data.Lights[lightCount][3] = reach;
		data.LightColors[lightCount][0] = r;
		data.LightColors[lightCount][1] = g;
		data.LightColors[lightCount][2] = b;
		++lightCount;
	}

	if (lightCount == 0) {
		pointLightCB->Update(data);
		return;
	}

	std::vector<std::pair<float, size_t>> ranked;
	ranked.reserve(waterSurfaceSnapshot.size());
	for (size_t i = 0; i < waterSurfaceSnapshot.size(); ++i) {
		const auto& surface = waterSurfaceSnapshot[i];
		if (surface.rects.empty())
			continue;  // sphere-only surfaces have no box to test against
		const auto& rect = surface.rects.front();
		const float dx = std::max(std::abs(rect.centerX - camPos.x) - rect.halfX, 0.0f);
		const float dy = std::max(std::abs(rect.centerY - camPos.y) - rect.halfY, 0.0f);
		ranked.emplace_back(dx * dx + dy * dy, i);
	}
	std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

	int surfaceCount = 0;
	for (size_t k = 0; k < ranked.size() && surfaceCount < PointLightSurfaceSlots; ++k) {
		const auto& surface = waterSurfaceSnapshot[ranked[k].second];
		const auto& rect = surface.rects.front();
		data.Surfaces[surfaceCount][0] = rect.centerX;
		data.Surfaces[surfaceCount][1] = rect.centerY;
		data.Surfaces[surfaceCount][2] = rect.halfX;
		data.Surfaces[surfaceCount][3] = rect.halfY;
		data.SurfaceHeights[surfaceCount] = surface.surfaceZ;
		++surfaceCount;
	}

	data.Counts[0] = surfaceCount > 0 ? static_cast<float>(lightCount) : 0.0f;
	data.Counts[1] = static_cast<float>(surfaceCount);
	pointLightCB->Update(data);
}

void WaterEffects::BindCompute()
{
	if (!loaded || causticsView == nullptr || causticsSampler == nullptr) {
		auto context = globals::d3d::context;

		if (frameCB) {
			FrameCB data{};
			data.Frame[0] = 0.0f;
			data.Frame[1] = 0.0f;
			frameCB->Update(data);

			auto buffer = frameCB->CB();
			context->CSSetConstantBuffers(1, 1, &buffer);
		}

		if (pointLightCB) {
			PointLightCB data{};
			pointLightCB->Update(data);

			auto buffer = pointLightCB->CB();
			context->CSSetConstantBuffers(7, 1, &buffer);
		}

		ID3D11ShaderResourceView* nullSrvs[] = { nullptr };
		context->CSSetShaderResources(65, 1, nullSrvs);
		context->CSSetShaderResources(66, 1, nullSrvs);
		context->CSSetShaderResources(75, 1, nullSrvs);
		context->CSSetShaderResources(76, 1, nullSrvs);

		return;
	}
	auto context = globals::d3d::context;
	auto srv = causticsView.get();
	context->CSSetShaderResources(65, 1, &srv);

	++frameCounter;
	UpdateWaterMask();

	// Bind t75/t76 together, only when current. Null clears last frame.
	ID3D11ShaderResourceView* maskSrv = (waterMaskReady && waterMaskView) ? waterMaskView.get() : nullptr;
	context->CSSetShaderResources(75, 1, &maskSrv);
	ID3D11ShaderResourceView* heightSrv = (waterMaskReady && waterCellHeightView) ? waterCellHeightView.get() : nullptr;
	context->CSSetShaderResources(76, 1, &heightSrv);

	auto sampler = causticsSampler.get();
	context->CSSetSamplers(2, 1, &sampler);

	ID3D11ShaderResourceView* flowSrv = nullptr;
	float4 flowParams = float4(0.0f, 0.0f, 0.0f, 0.0f);
	const bool hasFlowmap = globals::features::unifiedWater.TryGetFlowmapShaderData(flowSrv, flowParams);
	context->CSSetShaderResources(66, 1, &flowSrv);
	if (hasFlowmap)
		context->CSSetSamplers(4, 1, &sampler);

	FrameCB data{};
	data.FlowMap[0] = flowParams.x;
	data.FlowMap[1] = flowParams.y;
	data.FlowMap[2] = flowParams.z;
	data.FlowMap[3] = flowParams.w;
	const bool hasSunShadow = globals::deferred != nullptr &&
	                          globals::deferred->GetDirectionalShadowMap() != nullptr &&
	                          globals::deferred->directionalShadowLights != nullptr;
	data.Frame[0] = hasSunShadow ? 1.0f : 0.0f;
	data.Frame[1] = (waterMaskReady && waterMaskView && waterCellHeightView) ? 1.0f : 0.0f;
	frameCB->Update(data);

	auto buffer = frameCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);

	// b7 every frame; zero counts exit early in the shader.
	if (pointLightCB) {
		UpdatePointLightCB();
		auto pointBuffer = pointLightCB->CB();
		context->CSSetConstantBuffers(7, 1, &pointBuffer);
	}
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}
