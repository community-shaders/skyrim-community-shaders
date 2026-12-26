#include "WaterEffects.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>

#include "Deferred.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "RE/B/BSMultiBoundOBB.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/T/TESObjectACTI.h"
#include "UnifiedWater.h"
#include "Utils/Game.h"

#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <tuple>

#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

void WaterEffects::SetupResources()
{
	ReleaseReflectedCausticsResources();
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	// Existing underwater caustics texture: keep this independent of the reflected pass.
	winrt::com_ptr<ID3D11Resource> causticsTexture;
	DirectX::CreateDDSTextureFromFile(device, context, L"Data\\Shaders\\WaterEffects\\watercaustics.dds", causticsTexture.put(), causticsView.put());
	Util::SetResourceName(causticsTexture.get(), "WaterEffects::Caustics");
	Util::SetResourceName(causticsView.get(), "WaterEffects::Caustics SRV");
	if (!device || !context || !causticsView)
		return;

	// Reflected caustics are optional: any allocation/resource failure disables only this pass.
	try {
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&samplerDesc, causticsSampler.put())) || !causticsSampler) {
			logger::error("[WaterEffects] Failed to create reflected caustics sampler; reflected caustics disabled");
			ReleaseReflectedCausticsResources();
			return;
		}
		Util::SetResourceName(causticsSampler.get(), "WaterEffects::Caustics Sampler");

		frameCB = new ConstantBuffer(ConstantBufferDesc<FrameCB>(), "WaterEffects::FrameCB");
		pointLightCB = new ConstantBuffer(ConstantBufferDesc<PointLightCB>(), "WaterEffects::PointLightCB");

		if (!SetupWaterMask()) {
			logger::error("[WaterEffects] Failed to initialize reflected caustics mask; reflected caustics disabled");
			ReleaseReflectedCausticsResources();
		}
	} catch (const std::exception& e) {
		logger::error("[WaterEffects] Failed to initialize reflected caustics: {}", e.what());
		ReleaseReflectedCausticsResources();
	} catch (...) {
		logger::error("[WaterEffects] Failed to initialize reflected caustics");
		ReleaseReflectedCausticsResources();
	}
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

	// A water activator's water sits at its record bounds, not at a plane. Bounds deeper than this
	// describe a volume whose surface is somewhere else, so those are left alone.
	constexpr float kWaterActivatorMaxThickness = 96.0f;
	constexpr std::size_t kWaterActivatorMaxSurfaces = 64;
	constexpr std::uint32_t kWaterActivatorRefreshFrames = 300;

	std::int64_t MaskCellKey(int a_cellX, int a_cellY)
	{
		return (static_cast<std::int64_t>(a_cellX) << 32) | static_cast<std::uint32_t>(a_cellY);
	}

	// Must match the shader's `int2(cell) & 31`.
	int MaskSlotOf(int a_cell)
	{
		return static_cast<int>(static_cast<std::uint32_t>(a_cell) & static_cast<std::uint32_t>(WaterEffects::MaskSlots - 1));
	}

	std::uint32_t PackHalf2(float2 a_value)
	{
		const std::uint16_t x = DirectX::PackedVector::XMConvertFloatToHalf(a_value.x);
		const std::uint16_t y = DirectX::PackedVector::XMConvertFloatToHalf(a_value.y);
		return static_cast<std::uint32_t>(x) | (static_cast<std::uint32_t>(y) << 16);
	}

	// Visible water normal layers scroll their UVs by (sin dir, cos dir) * speed * time.
	// World UV = worldXY / uvScale + scroll, so the pattern moves at -uvScale * speed * (sin, cos).
	// Blend the active layers with their recorded amplitudes; the result is a uniform plane velocity
	// that also covers placed water objects and activator volumes whose water form has no flowmap.
	float2 WaterNormalScrollVelocity(const RE::TESWaterForm* a_form)
	{
		if (!a_form)
			return { 0.0f, 0.0f };

		const auto& data = a_form->data;
		const bool flowmap = a_form->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
		const bool blendNormals = a_form->flags.any(RE::TESWaterForm::Flag::kBlendNormals);
		const int layerCount = (flowmap && !blendNormals) ? 1 : 3;

		float2 sum{ 0.0f, 0.0f };
		float weightSum = 0.0f;
		for (int i = 0; i < layerCount; ++i) {
			const float weight = std::max(data.amplitudeA[i], 0.0f);
			if (weight <= 1e-4f)
				continue;
			const float radians = data.noiseWindDirectionA[i] * (3.14159265358979323846f / 180.0f);
			const float2 scrollDir{ std::sin(radians), std::cos(radians) };
			const float2 patternVelocity = -scrollDir * (data.uvScaleA[i] * data.noiseWindSpeedA[i]);
			sum += patternVelocity * weight;
			weightSum += weight;
		}
		return weightSum > 0.0f ? sum / weightSum : float2{ 0.0f, 0.0f };
	}

	// Vertex-UV water meshes sample normals with mesh TexCoord0 / (0.001 * uvScale), so their
	// texture scroll is in mesh UV space. Return the weighted pattern velocity in mesh UV units per second.
	float2 WaterMeshUVVelocity(const RE::TESWaterForm* a_form)
	{
		if (!a_form)
			return { 0.0f, 0.0f };

		const auto& data = a_form->data;
		const bool flowmap = a_form->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
		const bool blendNormals = a_form->flags.any(RE::TESWaterForm::Flag::kBlendNormals);
		const int layerCount = (flowmap && !blendNormals) ? 1 : 3;

		float2 sum{ 0.0f, 0.0f };
		float weightSum = 0.0f;
		for (int i = 0; i < layerCount; ++i) {
			const float weight = std::max(data.amplitudeA[i], 0.0f);
			if (weight <= 1e-4f)
				continue;
			const float radians = data.noiseWindDirectionA[i] * (3.14159265358979323846f / 180.0f);
			const float2 scrollDir{ std::sin(radians), std::cos(radians) };
			// Texture UV = mesh UV * (1000 / uvScale) + scroll.
			const float2 patternVelocity = -scrollDir * (data.noiseWindSpeedA[i] * data.uvScaleA[i] * 0.001f);
			sum += patternVelocity * weight;
			weightSum += weight;
		}
		return weightSum > 0.0f ? sum / weightSum : float2{ 0.0f, 0.0f };
	}

	const RE::TESWaterForm* WorldspaceWaterForm(const RE::TESWorldSpace* a_worldSpace)
	{
		for (const auto* ws = a_worldSpace; ws; ws = ws->parentWorld) {
			if (ws->worldWater)
				return ws->worldWater;
		}
		return nullptr;
	}

	const RE::TESWaterForm* FallbackWaterForm(const RE::NiPoint3& a_position)
	{
		if (auto* tes = globals::game::tes) {
			if (auto* cell = tes->GetCell(a_position)) {
				if (auto* ws = cell->GetRuntimeData().worldSpace) {
					if (const auto* form = WorldspaceWaterForm(ws))
						return form;
				}
			}
		}
		if (auto* system = RE::TESWaterSystem::GetSingleton()) {
			if (system->currentWaterType)
				return system->currentWaterType;
		}
		return nullptr;
	}

	const RE::TESWaterForm* EffectiveWaterForm(const RE::TESWaterForm* a_form, const RE::NiPoint3& a_position, const char* a_kind)
	{
		if (a_form) {
			const float2 velocity = WaterNormalScrollVelocity(a_form);
			if (velocity.x != 0.0f || velocity.y != 0.0f)
				return a_form;
		}
		const auto* fallback = FallbackWaterForm(a_position);
		if (fallback) {
			const float2 velocity = WaterNormalScrollVelocity(fallback);
			if (velocity.x != 0.0f || velocity.y != 0.0f) {
				static bool loggedFallback = false;
				if (!loggedFallback) {
					loggedFallback = true;
					logger::warn("[WaterEffects] {} has no scroll velocity; using fallback water form {:08X}",
						a_kind, fallback->GetFormID());
				}
				return fallback;
			}
		}
		return a_form;
	}

	struct MeshWaterShape
	{
		RE::BSTriShape* shape = nullptr;
		bool vertexUV = false;
		int vertexCount = 0;
	};

	void CollectMeshWaterShapes(RE::NiAVObject* a_root, std::vector<MeshWaterShape>& a_shapes)
	{
		if (!a_root)
			return;
		std::vector<RE::NiAVObject*> stack{ a_root };
		while (!stack.empty() && a_shapes.size() < 8) {
			auto* node = stack.back();
			stack.pop_back();
			if (!node)
				continue;
			if (auto* childNode = node->AsNode()) {
				for (auto& child : childNode->GetChildren()) {
					if (child)
						stack.push_back(child.get());
				}
			}
			auto* shape = node->AsTriShape();
			if (!shape)
				continue;
			const auto& geometry = shape->GetGeometryRuntimeData();
			auto* prop = geometry.shaderProperty.get();
			if (!prop || prop->GetRTTI() != globals::rtti::BSWaterShaderPropertyRTTI.get())
				continue;
			const auto* waterProp = static_cast<const RE::BSWaterShaderProperty*>(prop);
			const auto counts = shape->GetTrishapeRuntimeData();
			if (!geometry.rendererData || !geometry.rendererData->rawVertexData || counts.vertexCount == 0)
				continue;
			a_shapes.push_back({ shape, waterProp->waterFlags.any(RE::BSWaterShaderProperty::WaterFlag::kVertexUV), static_cast<int>(counts.vertexCount) });
		}
	}

	bool ShapeUsesVertexUV(const RE::BSTriShape* a_shape)
	{
		if (!a_shape)
			return false;
		const auto& geometry = a_shape->GetGeometryRuntimeData();
		const auto* prop = geometry.shaderProperty.get();
		if (!prop || prop->GetRTTI() != globals::rtti::BSWaterShaderPropertyRTTI.get())
			return false;
		return static_cast<const RE::BSWaterShaderProperty*>(prop)->waterFlags.any(RE::BSWaterShaderProperty::WaterFlag::kVertexUV);
	}

	// Map the uniform mesh-UV pattern velocity to world XY on one triangle. Curved/ring meshes
	// rotate and scale their UV axes across the surface, so the world drift is local per triangle.
	bool MeshTriangleVelocity(const WaterEffects::WaterMeshTriangle& a_tri, float2 a_meshUVVelocity, float2& a_velocity)
	{
		const float du1 = a_tri.bUV.x - a_tri.aUV.x;
		const float dv1 = a_tri.bUV.y - a_tri.aUV.y;
		const float du2 = a_tri.cUV.x - a_tri.aUV.x;
		const float dv2 = a_tri.cUV.y - a_tri.aUV.y;
		const float det = du1 * dv2 - du2 * dv1;
		if (std::abs(det) < 1e-12f)
			return false;

		const float alpha = (a_meshUVVelocity.x * dv2 - du2 * a_meshUVVelocity.y) / det;
		const float beta = (du1 * a_meshUVVelocity.y - a_meshUVVelocity.x * dv1) / det;
		const float dx1 = a_tri.b[0] - a_tri.a[0];
		const float dy1 = a_tri.b[1] - a_tri.a[1];
		const float dx2 = a_tri.c[0] - a_tri.a[0];
		const float dy2 = a_tri.c[1] - a_tri.a[1];
		a_velocity = {
			alpha * dx1 + beta * dx2,
			alpha * dy1 + beta * dy2
		};
		return std::isfinite(a_velocity.x) && std::isfinite(a_velocity.y);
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
				if (std::isfinite(waterZ) && waterZ > -1.0e6f && waterZ < 1.0e6f)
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

bool WaterEffects::SetupWaterMask()
{
	auto device = globals::d3d::device;
	if (!device)
		return false;

	if (!CreateMaskTexture(device, MaskResolution, DXGI_FORMAT_R32_FLOAT, "WaterEffects::WaterMask", "WaterEffects::WaterMask SRV",
			true, waterMaskTex, waterMaskView))
		return false;

	if (!CreateMaskTexture(device, MaskSlots, DXGI_FORMAT_R32G32_FLOAT, "WaterEffects::WaterCellHeight", "WaterEffects::WaterCellHeight SRV",
			false, waterCellHeightTex, waterCellHeightView))
		return false;
	if (!CreateMaskTexture(device, MaskResolution, DXGI_FORMAT_R16G16_FLOAT, "WaterEffects::WaterVelocity", "WaterEffects::WaterVelocity SRV",
			false, waterVelocityTex, waterVelocityView))
		return false;
	waterVelocityData.assign(static_cast<size_t>(MaskResolution) * MaskResolution, 0u);

	// Sentinel, not zero (zero reads as water at Z = 0).
	waterMaskData.fill(kHeightNone);
	waterMaskSlotCell.fill(kMaskSlotEmpty);
	for (size_t i = 0; i < waterCellHeightData.size(); i += 2) {
		waterCellHeightData[i] = kHeightNone;
		waterCellHeightData[i + 1] = 0.0f;
	}
	waterCellHeightSlotCell.fill(kMaskSlotEmpty);
	waterMaskReady = false;
	return true;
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
		auto* velocityRow = waterVelocityData.data() + static_cast<size_t>(texelY0 + y) * MaskResolution + texelX0;
		std::fill(velocityRow, velocityRow + MaskTexelsPerCell, 0u);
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
		if (std::isfinite(waterZ) && waterZ > -1.0e6f && waterZ < 1.0e6f) {
			// The engine's cell water object carries the water form whose normal layers animate the plane.
			float2 cellWaterVelocity{ 0.0f, 0.0f };
			for (const auto& surface : waterSurfaceSnapshot) {
				if (std::abs(surface.surfaceZ - waterZ) > 1.0f)
					continue;
				bool cellScale = surface.hasSphere && surface.sphereRadius >= 1024.0f;
				for (const auto& rect : surface.rects) {
					if (rect.halfX >= 1024.0f || rect.halfY >= 1024.0f) {
						cellScale = true;
						break;
					}
				}
				if (cellScale) {
					cellWaterVelocity = surface.velocity;
					break;
				}
			}
			if (cellWaterVelocity.x == 0.0f && cellWaterVelocity.y == 0.0f) {
				if (auto* ws = cell->GetRuntimeData().worldSpace) {
					if (const auto* form = WorldspaceWaterForm(ws))
						cellWaterVelocity = WaterNormalScrollVelocity(form);
				}
				if (cellWaterVelocity.x == 0.0f && cellWaterVelocity.y == 0.0f) {
					if (const auto* form = EffectiveWaterForm(nullptr,
							RE::NiPoint3{ cellOriginX + 2048.0f, cellOriginY + 2048.0f, camPos.z }, "cell water"))
						cellWaterVelocity = WaterNormalScrollVelocity(form);
				}
			}
			const std::uint32_t cellWaterVelocityPacked = PackHalf2(cellWaterVelocity);

			// No record = open water. Do not gate on loadedData (retries forever).
			const bool cellHasLandRecord = cell->GetRuntimeData().cellLand != nullptr;

			auto fillBlock = [&](int a_baseTexelX, int a_baseTexelY, int a_stride, float a_value) {
				for (int y = 0; y < a_stride; ++y) {
					auto* row = waterMaskData.data() + static_cast<size_t>(texelY0 + a_baseTexelY + y) * MaskResolution + texelX0 + a_baseTexelX;
					std::fill(row, row + a_stride, a_value);
					auto* velocityRow = waterVelocityData.data() + static_cast<size_t>(texelY0 + a_baseTexelY + y) * MaskResolution + texelX0 + a_baseTexelX;
					std::fill(velocityRow, velocityRow + a_stride, cellWaterVelocityPacked);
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
						auto* velocityRow = waterVelocityData.data() + static_cast<size_t>(texelY0 + baseTexelY + y) * MaskResolution + texelX0 + baseTexelX;
						for (int x = 0; x < kMaskCoarseStride; ++x) {
							const float wx = cellOriginX + (baseTexelX + x + 0.5f) * 64.0f;
							float landZ = 0.0f;
							if (!tes->GetLandHeight(RE::NiPoint3{ wx, wy, waterZ }, landZ) || landZ < waterZ - kMaskExposureBias) {
								row[x] = waterZ;
								velocityRow[x] = cellWaterVelocityPacked;
							}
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
		if (std::isfinite(recordZ) && recordZ > -1.0e6f && recordZ < 1.0e6f)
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

		const std::uint32_t surfaceVelocityPacked = PackHalf2(surface.velocity);

		auto raiseTexel = [&](int a_localX, int a_localY, float a_z, std::uint32_t a_velocityPacked) {
			auto& texel = waterMaskData[static_cast<size_t>(texelY0 + a_localY) * MaskResolution + texelX0 + a_localX];
			if (a_z > texel) {
				// Dry texels must pass the ground test too. The heightmap cannot see built basins, so probe the
				// collision geometry first and fall back to the heightmap when the pick hits nothing.
				if (texel <= kHeightNone) {
					const float wx = cellOriginX + (a_localX + 0.5f) * 64.0f;
					const float wy = cellOriginY + (a_localY + 0.5f) * 64.0f;
					bool resolved = false;
					{
						RE::bhkPickData pick{};
						const float havok = RE::bhkWorld::GetWorldScale();
						const float fromZ = a_z + 128.0f;
						const float toZ = a_z - 2048.0f;
						pick.rayInput.from = RE::hkVector4(wx * havok, wy * havok, fromZ * havok, 0.f);
						pick.rayInput.to = RE::hkVector4(wx * havok, wy * havok, toZ * havok, 0.f);
						tes->Pick(pick);
						if (pick.rayOutput.rootCollidable) {
							const float groundZ = fromZ + (toZ - fromZ) * pick.rayOutput.hitFraction;
							// A hit at the plane itself is the water surface, not ground. Only geometry clearly above it is dry.
							if (groundZ <= a_z + kMaskExposureBias) {
								resolved = true;
							} else if (groundZ <= a_z + 64.0f) {
								return;  // geometry at the plane rises through this surface: no water here
							} else {
								// High hit: overhead cover (walkway, bridge). Re-pick from just above the plane, below the cover.
								RE::bhkPickData pickLow{};
								const float lowFromZ = a_z + 16.0f;
								pickLow.rayInput.from = RE::hkVector4(wx * havok, wy * havok, lowFromZ * havok, 0.f);
								pickLow.rayInput.to = RE::hkVector4(wx * havok, wy * havok, toZ * havok, 0.f);
								tes->Pick(pickLow);
								if (pickLow.rayOutput.rootCollidable) {
									const float lowGroundZ = lowFromZ + (toZ - lowFromZ) * pickLow.rayOutput.hitFraction;
									if (lowGroundZ > a_z + kMaskExposureBias)
										return;
									resolved = true;
								}
								// No hit below the cover: the heightmap test decides below.
							}
						}
					}
					if (!resolved) {
						float landZ = 0.0f;
						if (tes->GetLandHeight(RE::NiPoint3{ wx, wy, a_z }, landZ) && landZ >= a_z - kMaskExposureBias)
							return;  // the terrain rises through this surface: no water here
					}
				}
				texel = a_z;
				waterVelocityData[static_cast<size_t>(texelY0 + a_localY) * MaskResolution + texelX0 + a_localX] = a_velocityPacked;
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
						raiseTexel(x, y, surfaceZ, surfaceVelocityPacked);
				}
			}
		};

		bool meshRasterized = false;
		if (const auto* mesh = GetWaterMeshEntry(surface.shape.get()); mesh && !mesh->triangles.empty()) {
			meshRasterized = true;
			const float cellMaxX = cellOriginX + 4096.0f;
			const float cellMaxY = cellOriginY + 4096.0f;
			if (mesh->maxX >= cellOriginX && mesh->minX <= cellMaxX && mesh->maxY >= cellOriginY && mesh->minY <= cellMaxY) {
				// Only the water mesh's surface triangles describe exposed water. Side and bottom
				// geometry of a water volume can sit far below the plane.
				constexpr float kSurfaceZTolerance = 32.0f;
				for (const auto& tri : mesh->triangles) {
					if (std::abs(tri.a[2] - surfaceZ) > kSurfaceZTolerance ||
						std::abs(tri.b[2] - surfaceZ) > kSurfaceZTolerance ||
						std::abs(tri.c[2] - surfaceZ) > kSurfaceZTolerance)
						continue;

					const float minX = std::min({ tri.a[0], tri.b[0], tri.c[0] });
					const float maxX = std::max({ tri.a[0], tri.b[0], tri.c[0] });
					const float minY = std::min({ tri.a[1], tri.b[1], tri.c[1] });
					const float maxY = std::max({ tri.a[1], tri.b[1], tri.c[1] });
					if (maxX < cellOriginX || minX > cellMaxX || maxY < cellOriginY || minY > cellMaxY)
						continue;

					const int x0 = std::max(0, static_cast<int>(std::ceil((minX - cellOriginX) / 64.0f - 0.5f)));
					const int x1 = std::min(MaskTexelsPerCell - 1, static_cast<int>(std::floor((maxX - cellOriginX) / 64.0f - 0.5f)));
					const int y0 = std::max(0, static_cast<int>(std::ceil((minY - cellOriginY) / 64.0f - 0.5f)));
					const int y1 = std::min(MaskTexelsPerCell - 1, static_cast<int>(std::floor((maxY - cellOriginY) / 64.0f - 0.5f)));
					if (x0 > x1 || y0 > y1)
						continue;

					const float den = (tri.b[1] - tri.c[1]) * (tri.a[0] - tri.c[0]) + (tri.c[0] - tri.b[0]) * (tri.a[1] - tri.c[1]);
					if (std::abs(den) < 1e-6f)
						continue;
					std::uint32_t triangleVelocityPacked = surfaceVelocityPacked;
					if (surface.usesMeshUV) {
						float2 triangleVelocity{};
						if (MeshTriangleVelocity(tri, surface.meshUVVelocity, triangleVelocity))
							triangleVelocityPacked = PackHalf2(triangleVelocity);
					}
					const float invDen = 1.0f / den;
					for (int y = y0; y <= y1; ++y) {
						const float wy = cellOriginY + (y + 0.5f) * 64.0f;
						for (int x = x0; x <= x1; ++x) {
							const float wx = cellOriginX + (x + 0.5f) * 64.0f;
							const float u = ((tri.b[1] - tri.c[1]) * (wx - tri.c[0]) + (tri.c[0] - tri.b[0]) * (wy - tri.c[1])) * invDen;
							const float v = ((tri.c[1] - tri.a[1]) * (wx - tri.c[0]) + (tri.a[0] - tri.c[0]) * (wy - tri.c[1])) * invDen;
							if (u >= -1e-4f && v >= -1e-4f && u + v <= 1.0f + 1e-4f)
								raiseTexel(x, y, surfaceZ, triangleVelocityPacked);
						}
					}
				}
			}
		}

		if (!meshRasterized) {
			for (const auto& rect : surface.rects) {
				rasterize(rect.centerX, rect.centerY, rect.WorldHalfX(), rect.WorldHalfY(),
					[&](float a_wx, float a_wy) { return rect.Contains(a_wx, a_wy); });
			}

			if (surface.hasSphere)
				rasterize(surface.sphereX, surface.sphereY, surface.sphereRadius, surface.sphereRadius,
					[&](float a_wx, float a_wy) {
						const float dx = a_wx - surface.sphereX;
						const float dy = a_wy - surface.sphereY;
						return dx * dx + dy * dy <= surface.sphereRadius * surface.sphereRadius;
					});
		}
	}

	int zeroVelocityWaterTexels = 0;
	for (int y = 0; y < MaskTexelsPerCell; ++y) {
		const auto* heightRow = waterMaskData.data() + static_cast<size_t>(texelY0 + y) * MaskResolution + texelX0;
		const auto* velocityRow = waterVelocityData.data() + static_cast<size_t>(texelY0 + y) * MaskResolution + texelX0;
		for (int x = 0; x < MaskTexelsPerCell; ++x) {
			if (heightRow[x] > kHeightNone && velocityRow[x] == 0u)
				++zeroVelocityWaterTexels;
		}
	}
	if (zeroVelocityWaterTexels > 0) {
		static bool loggedZeroVelocityTile = false;
		if (!loggedZeroVelocityTile) {
			loggedZeroVelocityTile = true;
			logger::warn("[WaterEffects] {} water texels with zero caustic velocity in cell ({},{})",
				zeroVelocityWaterTexels, a_cellX, a_cellY);
		}
	}

	return true;
}

const WaterEffects::WaterMeshCacheEntry* WaterEffects::GetWaterMeshEntry(const RE::BSTriShape* a_shape)
{
	if (!a_shape)
		return nullptr;

	const auto& geometry = a_shape->GetGeometryRuntimeData();
	auto* renderer = geometry.rendererData;
	const auto counts = a_shape->GetTrishapeRuntimeData();
	const void* rawVertex = renderer ? renderer->rawVertexData : nullptr;
	const void* rawIndex = renderer ? renderer->rawIndexData : nullptr;
	const auto& shapeWorld = a_shape->world;

	WaterMeshCacheEntry* entry = nullptr;
	for (auto& candidate : waterMeshCache) {
		if (candidate.shape != a_shape)
			continue;
		if (candidate.rendererData == renderer &&
			candidate.rawVertexData == rawVertex &&
			candidate.rawIndexData == rawIndex &&
			candidate.world == shapeWorld &&
			candidate.vertexCount == counts.vertexCount &&
			candidate.triangleCount == counts.triangleCount)
			return &candidate;
		entry = &candidate;
		break;
	}

	if (!renderer || !rawVertex || !rawIndex)
		return nullptr;
	const std::uint32_t stride = renderer->vertexDesc.GetSize();
	if (stride < 12 || counts.vertexCount == 0 || counts.triangleCount == 0)
		return nullptr;

	if (!entry) {
		waterMeshCache.push_back({});
		entry = &waterMeshCache.back();
	}
	entry->shape = a_shape;
	entry->rendererData = renderer;
	entry->rawVertexData = rawVertex;
	entry->rawIndexData = rawIndex;
	entry->world = shapeWorld;
	entry->vertexCount = counts.vertexCount;
	entry->triangleCount = counts.triangleCount;
	entry->triangles.clear();
	entry->triangles.reserve(std::min<std::uint32_t>(counts.triangleCount, 65536u));
	entry->minX = entry->minY = std::numeric_limits<float>::max();
	entry->maxX = entry->maxY = -std::numeric_limits<float>::max();

	const std::uint32_t uvOffset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
	const bool readUV = renderer->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV) &&
	                    stride >= uvOffset + sizeof(std::uint16_t) * 2;
	std::vector<std::array<float, 3>> vertices(counts.vertexCount);
	std::vector<float2> uvs(counts.vertexCount, float2{ 0.0f, 0.0f });
	for (std::uint32_t i = 0; i < counts.vertexCount; ++i) {
		RE::NiPoint3 local{};
		std::memcpy(&local, renderer->rawVertexData + static_cast<size_t>(i) * stride, sizeof(local));
		const auto world = a_shape->world * local;
		vertices[i] = { world.x, world.y, world.z };
		if (readUV) {
			std::uint16_t uvRaw[2]{};
			memcpy(uvRaw, renderer->rawVertexData + static_cast<size_t>(i) * stride + uvOffset, sizeof(uvRaw));
			const float u = DirectX::PackedVector::XMConvertHalfToFloat(uvRaw[0]);
			const float v = DirectX::PackedVector::XMConvertHalfToFloat(uvRaw[1]);
			if (std::isfinite(u) && std::isfinite(v))
				uvs[i] = { u, v };
		}
	}

	const auto* indices = renderer->rawIndexData;
	for (std::uint32_t t = 0; t < counts.triangleCount; ++t) {
		const std::uint32_t i0 = indices[t * 3 + 0];
		const std::uint32_t i1 = indices[t * 3 + 1];
		const std::uint32_t i2 = indices[t * 3 + 2];
		if (i0 >= counts.vertexCount || i1 >= counts.vertexCount || i2 >= counts.vertexCount)
			continue;
		const auto& a = vertices[i0];
		const auto& b = vertices[i1];
		const auto& c = vertices[i2];
		WaterMeshTriangle tri{};
		for (int k = 0; k < 3; ++k) {
			tri.a[k] = a[k];
			tri.b[k] = b[k];
			tri.c[k] = c[k];
		}
		tri.aUV = uvs[i0];
		tri.bUV = uvs[i1];
		tri.cUV = uvs[i2];
		entry->triangles.push_back(tri);
		for (const auto* v : { &a, &b, &c }) {
			entry->minX = std::min(entry->minX, (*v)[0]);
			entry->maxX = std::max(entry->maxX, (*v)[0]);
			entry->minY = std::min(entry->minY, (*v)[1]);
			entry->maxY = std::max(entry->maxY, (*v)[1]);
		}
	}
	if (entry->triangles.empty()) {
		entry->minX = entry->maxX = entry->minY = entry->maxY = 0.0f;
		return nullptr;
	}
	return entry;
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
	waterShapeSnapshot.clear();
	waterRootSnapshot = nullptr;

	// Engine mutates this list: take its lock (as UnifiedWater does).
	RE::BSSpinLockGuard guard(waterSystem->lock);

	waterRootSnapshot = waterSystem->waterRoot.get();
	waterSurfaceSnapshot.reserve(waterSystem->waterObjects.size());
	SnapshotWaterActivators();

	for (auto& objectPtr : waterSystem->waterObjects) {
		auto* object = objectPtr.get();
		if (!object)
			continue;

		if (auto* waterShape = object->shape.get())
			waterShapeSnapshot.push_back(waterShape);

		const float normalZ = object->plane.normal.z;
		if (std::abs(normalZ) < 0.5f)
			continue;  // not a horizontal reflecting surface

		// Shape transform arbitrates the plane sign (seen both ways). The plane equation gives the height;
		// the shape origin can sit off-surface (e.g. at the basin floor), so it only picks the sign.
		float surfaceZ = -object->plane.constant / normalZ;
		if (object->shape) {
			const float shapeZ = object->shape->world.translate.z;
			const float planePlusZ = object->plane.constant / normalZ;
			if (std::abs(shapeZ - planePlusZ) < std::abs(shapeZ - surfaceZ))
				surfaceZ = planePlusZ;
		}

		if (!std::isfinite(surfaceZ) || surfaceZ < -1.0e6f || surfaceZ > 1.0e6f)
			continue;  // never let a bogus surface stomp the heightfield

		WaterSurfaceSnapshot snapshot{ surfaceZ, {}, 0.0f, 0.0f, 0.0f, false, {} };
		snapshot.shape.reset(object->shape.get());
		const RE::NiPoint3 waterPos = object->shape ? object->shape->world.translate : RE::NiPoint3{ 0.0f, 0.0f, surfaceZ };
		const auto* waterForm = EffectiveWaterForm(object->waterType, waterPos, "water object");
		snapshot.velocity = WaterNormalScrollVelocity(waterForm);
		if (ShapeUsesVertexUV(snapshot.shape.get())) {
			snapshot.usesMeshUV = true;
			snapshot.meshUVVelocity = WaterMeshUVVelocity(waterForm);
		}

		for (auto& boundPtr : object->multiBounds) {
			auto* aabb = boundPtr.get();
			if (!aabb)
				continue;

			const RE::NiPoint3& center = aabb->center;
			const RE::NiPoint3& size = aabb->size;

			float halfX = std::abs(size.x);
			float halfY = std::abs(size.y);
			WaterSurfaceSnapshot::Rect rect{ center.x, center.y, halfX, halfY };
			if (aabb->GetType() == 2) {
				// Oriented bound: size is in the bound's rotated local frame. Keep the local extents
				// and the rotation. A world AABB conversion invents corner triangles outside the mesh.
				const auto* obb = static_cast<const RE::BSMultiBoundOBB*>(aabb);
				const RE::NiMatrix3 rot = obb->rotation;
				const float probeLocalX = 0.75f * size.x;
				const float probeLocalY = 0.75f * size.y;
				const RE::NiPoint3 probeX{ center.x + rot.entry[0][0] * probeLocalX, center.y + rot.entry[1][0] * probeLocalX, center.z + rot.entry[2][0] * probeLocalX };
				const RE::NiPoint3 probeY{ center.x + rot.entry[0][1] * probeLocalY, center.y + rot.entry[1][1] * probeLocalY, center.z + rot.entry[2][1] * probeLocalY };
				if (!aabb->GetWithinPoint(probeX))
					halfX *= 0.5f;
				if (!aabb->GetWithinPoint(probeY))
					halfY *= 0.5f;
				rect.kind = 2.0f;
				rect.rot[0] = rot.entry[0][0];
				rect.rot[1] = rot.entry[1][0];
				rect.rot[2] = rot.entry[0][1];
				rect.rot[3] = rot.entry[1][1];
			} else {
				// `size` may be full or half extent: probe at 0.75 settles it.
				const float probeX = center.x + 0.75f * size.x;
				const float probeY = center.y + 0.75f * size.y;
				if (!aabb->GetWithinPoint(RE::NiPoint3{ probeX, center.y, center.z }))
					halfX *= 0.5f;
				if (!aabb->GetWithinPoint(RE::NiPoint3{ center.x, probeY, center.z }))
					halfY *= 0.5f;
			}

			rect.halfX = halfX;
			rect.halfY = halfY;
			snapshot.rects.push_back(rect);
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
				std::abs(rect.centerX - meshCenterX) + rect.WorldHalfX(),
				std::abs(rect.centerY - meshCenterY) + rect.WorldHalfY());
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

	// An activator surface and a waterObjects surface can describe the same water. The activator
	// bounds centre can differ from the engine water mesh plane by up to half the bounds thickness,
	// so match with a height tolerance and equivalent footprint bounds; prefer the engine water
	// object. Partial overlaps are kept so their uncovered areas still reach the mask and pairs.
	constexpr float kActivatorDuplicateZTolerance = 64.0f;
	auto surfaceBounds = [](const WaterSurfaceSnapshot& a_surface, float& a_minX, float& a_maxX, float& a_minY, float& a_maxY) {
		a_minX = a_minY = std::numeric_limits<float>::max();
		a_maxX = a_maxY = -std::numeric_limits<float>::max();
		for (const auto& rect : a_surface.rects) {
			const float ex = std::abs(rect.rot[0]) * rect.halfX + std::abs(rect.rot[2]) * rect.halfY;
			const float ey = std::abs(rect.rot[1]) * rect.halfX + std::abs(rect.rot[3]) * rect.halfY;
			a_minX = std::min(a_minX, rect.centerX - ex);
			a_maxX = std::max(a_maxX, rect.centerX + ex);
			a_minY = std::min(a_minY, rect.centerY - ey);
			a_maxY = std::max(a_maxY, rect.centerY + ey);
		}
		if (a_surface.hasSphere) {
			a_minX = std::min(a_minX, a_surface.sphereX - a_surface.sphereRadius);
			a_maxX = std::max(a_maxX, a_surface.sphereX + a_surface.sphereRadius);
			a_minY = std::min(a_minY, a_surface.sphereY - a_surface.sphereRadius);
			a_maxY = std::max(a_maxY, a_surface.sphereY + a_surface.sphereRadius);
		}
		return a_minX <= a_maxX && a_minY <= a_maxY;
	};
	auto surfacesCoverEquivalent = [&](const WaterSurfaceSnapshot& a_lhs, const WaterSurfaceSnapshot& a_rhs) {
		float lhsMinX, lhsMaxX, lhsMinY, lhsMaxY;
		float rhsMinX, rhsMaxX, rhsMinY, rhsMaxY;
		if (!surfaceBounds(a_lhs, lhsMinX, lhsMaxX, lhsMinY, lhsMaxY) ||
			!surfaceBounds(a_rhs, rhsMinX, rhsMaxX, rhsMinY, rhsMaxY))
			return false;
		constexpr float kBoundsTolerance = 1.0f;
		return std::abs(lhsMinX - rhsMinX) <= kBoundsTolerance &&
		       std::abs(lhsMaxX - rhsMaxX) <= kBoundsTolerance &&
		       std::abs(lhsMinY - rhsMinY) <= kBoundsTolerance &&
		       std::abs(lhsMaxY - rhsMaxY) <= kBoundsTolerance;
	};

	for (const auto& surface : waterActivatorSurfaces) {
		if (surface.rects.empty() && !surface.hasSphere)
			continue;
		bool duplicate = false;
		for (const auto& existing : waterSurfaceSnapshot) {
			if (std::abs(existing.surfaceZ - surface.surfaceZ) > kActivatorDuplicateZTolerance)
				continue;
			if (surfacesCoverEquivalent(existing, surface)) {
				duplicate = true;
				break;
			}
		}
		if (!duplicate)
			waterSurfaceSnapshot.push_back(surface);
	}
}

// A water activator is an activator form with a water type (the CK's Water1024). It is a fallback
// for water the engine does not expose through waterObjects. The surface is the centre of the
// form's object bounds, carried by the reference transform.
void WaterEffects::SnapshotWaterActivators()
{
	auto* tes = globals::game::tes;
	if (!tes)
		return;

	const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();
	const int camCellX = static_cast<int>(std::floor(camPos.x / 4096.0f));
	const int camCellY = static_cast<int>(std::floor(camPos.y / 4096.0f));
	if (camCellX == waterActivatorCellX && camCellY == waterActivatorCellY &&
		frameCounter - waterActivatorScanFrame < kWaterActivatorRefreshFrames)
		return;

	waterActivatorCellX = camCellX;
	waterActivatorCellY = camCellY;
	waterActivatorScanFrame = frameCounter;

	std::vector<WaterSurfaceSnapshot> found;

	for (int offsetY = -1; offsetY <= 1; ++offsetY) {
		for (int offsetX = -1; offsetX <= 1; ++offsetX) {
			const RE::NiPoint3 centre{
				static_cast<float>(camCellX + offsetX) * 4096.0f + 2048.0f,
				static_cast<float>(camCellY + offsetY) * 4096.0f + 2048.0f,
				camPos.z
			};
			auto* cell = tes->GetCell(centre);
			if (!cell || !cell->IsAttached())
				continue;

			cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || found.size() >= kWaterActivatorMaxSurfaces)
					return RE::BSContainer::ForEachResult::kStop;
				if (a_ref->IsDeleted() || a_ref->IsDisabled())
					return RE::BSContainer::ForEachResult::kContinue;

				auto* base = a_ref->GetBaseObject();
				auto* activ = base ? base->As<RE::TESObjectACTI>() : nullptr;
				if (!activ || !activ->waterForm)
					return RE::BSContainer::ForEachResult::kContinue;

				const auto& bounds = activ->boundData;
				const float minX = static_cast<float>(bounds.boundMin.x);
				const float minY = static_cast<float>(bounds.boundMin.y);
				const float minZ = static_cast<float>(bounds.boundMin.z);
				const float maxX = static_cast<float>(bounds.boundMax.x);
				const float maxY = static_cast<float>(bounds.boundMax.y);
				const float maxZ = static_cast<float>(bounds.boundMax.z);
				// No footprint: no plane to place.
				if (maxX - minX < 8.0f || maxY - minY < 8.0f)
					return RE::BSContainer::ForEachResult::kContinue;

				const float scale = a_ref->GetScale();
				// A deep volume puts its surface somewhere the bounds do not name.
				if (!(scale > 0.0f) || (maxZ - minZ) * scale > kWaterActivatorMaxThickness)
					return RE::BSContainer::ForEachResult::kContinue;

				const RE::NiPoint3 localCentre{ (minX + maxX) * 0.5f, (minY + maxY) * 0.5f, (minZ + maxZ) * 0.5f };

				RE::NiPoint3 worldCentre;
				float axisX[2] = { 1.0f, 0.0f };
				float axisY[2] = { 0.0f, 1.0f };
				if (auto* node = a_ref->Get3D()) {
					worldCentre = node->world * localCentre;
					// Normalize the rotation axes for the shader; world extents include the reference scale.
					const auto& rot = node->world.rotate;
					const float ax = rot.entry[0][0];
					const float ay = rot.entry[1][0];
					const float bx = rot.entry[0][1];
					const float by = rot.entry[1][1];
					const float lenX = std::sqrt(ax * ax + ay * ay);
					const float lenY = std::sqrt(bx * bx + by * by);
					if (lenX > 1e-4f && lenY > 1e-4f) {
						axisX[0] = ax / lenX;
						axisX[1] = ay / lenX;
						axisY[0] = bx / lenY;
						axisY[1] = by / lenY;
					}
				} else {
					// No 3D: the engine keeps water activators axis-aligned in practice.
					worldCentre = a_ref->GetPosition() + localCentre * scale;
				}

				if (!std::isfinite(worldCentre.z))
					return RE::BSContainer::ForEachResult::kContinue;

				WaterSurfaceSnapshot::Rect rect{};
				rect.centerX = worldCentre.x;
				rect.centerY = worldCentre.y;
				rect.halfX = (maxX - minX) * 0.5f * scale;
				rect.halfY = (maxY - minY) * 0.5f * scale;
				rect.kind = 2.0f;
				rect.rot[0] = axisX[0];
				rect.rot[1] = axisX[1];
				rect.rot[2] = axisY[0];
				rect.rot[3] = axisY[1];

				WaterSurfaceSnapshot snapshot{ worldCentre.z, { rect }, 0.0f, 0.0f, 0.0f, false, {} };
				const auto* waterForm = EffectiveWaterForm(activ->waterForm, worldCentre, "water activator");
				snapshot.velocity = WaterNormalScrollVelocity(waterForm);
				if (auto* root = a_ref->Get3D()) {
					std::vector<MeshWaterShape> shapes;
					CollectMeshWaterShapes(root, shapes);
					for (const auto& mesh : shapes) {
						if (!mesh.vertexUV)
							continue;
						snapshot.shape.reset(mesh.shape);
						snapshot.usesMeshUV = true;
						snapshot.meshUVVelocity = WaterMeshUVVelocity(waterForm);
						break;
					}
				}
				found.push_back(std::move(snapshot));
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
	}

	auto sameSurface = [](const WaterSurfaceSnapshot& a_lhs, const WaterSurfaceSnapshot& a_rhs) {
		if (std::abs(a_lhs.surfaceZ - a_rhs.surfaceZ) > 2.0f ||
			a_lhs.rects.size() != a_rhs.rects.size() ||
			a_lhs.hasSphere != a_rhs.hasSphere)
			return false;
		for (size_t i = 0; i < a_lhs.rects.size(); ++i) {
			const auto& lhs = a_lhs.rects[i];
			const auto& rhs = a_rhs.rects[i];
			if (std::abs(lhs.centerX - rhs.centerX) > 4.0f ||
				std::abs(lhs.centerY - rhs.centerY) > 4.0f ||
				std::abs(lhs.halfX - rhs.halfX) > 1.0f ||
				std::abs(lhs.halfY - rhs.halfY) > 1.0f ||
				std::abs(lhs.kind - rhs.kind) > 0.1f)
				return false;
			for (int k = 0; k < 4; ++k) {
				if (std::abs(lhs.rot[k] - rhs.rot[k]) > 1e-3f)
					return false;
			}
		}
		if (a_lhs.hasSphere) {
			if (std::abs(a_lhs.sphereX - a_rhs.sphereX) > 4.0f ||
				std::abs(a_lhs.sphereY - a_rhs.sphereY) > 4.0f ||
				std::abs(a_lhs.sphereRadius - a_rhs.sphereRadius) > 1.0f)
				return false;
		}
		return true;
	};
	for (const auto& oldSurface : waterActivatorSurfaces) {
		bool stillPresent = false;
		for (const auto& surface : found) {
			if (sameSurface(oldSurface, surface)) {
				stillPresent = true;
				break;
			}
		}
		if (!stillPresent)
			InvalidateWaterMaskAt(oldSurface);
	}
	for (const auto& surface : found) {
		bool alreadyKnown = false;
		for (const auto& oldSurface : waterActivatorSurfaces) {
			if (sameSurface(oldSurface, surface)) {
				alreadyKnown = true;
				break;
			}
		}
		if (!alreadyKnown)
			InvalidateWaterMaskAt(surface);
	}

	waterActivatorSurfaces = std::move(found);
}

void WaterEffects::InvalidateWaterMaskAt(const WaterSurfaceSnapshot& a_surface)
{
	for (const auto& rect : a_surface.rects) {
		const float worldHalfX = rect.WorldHalfX();
		const float worldHalfY = rect.WorldHalfY();
		const int cellX0 = static_cast<int>(std::floor((rect.centerX - worldHalfX) / 4096.0f));
		const int cellX1 = static_cast<int>(std::floor((rect.centerX + worldHalfX) / 4096.0f));
		const int cellY0 = static_cast<int>(std::floor((rect.centerY - worldHalfY) / 4096.0f));
		const int cellY1 = static_cast<int>(std::floor((rect.centerY + worldHalfY) / 4096.0f));
		for (int cellY = cellY0; cellY <= cellY1; ++cellY) {
			for (int cellX = cellX0; cellX <= cellX1; ++cellX) {
				// Clear the slot only while it still holds this cell: another cell's tile must stay uploaded.
				const int index = MaskSlotOf(cellY) * MaskSlots + MaskSlotOf(cellX);
				const std::int64_t key = MaskCellKey(cellX, cellY);
				if (waterMaskSlotCell[static_cast<size_t>(index)] == key) {
					waterMaskSlotCell[static_cast<size_t>(index)] = kMaskSlotEmpty;
					if (waterCellHeightSlotCell[static_cast<size_t>(index)] == key)
						waterCellHeightSlotCell[static_cast<size_t>(index)] = kMaskSlotEmpty;
				}
			}
		}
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
				waterMeshCache.clear();
			}
		}
	}

	if (!waterMaskReady) {
		waterMaskData.fill(kHeightNone);
		std::fill(waterVelocityData.begin(), waterVelocityData.end(), 0u);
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

	// Runs the activator scan, which can invalidate the slots it covers, so it precedes the missing count.
	SnapshotWaterSurfaces();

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

	const int budget = missing > slotCount / 2 ? kMaskTilesPerFrameCatchUp : kMaskTilesPerFrame;

	// Start the sweep at the camera cell: unloaded slots ahead of it in cursor order otherwise starve its tile for seconds.
	{
		const int camSlot = MaskSlotOf(camCellY) * MaskSlots + MaskSlotOf(camCellX);
		const std::int64_t camKey = MaskCellKey(camCellX, camCellY);
		if (waterMaskSlotCell[static_cast<size_t>(camSlot)] != camKey ||
			(hasHeight && waterCellHeightSlotCell[static_cast<size_t>(camSlot)] != camKey))
			waterMaskSlotCursor = MaskRadius * MaskSlots + MaskRadius;
	}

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
			bool tileHasWater = false;
			for (int y = 0; y < MaskTexelsPerCell && !tileHasWater; ++y) {
				const auto* row = waterMaskData.data() + static_cast<size_t>(slotY * MaskTexelsPerCell + y) * MaskResolution + slotX * MaskTexelsPerCell;
				for (int x = 0; x < MaskTexelsPerCell; ++x) {
					if (row[x] > kHeightNone) {
						tileHasWater = true;
						break;
					}
				}
			}
			waterCellHeightData[static_cast<size_t>(index) * 2 + 1] = tileHasWater ? 3.0f : 2.0f;
			heightDirty = true;
		}

		D3D11_BOX tileBox{};
		tileBox.left = static_cast<UINT>(slotX * MaskTexelsPerCell);
		const auto right = static_cast<UINT>(tileBox.left + MaskTexelsPerCell);
		tileBox.right = right;
		tileBox.top = static_cast<UINT>(slotY * MaskTexelsPerCell);
		tileBox.bottom = tileBox.top + static_cast<UINT>(MaskTexelsPerCell);
		tileBox.front = 0;
		tileBox.back = 1;
		globals::d3d::context->UpdateSubresource(waterMaskTex.get(), 0, &tileBox,
			waterMaskData.data() + static_cast<size_t>(tileBox.top) * MaskResolution + tileBox.left, MaskResolution * sizeof(float), 0);
		if (waterVelocityTex && waterVelocityView && !waterVelocityData.empty()) {
			const size_t velocityStride = MaskResolution * sizeof(std::uint32_t);
			globals::d3d::context->UpdateSubresource(waterVelocityTex.get(), 0, &tileBox,
				waterVelocityData.data() + static_cast<size_t>(tileBox.top) * MaskResolution + tileBox.left, velocityStride, 0);
		}
	}
	waterMaskSlotCursor = (waterMaskSlotCursor + attempts) % slotCount;

	if (heightDirty) {
		globals::d3d::context->UpdateSubresource(waterCellHeightTex.get(), 0, nullptr,
			waterCellHeightData.data(), MaskSlots * 2 * sizeof(float), 0);
	}
}

namespace
{
	// Occluder set covers every active point light out to its reach plus this margin, so the bound BVH stays
	// complete while a light drifts and the worker rebuilds in the background.
	constexpr float kBvhMargin = 256.0f;
	constexpr float kBvhTriggerDist = 128.0f;
	constexpr float kBvhCameraTriggerDist = 512.0f;
	// Must match SHORE_REACH_METRES in ReflectedCaustics.hlsli.
	constexpr float kBvhDirectionalReachMetres = 20.0f;
	constexpr float kBvhDirectionalRadius = kBvhDirectionalReachMetres * 70.0f + kBvhCameraTriggerDist + kBvhMargin;
	constexpr std::uint32_t kBvhRefreshFrames = 120;
	// Large city ground panels can span most of a cell in single triangles. Keep those occluders,
	// but drop multi-cell giant meshes: their AABBs overlap huge regions and make traversal visit
	// nodes far outside any caustic reach.
	constexpr float kBvhMaxEdge = 8192.0f;
	constexpr std::uint32_t kBvhMaxTris = 262144;
	constexpr std::uint32_t kBvhLeafSize = 4;
	constexpr std::uint32_t kBvhRetryFrames = 60;
	constexpr int kBvhBins = 12;
	constexpr std::uint32_t kBvhMaxDepth = 64;
	// Subdivide oversized occluder triangles (longest-edge bisection) so building panels do not
	// inflate ancestor AABBs. Split the largest triangles first while the existing triangle
	// budget lasts, so every original occluder stays represented.
	constexpr float kBvhSplitEdgeSq = 256.0f * 256.0f;
	constexpr int kBvhSplitMaxDepth = 6;
	// Must match SHORE_TRACE_GROUPS in ReflectedCausticsTraceCS.hlsl.
	constexpr std::uint32_t kCausticsTraceGroups = 512u;

	std::uint32_t NextPow2(std::uint32_t a_value)
	{
		std::uint32_t result = 64;
		while (result < a_value)
			result <<= 1;
		return result;
	}
}

WaterEffects::~WaterEffects()
{
	StopBvhWorker();
	ReleaseReflectedCausticsResources();
}

void WaterEffects::EnsureBvhWorker()
{
	if (bvhWorker.joinable())
		return;
	bvhWorkerRunning = true;
	bvhWorker = std::thread(&WaterEffects::BvhWorkerLoop, this);
}

void WaterEffects::StopBvhWorker()
{
	{
		std::lock_guard<std::mutex> lock(bvhMutex);
		bvhWorkerRunning = false;
	}
	bvhCv.notify_all();
	if (bvhWorker.joinable())
		bvhWorker.join();
}

void WaterEffects::BuildBvhCpu(std::vector<BvhTriInput>&& a_tris, std::vector<BvhTriGpu>& a_outTris, std::vector<BvhNodeGpu>& a_outNodes,
	float a_outOrigin[3], float a_outStep[3])
{
	for (int k = 0; k < 3; ++k) {
		a_outOrigin[k] = 0.0f;
		a_outStep[k] = 1.0f;
	}
	const auto originalCount = static_cast<std::uint32_t>(a_tris.size());
	if (originalCount == 0) {
		a_outTris.clear();
		a_outNodes.clear();
		BvhNodeGpu leaf{};
		leaf.data[3] = 0x80000000u;
		a_outNodes.push_back(leaf);
		return;
	}

	// Split large occluder triangles before the SAH build; see kBvhSplitEdgeSq.
	auto triEdgeSq = [](const BvhTriInput& t) {
		float d01 = 0.0f, d02 = 0.0f, d12 = 0.0f;
		for (int k = 0; k < 3; ++k) {
			const float ab = t.a[k] - t.b[k];
			const float ac = t.a[k] - t.c[k];
			const float bc = t.b[k] - t.c[k];
			d01 += ab * ab;
			d02 += ac * ac;
			d12 += bc * bc;
		}
		return std::max({ d01, d02, d12 });
	};
	auto largestEdge = [](const BvhTriInput& t) {
		float d01 = 0.0f, d02 = 0.0f, d12 = 0.0f;
		for (int k = 0; k < 3; ++k) {
			const float ab = t.a[k] - t.b[k];
			const float ac = t.a[k] - t.c[k];
			const float bc = t.b[k] - t.c[k];
			d01 += ab * ab;
			d02 += ac * ac;
			d12 += bc * bc;
		}
		if (d01 >= d02 && d01 >= d12)
			return std::tuple<float, int>{ d01, 0 };
		if (d02 >= d12)
			return std::tuple<float, int>{ d02, 1 };
		return std::tuple<float, int>{ d12, 2 };
	};
	auto makeTri = [](const float* p0, const float* p1, const float* p2) {
		BvhTriInput out{};
		for (int k = 0; k < 3; ++k) {
			out.a[k] = p0[k];
			out.b[k] = p1[k];
			out.c[k] = p2[k];
		}
		return out;
	};
	// Bisect the longest edge. The directed edge follows the original winding so each piece keeps
	// the source orientation.
	auto splitRec = [&](auto&& self, const BvhTriInput& t, int depth, std::vector<BvhTriInput>& out) -> void {
		const auto [edgeSq, edgeIndex] = largestEdge(t);
		if (edgeSq <= kBvhSplitEdgeSq || depth >= kBvhSplitMaxDepth) {
			out.push_back(t);
			return;
		}
		const float* pa = nullptr;
		const float* pb = nullptr;
		const float* pc = nullptr;
		if (edgeIndex == 0) {
			pa = t.a;
			pb = t.b;
			pc = t.c;
		} else if (edgeIndex == 1) {
			pa = t.c;
			pb = t.a;
			pc = t.b;
		} else {
			pa = t.b;
			pb = t.c;
			pc = t.a;
		}
		float mid[3];
		for (int k = 0; k < 3; ++k)
			mid[k] = (pa[k] + pb[k]) * 0.5f;
		self(self, makeTri(pa, mid, pc), depth + 1, out);
		self(self, makeTri(mid, pb, pc), depth + 1, out);
	};

	std::vector<std::uint32_t> largeIndices;
	for (std::uint32_t i = 0; i < originalCount; ++i) {
		if (triEdgeSq(a_tris[i]) > kBvhSplitEdgeSq)
			largeIndices.push_back(i);
	}
	if (!largeIndices.empty()) {
		std::sort(largeIndices.begin(), largeIndices.end(), [&](std::uint32_t l, std::uint32_t r) {
			const float ls = triEdgeSq(a_tris[l]);
			const float rs = triEdgeSq(a_tris[r]);
			if (ls != rs)
				return ls > rs;
			return l < r;
		});
		std::vector<std::uint8_t> splitFlag(originalCount, 0);
		std::size_t expandedCount = originalCount;
		std::vector<BvhTriInput> pieces;
		pieces.reserve(64);
		for (const auto index : largeIndices) {
			if (expandedCount >= kBvhMaxTris)
				break;
			pieces.clear();
			splitRec(splitRec, a_tris[index], 0, pieces);
			const std::size_t extra = pieces.size() - 1;
			if (expandedCount + extra > kBvhMaxTris)
				continue;
			splitFlag[index] = 1;
			expandedCount += extra;
		}
		bool anySplit = false;
		for (const auto flag : splitFlag)
			anySplit = anySplit || flag != 0;
		if (anySplit) {
			std::vector<BvhTriInput> expanded;
			expanded.reserve(expandedCount);
			for (std::uint32_t i = 0; i < originalCount; ++i) {
				if (splitFlag[i]) {
					pieces.clear();
					splitRec(splitRec, a_tris[i], 0, pieces);
					expanded.insert(expanded.end(), pieces.begin(), pieces.end());
				} else {
					expanded.push_back(a_tris[i]);
				}
			}
			a_tris = std::move(expanded);
		}
	}

	const auto count = static_cast<std::uint32_t>(a_tris.size());

	struct TriBounds
	{
		float centroid[3];
		float mn[3];
		float mx[3];
	};
	std::vector<TriBounds> info(count);
	float globalMn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
	float globalMx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
	for (std::uint32_t i = 0; i < count; ++i) {
		const auto& t = a_tris[i];
		for (int k = 0; k < 3; ++k) {
			const float a = t.a[k];
			const float b = t.b[k];
			const float c = t.c[k];
			info[i].mn[k] = std::min({ a, b, c });
			info[i].mx[k] = std::max({ a, b, c });
			info[i].centroid[k] = (a + b + c) / 3.0f;
			globalMn[k] = std::min(globalMn[k], info[i].mn[k]);
			globalMx[k] = std::max(globalMx[k], info[i].mx[k]);
		}
	}
	float axisGuard[3] = { 0.0f, 0.0f, 0.0f };
	for (int k = 0; k < 3; ++k) {
		const float coordMax = std::max(std::abs(globalMn[k]), std::abs(globalMx[k]));
		const float coordUlp = coordMax > 0.0f ? std::nextafterf(coordMax, std::numeric_limits<float>::infinity()) - coordMax : 1.0e-6f;
		// Expand quantized bounds by several ULPs so float decode rounding (including fused
		// mad) can never move a decoded bound inside the exact float bound.
		axisGuard[k] = std::max(coordUlp * 8.0f, 1.0e-4f);
		a_outOrigin[k] = globalMn[k] - axisGuard[k];
		const double extent = (static_cast<double>(globalMx[k]) + 2.0 * axisGuard[k]) - static_cast<double>(a_outOrigin[k]);
		float step = extent > 0.0 ? static_cast<float>(extent / 65535.0) : 1.0f / 65535.0f;
		while (static_cast<double>(a_outOrigin[k]) + 65535.0 * static_cast<double>(step) <
			   static_cast<double>(globalMx[k]) + 2.0 * static_cast<double>(axisGuard[k]))
			step = std::nextafterf(step, std::numeric_limits<float>::infinity());
		a_outStep[k] = step;
	}
	std::vector<std::uint32_t> order(count);
	for (std::uint32_t i = 0; i < count; ++i)
		order[i] = i;

	a_outNodes.clear();
	a_outNodes.reserve(static_cast<size_t>(count) * 2);

	auto areaOf = [](const float* a_mn, const float* a_mx) {
		const float dx = a_mx[0] - a_mn[0];
		const float dy = a_mx[1] - a_mn[1];
		const float dz = a_mx[2] - a_mn[2];
		return dx * dy + dy * dz + dz * dx;
	};
	auto packBounds = [&](BvhNodeGpu& a_node, const float* a_mn, const float* a_mx) {
		for (int k = 0; k < 3; ++k) {
			const double origin = static_cast<double>(a_outOrigin[k]);
			const double step = static_cast<double>(a_outStep[k]);
			const double guard = static_cast<double>(axisGuard[k]);
			const double lo = std::floor((static_cast<double>(a_mn[k]) - guard - origin) / step);
			const double hi = std::ceil((static_cast<double>(a_mx[k]) + guard - origin) / step);
			const std::uint32_t qmn = static_cast<std::uint32_t>(std::clamp(lo, 0.0, 65535.0));
			const std::uint32_t qmx = static_cast<std::uint32_t>(std::clamp(hi, 0.0, 65535.0));
			a_node.data[k] = qmn | (qmx << 16);
		}
	};

	auto build = [&](auto&& self, std::uint32_t a_start, std::uint32_t a_count, std::uint32_t a_depth) -> std::uint32_t {
		const auto nodeIndex = static_cast<std::uint32_t>(a_outNodes.size());
		a_outNodes.emplace_back(BvhNodeGpu{});

		float mn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
		float mx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
		float cmn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
		float cmx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
		for (std::uint32_t i = a_start; i < a_start + a_count; ++i) {
			const auto& tb = info[order[i]];
			for (int k = 0; k < 3; ++k) {
				mn[k] = std::min(mn[k], tb.mn[k]);
				mx[k] = std::max(mx[k], tb.mx[k]);
				cmn[k] = std::min(cmn[k], tb.centroid[k]);
				cmx[k] = std::max(cmx[k], tb.centroid[k]);
			}
		}

		if (a_count <= kBvhLeafSize) {
			auto& node = a_outNodes[nodeIndex];
			packBounds(node, mn, mx);
			// High bit marks a leaf; low 3 bits hold the triangle count and the rest the first triangle.
			node.data[3] = 0x80000000u | (a_start << 3) | a_count;
			return nodeIndex;
		}

		// Binned SAH picks the axis and split that minimize count * surface area.
		int bestAxis = -1;
		int bestSplit = -1;
		float bestCost = std::numeric_limits<float>::max();
		float bestLeftArea = 0.0f;
		float bestRightArea = 0.0f;
		if (a_depth < kBvhMaxDepth) {
			for (int axis = 0; axis < 3; ++axis) {
				const float extent = cmx[axis] - cmn[axis];
				if (!(extent > 1e-6f))
					continue;
				const float scale = static_cast<float>(kBvhBins) / extent;
				int binCount[kBvhBins] = {};
				float binMn[kBvhBins][3];
				float binMx[kBvhBins][3];
				for (int b = 0; b < kBvhBins; ++b) {
					for (int k = 0; k < 3; ++k) {
						binMn[b][k] = std::numeric_limits<float>::max();
						binMx[b][k] = -std::numeric_limits<float>::max();
					}
				}
				for (std::uint32_t i = a_start; i < a_start + a_count; ++i) {
					const auto& tb = info[order[i]];
					int bin = static_cast<int>((tb.centroid[axis] - cmn[axis]) * scale);
					bin = std::clamp(bin, 0, kBvhBins - 1);
					++binCount[bin];
					for (int k = 0; k < 3; ++k) {
						binMn[bin][k] = std::min(binMn[bin][k], tb.mn[k]);
						binMx[bin][k] = std::max(binMx[bin][k], tb.mx[k]);
					}
				}

				float rightMn[kBvhBins][3];
				float rightMx[kBvhBins][3];
				int rightCount[kBvhBins];
				{
					int rc = 0;
					float rmn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
					float rmx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
					for (int b = kBvhBins - 1; b >= 0; --b) {
						rc += binCount[b];
						for (int k = 0; k < 3; ++k) {
							rmn[k] = std::min(rmn[k], binMn[b][k]);
							rmx[k] = std::max(rmx[k], binMx[b][k]);
						}
						rightCount[b] = rc;
						for (int k = 0; k < 3; ++k) {
							rightMn[b][k] = rmn[k];
							rightMx[b][k] = rmx[k];
						}
					}
				}

				int lc = 0;
				float lmn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
				float lmx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
				for (int b = 0; b < kBvhBins - 1; ++b) {
					lc += binCount[b];
					for (int k = 0; k < 3; ++k) {
						lmn[k] = std::min(lmn[k], binMn[b][k]);
						lmx[k] = std::max(lmx[k], binMx[b][k]);
					}
					const int rc = static_cast<int>(a_count) - lc;
					if (lc == 0 || rc <= 0)
						continue;
					const float areaL = areaOf(lmn, lmx);
					const float areaR = areaOf(rightMn[b + 1], rightMx[b + 1]);
					const float cost = static_cast<float>(lc) * areaL +
					                   static_cast<float>(rc) * areaR;
					if (cost < bestCost) {
						bestCost = cost;
						bestAxis = axis;
						bestSplit = b;
						bestLeftArea = areaL;
						bestRightArea = areaR;
					}
				}
			}
		}

		bool sahSplit = bestAxis >= 0;
		std::uint32_t leftCount = 0;
		if (sahSplit) {
			const float extent = cmx[bestAxis] - cmn[bestAxis];
			const float scale = static_cast<float>(kBvhBins) / extent;
			std::uint32_t lo = a_start;
			std::uint32_t hi = a_start + a_count;
			while (lo < hi) {
				const auto& tb = info[order[lo]];
				int bin = static_cast<int>((tb.centroid[bestAxis] - cmn[bestAxis]) * scale);
				bin = std::clamp(bin, 0, kBvhBins - 1);
				if (bin <= bestSplit) {
					++lo;
				} else {
					--hi;
					std::swap(order[lo], order[hi]);
				}
			}
			leftCount = lo - a_start;
		}
		if (leftCount == 0 || leftCount >= a_count) {
			// Fallback: longest centroid axis median split.
			int axis = 0;
			for (int k = 1; k < 3; ++k) {
				if (cmx[k] - cmn[k] > cmx[axis] - cmn[axis])
					axis = k;
			}
			const std::uint32_t mid = a_start + a_count / 2;
			std::nth_element(order.begin() + a_start, order.begin() + mid, order.begin() + a_start + a_count,
				[&](std::uint32_t l, std::uint32_t r) { return info[l].centroid[axis] < info[r].centroid[axis]; });
			leftCount = mid - a_start;
			sahSplit = false;
		}

		float leftArea = bestLeftArea;
		float rightArea = bestRightArea;
		if (!sahSplit) {
			float lmn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float lmx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
			float rmn[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float rmx[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
			for (std::uint32_t i = a_start; i < a_start + leftCount; ++i) {
				const auto& tb = info[order[i]];
				for (int k = 0; k < 3; ++k) {
					lmn[k] = std::min(lmn[k], tb.mn[k]);
					lmx[k] = std::max(lmx[k], tb.mx[k]);
				}
			}
			for (std::uint32_t i = a_start + leftCount; i < a_start + a_count; ++i) {
				const auto& tb = info[order[i]];
				for (int k = 0; k < 3; ++k) {
					rmn[k] = std::min(rmn[k], tb.mn[k]);
					rmx[k] = std::max(rmx[k], tb.mx[k]);
				}
			}
			leftArea = areaOf(lmn, lmx);
			rightArea = areaOf(rmn, rmx);
		}

		// Emit the higher-surface-area child first so stackless preorder finds blockers earlier on
		// blocked rays. The any-hit result is unchanged because both subtrees still run.
		const bool leftFirst = leftArea >= rightArea;
		if (leftFirst) {
			self(self, a_start, leftCount, a_depth + 1);
			self(self, a_start + leftCount, a_count - leftCount, a_depth + 1);
		} else {
			self(self, a_start + leftCount, a_count - leftCount, a_depth + 1);
			self(self, a_start, leftCount, a_depth + 1);
		}
		auto& node = a_outNodes[nodeIndex];
		packBounds(node, mn, mx);
		node.data[3] = static_cast<std::uint32_t>(a_outNodes.size());
		return nodeIndex;
	};
	build(build, 0, count, 0);

	a_outTris.resize(count);
	for (std::uint32_t i = 0; i < count; ++i) {
		const auto& t = a_tris[order[i]];
		BvhTriGpu out{};
		for (int k = 0; k < 3; ++k) {
			out.a[k] = t.a[k];
			out.e1[k] = t.b[k] - t.a[k];
			out.e2[k] = t.c[k] - t.a[k];
		}
		a_outTris[i] = out;
	}
}

void WaterEffects::BvhWorkerLoop()
{
	while (true) {
		std::vector<BvhTriInput> input;
		std::uint32_t jobSceneStamp = 0;
		{
			std::unique_lock<std::mutex> lock(bvhMutex);
			bvhCv.wait(lock, [this] { return !bvhWorkerRunning || bvhJobPending; });
			if (!bvhWorkerRunning)
				break;
			input = std::move(bvhJobTris);
			jobSceneStamp = bvhJobSceneStamp;
			bvhJobPending = false;
		}

		std::vector<BvhTriGpu> outTris;
		std::vector<BvhNodeGpu> outNodes;
		float outOrigin[3] = {};
		float outStep[3] = { 1.0f, 1.0f, 1.0f };
		bool buildFailed = false;
		try {
			BuildBvhCpu(std::move(input), outTris, outNodes, outOrigin, outStep);
		} catch (...) {
			buildFailed = true;
		}

		std::lock_guard<std::mutex> lock(bvhMutex);
		if (buildFailed) {
			bvhResultTris.clear();
			bvhResultNodes.clear();
			std::fill_n(bvhResultOrigin, 3, 0.0f);
			std::fill_n(bvhResultStep, 3, 1.0f);
		} else {
			bvhResultTris = std::move(outTris);
			bvhResultNodes = std::move(outNodes);
			for (int k = 0; k < 3; ++k) {
				bvhResultOrigin[k] = outOrigin[k];
				bvhResultStep[k] = outStep[k];
			}
		}
		bvhResultSceneStamp = jobSceneStamp;
		bvhResultFailed = buildFailed;
		bvhResultReady = true;
	}
}

void WaterEffects::PumpBvhResult()
{
	std::vector<BvhTriGpu> gpuTris;
	std::vector<BvhNodeGpu> nodes;
	float origin[3] = {};
	float step[3] = { 1.0f, 1.0f, 1.0f };
	std::uint32_t resultSceneStamp = 0;
	bool resultFailed = false;
	{
		std::lock_guard<std::mutex> lock(bvhMutex);
		if (!bvhResultReady)
			return;
		gpuTris = std::move(bvhResultTris);
		nodes = std::move(bvhResultNodes);
		for (int k = 0; k < 3; ++k) {
			origin[k] = bvhResultOrigin[k];
			step[k] = bvhResultStep[k];
		}
		resultSceneStamp = bvhResultSceneStamp;
		resultFailed = bvhResultFailed;
		bvhResultFailed = false;
		bvhResultReady = false;
	}
	bvhJobInFlight = false;
	if (resultSceneStamp != bvhSceneStamp)
		return;
	if (resultFailed) {
		logger::error("[WaterEffects] Caustics BVH build failed");
		bvhReady = false;
		bvhTriCount = 0;
		bvhNodeCount = 0;
		bvhHasCameraCoverage = false;
		return;
	}

	const auto triCapacity = NextPow2(static_cast<std::uint32_t>(gpuTris.size()));
	const auto nodeCapacity = NextPow2(static_cast<std::uint32_t>(nodes.size()));
	try {
		if (!bvhTriBuffer || bvhTriCapacity < triCapacity) {
			bvhTriBuffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<BvhTriGpu>(static_cast<uint64_t>(triCapacity), false, true), triCapacity, "WaterEffects::BvhTris");
			bvhTriBuffer->CreateSRV();
			bvhTriCapacity = triCapacity;
		}
		if (!bvhNodeBuffer || bvhNodeCapacity < nodeCapacity) {
			bvhNodeBuffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<BvhNodeGpu>(static_cast<uint64_t>(nodeCapacity), false, true), nodeCapacity, "WaterEffects::BvhNodes");
			bvhNodeBuffer->CreateSRV();
			bvhNodeCapacity = nodeCapacity;
		}
		bvhTriBuffer->UpdatePartial(gpuTris.data(), gpuTris.size() * sizeof(BvhTriGpu));
		bvhNodeBuffer->UpdatePartial(nodes.data(), nodes.size() * sizeof(BvhNodeGpu));
	} catch (const std::exception& e) {
		logger::error("[WaterEffects] Failed to upload caustics BVH: {}", e.what());
		bvhTriBuffer.reset();
		bvhNodeBuffer.reset();
		bvhTriCapacity = 0;
		bvhNodeCapacity = 0;
		bvhTriCount = 0;
		bvhNodeCount = 0;
		bvhHasCameraCoverage = false;
		bvhReady = false;
		return;
	} catch (...) {
		logger::error("[WaterEffects] Failed to upload caustics BVH");
		bvhTriBuffer.reset();
		bvhNodeBuffer.reset();
		bvhTriCapacity = 0;
		bvhNodeCapacity = 0;
		bvhTriCount = 0;
		bvhNodeCount = 0;
		bvhHasCameraCoverage = false;
		bvhReady = false;
		return;
	}
	bvhTriCount = static_cast<std::uint32_t>(gpuTris.size());
	bvhNodeCount = static_cast<std::uint32_t>(nodes.size());
	bvhLights = bvhPendingLights;
	bvhLightCount = bvhPendingLightCount;
	bvhCameraPos[0] = bvhPendingCameraPos[0];
	bvhCameraPos[1] = bvhPendingCameraPos[1];
	bvhCameraPos[2] = bvhPendingCameraPos[2];
	for (int k = 0; k < 3; ++k) {
		bvhOrigin[k] = origin[k];
		bvhStep[k] = step[k];
	}
	bvhHasCameraCoverage = true;
	bvhBuiltFrame = frameCounter;
	bvhReady = true;
}

void WaterEffects::UpdateBvhSceneIdentity()
{
	auto* tes = globals::game::tes;
	const bool interior = Util::IsInterior();
	const void* key = nullptr;
	if (tes) {
		if (interior) {
			key = tes->interiorCell;
		} else {
			const auto& camPos = globals::game::frameBufferCached.GetCameraPosAdjust();
			if (auto* cell = tes->GetCell(RE::NiPoint3{ camPos.x, camPos.y, camPos.z }))
				key = cell->GetRuntimeData().worldSpace;
		}
	}
	if (interior == bvhSceneInterior && key == bvhSceneKey)
		return;
	bvhSceneInterior = interior;
	bvhSceneKey = key;
	++bvhSceneStamp;
	bvhReady = false;
	bvhTriCount = 0;
	bvhNodeCount = 0;
	bvhHasCameraCoverage = false;
	bvhLastAttemptFrame = 0;
	bvhOrigin[0] = bvhOrigin[1] = bvhOrigin[2] = 0.0f;
	bvhStep[0] = bvhStep[1] = bvhStep[2] = 1.0f;
	waterMeshCache.clear();
	waterSurfaceSnapshot.clear();
	waterShapeSnapshot.clear();
	waterRootSnapshot = nullptr;
	waterActivatorSurfaces.clear();
	waterActivatorCellX = std::numeric_limits<int>::max();
	waterActivatorCellY = std::numeric_limits<int>::max();
	waterActivatorScanFrame = 0;
	snapshotFrame = 0xFFFFFFFFu;
}

void WaterEffects::RebuildBvhIfNeeded()
{
	PumpBvhResult();

	if (bvhJobInFlight)
		return;

	const int lightCount = activePointLightCount;
	const bool directionalCoverage = !Util::IsInterior();
	if (lightCount == 0 && !directionalCoverage) {
		bvhReady = false;
		bvhTriCount = 0;
		bvhNodeCount = 0;
		bvhOrigin[0] = bvhOrigin[1] = bvhOrigin[2] = 0.0f;
		bvhStep[0] = bvhStep[1] = bvhStep[2] = 1.0f;
		bvhLastAttemptFrame = 0;
		return;
	}

	const auto& cameraPos = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float camDx = cameraPos.x - bvhCameraPos[0];
	const float camDy = cameraPos.y - bvhCameraPos[1];
	const float camDz = cameraPos.z - bvhCameraPos[2];
	const bool cameraMoved = directionalCoverage && (!bvhHasCameraCoverage || camDx * camDx + camDy * camDy + camDz * camDz > kBvhCameraTriggerDist * kBvhCameraTriggerDist);
	bool needsBuild = !bvhReady || bvhLightCount != lightCount || frameCounter - bvhBuiltFrame >= kBvhRefreshFrames || cameraMoved;
	for (int i = 0; i < lightCount && !needsBuild; ++i) {
		const auto& cur = activePointLights[i];
		const auto& old = bvhLights[i];
		const float dx = cur.x - old.x;
		const float dy = cur.y - old.y;
		const float dz = cur.z - old.z;
		if (cur.light != old.light ||
			dx * dx + dy * dy + dz * dz > kBvhTriggerDist * kBvhTriggerDist ||
			std::abs(cur.reach - old.reach) > 32.0f)
			needsBuild = true;
	}
	if (!needsBuild)
		return;
	if (!bvhReady && bvhLastAttemptFrame != 0 && frameCounter - bvhLastAttemptFrame < kBvhRetryFrames)
		return;
	bvhLastAttemptFrame = frameCounter;

	SnapshotWaterSurfaces();
	if (waterSurfaceSnapshot.empty()) {
		if (!directionalCoverage)
			return;
		// Cell water can exist without an entry in waterObjects. Keep the BVH alive when a nearby
		// loaded exterior cell has a water plane, because static cover must still occlude it.
		bool nearbyCellWater = false;
		if (auto* tes = globals::game::tes) {
			const int camCellX = static_cast<int>(std::floor(cameraPos.x / 4096.0f));
			const int camCellY = static_cast<int>(std::floor(cameraPos.y / 4096.0f));
			for (int dy = -1; dy <= 1 && !nearbyCellWater; ++dy) {
				for (int dx = -1; dx <= 1 && !nearbyCellWater; ++dx) {
					auto* cell = tes->GetCell(RE::NiPoint3{
						static_cast<float>(camCellX + dx) * 4096.0f + 2048.0f,
						static_cast<float>(camCellY + dy) * 4096.0f + 2048.0f,
						cameraPos.z });
					if (cell && cell->IsAttached() && cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater))
						nearbyCellWater = true;
				}
			}
		}
		if (!nearbyCellWater)
			return;
	}

	std::vector<BvhTriInput> tris;
	tris.reserve(4096);
	bool triLimitHit = false;

	auto nearAnyOccluderTarget = [&](float a_x, float a_y, float a_z, float a_extraRadius) {
		if (directionalCoverage) {
			const float cr = kBvhDirectionalRadius + a_extraRadius;
			const float cdx = a_x - cameraPos.x;
			const float cdy = a_y - cameraPos.y;
			const float cdz = a_z - cameraPos.z;
			if (cdx * cdx + cdy * cdy + cdz * cdz <= cr * cr)
				return true;
		}
		for (int i = 0; i < lightCount; ++i) {
			const auto& light = activePointLights[i];
			const float r = light.reach + kBvhMargin + a_extraRadius;
			const float dx = a_x - light.x;
			const float dy = a_y - light.y;
			const float dz = a_z - light.z;
			if (dx * dx + dy * dy + dz * dz <= r * r)
				return true;
		}
		return false;
	};

	// Occluders come from the rendered scene graph, not from cell reference lists: a static can be owned by a
	// cell far from the geometry it draws, and then a local cell search never sees it.
	auto* sceneRoot = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
	if (!sceneRoot)
		return;
	auto* grassRoot = globals::game::grassManager ? globals::game::grassManager->grassNode.get() : nullptr;

	struct ShapeCandidate
	{
		RE::BSTriShape* shape;
		float nearDist;
		float radius;
	};
	std::vector<ShapeCandidate> shapeCandidates;
	std::vector<std::pair<RE::NiAVObject*, bool>> stack;
	stack.push_back({ sceneRoot, false });

	auto isWaterShape = [&](const RE::NiAVObject* a_node) {
		return std::find(waterShapeSnapshot.begin(), waterShapeSnapshot.end(), a_node) != waterShapeSnapshot.end();
	};

	while (!stack.empty()) {
		auto [node, inWater] = stack.back();
		stack.pop_back();
		if (!node || node == grassRoot)
			continue;
		if (node == waterRootSnapshot)
			inWater = true;
		inWater = inWater || isWaterShape(node);
		if (auto* childNode = node->AsNode()) {
			for (auto& child : childNode->GetChildren())
				stack.push_back({ child.get(), inWater });
		}
		auto* shape = node->AsTriShape();
		if (!shape || inWater)
			continue;
		const auto& geometryData = shape->GetGeometryRuntimeData();
		if (geometryData.skinInstance)
			continue;
		// Fog, cloud and other visual-effect meshes do not block light. They are large, often
		// invisible, and sit in open air, so leaving them in the occluder set blocks open paths.
		const auto* shaderProperty = geometryData.shaderProperty.get();
		if (!shaderProperty || shaderProperty->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			continue;
		if (shaderProperty->flags.any(
				RE::BSShaderProperty::EShaderPropertyFlag::kLODLandscape,
				RE::BSShaderProperty::EShaderPropertyFlag::kLODObjects,
				RE::BSShaderProperty::EShaderPropertyFlag::kHDLODObjects,
				RE::BSShaderProperty::EShaderPropertyFlag::kCloudLOD,
				RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting,
				RE::BSShaderProperty::EShaderPropertyFlag::kDecal))
			continue;
		if (const char* shapeName = shape->name.c_str();
			shapeName && std::string_view(shapeName) == "obj-LargeRef" && static_cast<float>(shape->worldBound.radius) > 4096.0f)
			continue;  // generated large-reference object LOD mesh

		const auto& bound = shape->worldBound;
		if (!nearAnyOccluderTarget(bound.center.x, bound.center.y, bound.center.z, bound.radius))
			continue;

		auto* rd = geometryData.rendererData;
		if (!rd || !rd->rawVertexData || !rd->rawIndexData)
			continue;
		// Positions are the first 12 bytes of each vertex, as TreeShapes reads them.
		const uint32_t stride = rd->vertexDesc.GetSize();
		const auto counts = shape->GetTrishapeRuntimeData();
		if (stride < 12 || counts.triangleCount == 0 || counts.vertexCount == 0)
			continue;

		const float scx = static_cast<float>(bound.center.x) - cameraPos.x;
		const float scy = static_cast<float>(bound.center.y) - cameraPos.y;
		const float scz = static_cast<float>(bound.center.z) - cameraPos.z;
		const float nearDist = std::max(0.0f, std::sqrt(scx * scx + scy * scy + scz * scz) - static_cast<float>(bound.radius));
		shapeCandidates.push_back({ shape, nearDist, static_cast<float>(bound.radius) });
	}

	// A dense scene can exceed the triangle budget. Keep the geometry nearest the camera first so a
	// high-poly foliage or rope shape farther away cannot evict the building around the camera.
	std::stable_sort(shapeCandidates.begin(), shapeCandidates.end(), [](const ShapeCandidate& a_lhs, const ShapeCandidate& a_rhs) {
		if (a_lhs.nearDist != a_rhs.nearDist)
			return a_lhs.nearDist < a_rhs.nearDist;
		return a_lhs.radius > a_rhs.radius;
	});

	std::vector<std::array<float, 3>> worldVerts;
	for (const auto& candidate : shapeCandidates) {
		if (triLimitHit)
			break;
		auto* shape = candidate.shape;
		auto* rd = shape->GetGeometryRuntimeData().rendererData;
		const auto& bound = shape->worldBound;
		const auto counts = shape->GetTrishapeRuntimeData();
		const uint32_t stride = rd->vertexDesc.GetSize();

		worldVerts.resize(counts.vertexCount);
		for (uint32_t i = 0; i < counts.vertexCount; ++i) {
			RE::NiPoint3 local{};
			std::memcpy(&local, rd->rawVertexData + static_cast<size_t>(i) * stride, sizeof(local));
			const auto w = shape->world * local;
			worldVerts[i] = { w.x, w.y, w.z };
		}

		// Positions outside the shape's own bound mean the vertex layout is not what we assumed: skip the shape.
		const float limit = static_cast<float>(bound.radius) * 1.05f + 64.0f;
		const float centerX = static_cast<float>(bound.center.x);
		const float centerY = static_cast<float>(bound.center.y);
		const float centerZ = static_cast<float>(bound.center.z);
		bool outlier = false;
		for (const auto& v : worldVerts) {
			const float ox = v[0] - centerX;
			const float oy = v[1] - centerY;
			const float oz = v[2] - centerZ;
			if (ox * ox + oy * oy + oz * oz > limit * limit) {
				outlier = true;
				break;
			}
		}
		if (outlier)
			continue;

		const auto* indices = rd->rawIndexData;
		for (uint32_t t = 0; t < counts.triangleCount; ++t) {
			if (tris.size() >= kBvhMaxTris) {
				triLimitHit = true;
				break;
			}
			const uint32_t i0 = indices[t * 3 + 0];
			const uint32_t i1 = indices[t * 3 + 1];
			const uint32_t i2 = indices[t * 3 + 2];
			if (i0 >= counts.vertexCount || i1 >= counts.vertexCount || i2 >= counts.vertexCount)
				continue;
			const auto& a = worldVerts[i0];
			const auto& b = worldVerts[i1];
			const auto& c = worldVerts[i2];

			const float cx = (a[0] + b[0] + c[0]) / 3.0f;
			const float cy = (a[1] + b[1] + c[1]) / 3.0f;
			const float cz = (a[2] + b[2] + c[2]) / 3.0f;
			auto edgeSq = [](const std::array<float, 3>& p, const std::array<float, 3>& q) {
				const float ex = p[0] - q[0], ey = p[1] - q[1], ez = p[2] - q[2];
				return ex * ex + ey * ey + ez * ez;
			};
			if (edgeSq(a, b) > kBvhMaxEdge * kBvhMaxEdge || edgeSq(b, c) > kBvhMaxEdge * kBvhMaxEdge || edgeSq(a, c) > kBvhMaxEdge * kBvhMaxEdge)
				continue;
			float maxRadiusSq = 0.0f;
			for (const auto* v : { &a, &b, &c }) {
				const float dx = (*v)[0] - cx;
				const float dy = (*v)[1] - cy;
				const float dz = (*v)[2] - cz;
				maxRadiusSq = std::max(maxRadiusSq, dx * dx + dy * dy + dz * dz);
			}
			const float triRadius = std::sqrt(maxRadiusSq);
			if (!nearAnyOccluderTarget(cx, cy, cz, triRadius))
				continue;

			BvhTriInput tri{};
			for (int k = 0; k < 3; ++k) {
				tri.a[k] = a[k];
				tri.b[k] = b[k];
				tri.c[k] = c[k];
			}
			tris.push_back(tri);
		}
	}

	if (tris.empty()) {
		bvhReady = false;
		bvhTriCount = 0;
		bvhNodeCount = 0;
		bvhOrigin[0] = bvhOrigin[1] = bvhOrigin[2] = 0.0f;
		bvhStep[0] = bvhStep[1] = bvhStep[2] = 1.0f;
		bvhLights = activePointLights;
		bvhLightCount = lightCount;
		bvhCameraPos[0] = cameraPos.x;
		bvhCameraPos[1] = cameraPos.y;
		bvhCameraPos[2] = cameraPos.z;
		bvhHasCameraCoverage = true;
		bvhBuiltFrame = frameCounter;
		return;
	}

	EnsureBvhWorker();
	bvhPendingLights = activePointLights;
	bvhPendingLightCount = lightCount;
	bvhPendingCameraPos[0] = cameraPos.x;
	bvhPendingCameraPos[1] = cameraPos.y;
	bvhPendingCameraPos[2] = cameraPos.z;
	{
		std::lock_guard<std::mutex> lock(bvhMutex);
		bvhJobTris = std::move(tris);
		bvhJobSceneStamp = bvhSceneStamp;
		bvhJobPending = true;
	}
	bvhJobInFlight = true;
	bvhCv.notify_one();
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
	activePointLightCount = 0;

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

	// Snapshot before selection: the reach test below needs the surface heights.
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

		// Keep only lights above a water surface footprint within their capped reach.
		auto reachesFootprint = [&](const WaterSurfaceSnapshot& surface) {
			const float dz = translate.z - surface.surfaceZ;
			if (!(dz > 0.0f) || dz > reach)
				return false;
			const float horizontalSq = reach * reach - dz * dz;
			for (const auto& rect : surface.rects) {
				const float dx = std::max(std::abs(translate.x - rect.centerX) - rect.WorldHalfX(), 0.0f);
				const float dy = std::max(std::abs(translate.y - rect.centerY) - rect.WorldHalfY(), 0.0f);
				if (dx * dx + dy * dy <= horizontalSq)
					return true;
			}
			if (surface.hasSphere) {
				const float dx = std::max(std::abs(translate.x - surface.sphereX) - surface.sphereRadius, 0.0f);
				const float dy = std::max(std::abs(translate.y - surface.sphereY) - surface.sphereRadius, 0.0f);
				if (dx * dx + dy * dy <= horizontalSq)
					return true;
			}
			return false;
		};
		bool reachesSurface = false;
		for (const auto& surface : waterSurfaceSnapshot) {
			if (reachesFootprint(surface)) {
				reachesSurface = true;
				break;
			}
		}
		if (!reachesSurface)
			continue;

		activePointLights[lightCount] = { light, translate.x, translate.y, translate.z, reach };
		data.Lights[lightCount][0] = translate.x;
		data.Lights[lightCount][1] = translate.y;
		data.Lights[lightCount][2] = translate.z;
		data.Lights[lightCount][3] = reach;
		data.LightColors[lightCount][0] = r;
		data.LightColors[lightCount][1] = g;
		data.LightColors[lightCount][2] = b;
		data.LightColors[lightCount][3] = r * 0.2126f + g * 0.7152f + b * 0.0722f;
		++lightCount;
	}

	struct RankedRect
	{
		float dist2;
		float surfaceZ;
		WaterSurfaceSnapshot::Rect rect;
		std::uint32_t lightMask = 0;
		float2 velocity{};
	};
	// Bit li is set when active light li can reach this surface rect (above it, inside capped reach).
	auto surfaceLightMask = [&](float a_x, float a_y, float a_halfX, float a_halfY, float a_surfaceZ) {
		std::uint32_t mask = 0;
		for (int li = 0; li < lightCount; ++li) {
			const auto& light = activePointLights[li];
			const float dz = light.z - a_surfaceZ;
			if (dz <= 0.0f || dz > light.reach)
				continue;
			const float dx = std::max(std::abs(light.x - a_x) - a_halfX, 0.0f);
			const float dy = std::max(std::abs(light.y - a_y) - a_halfY, 0.0f);
			const float remaining = light.reach * light.reach - dz * dz;
			if (dx * dx + dy * dy <= remaining)
				mask |= 1u << li;
		}
		return mask;
	};

	std::vector<RankedRect> ranked;
	ranked.reserve(waterSurfaceSnapshot.size());
	for (const auto& surface : waterSurfaceSnapshot) {
		auto pushEntry = [&](const WaterSurfaceSnapshot::Rect& a_rect, float a_surfaceZ) {
			const float worldHalfX = a_rect.WorldHalfX();
			const float worldHalfY = a_rect.WorldHalfY();
			const float dx = std::max(std::abs(a_rect.centerX - camPos.x) - worldHalfX, 0.0f);
			const float dy = std::max(std::abs(a_rect.centerY - camPos.y) - worldHalfY, 0.0f);
			RankedRect entry{ dx * dx + dy * dy, a_surfaceZ, a_rect };
			entry.lightMask = surfaceLightMask(a_rect.centerX, a_rect.centerY, worldHalfX, worldHalfY, a_surfaceZ);
			entry.velocity = surface.velocity;
			ranked.push_back(entry);
		};
		if (!surface.rects.empty()) {
			for (const auto& rect : surface.rects)
				pushEntry(rect, surface.surfaceZ);
		} else if (surface.hasSphere) {
			// The shader tests this entry as a disc, so use the full sphere radius.
			WaterSurfaceSnapshot::Rect disc{};
			disc.centerX = surface.sphereX;
			disc.centerY = surface.sphereY;
			disc.halfX = surface.sphereRadius;
			disc.halfY = surface.sphereRadius;
			disc.kind = 1.0f;
			pushEntry(disc, surface.surfaceZ);
		}
	}
	std::sort(ranked.begin(), ranked.end(), [](const RankedRect& a, const RankedRect& b) { return a.dist2 < b.dist2; });

	int surfaceCount = 0;
	for (size_t k = 0; k < ranked.size() && surfaceCount < PointLightSurfaceSlots; ++k) {
		const auto& entry = ranked[k];
		const auto& rect = entry.rect;
		data.Surfaces[surfaceCount][0] = rect.centerX;
		data.Surfaces[surfaceCount][1] = rect.centerY;
		data.Surfaces[surfaceCount][2] = rect.halfX;
		data.Surfaces[surfaceCount][3] = rect.halfY;
		data.SurfaceHeights[surfaceCount][0] = entry.surfaceZ;
		data.SurfaceKinds[surfaceCount][0] = rect.kind;
		for (int i = 0; i < 4; ++i)
			data.SurfaceRot[surfaceCount][i] = rect.rot[i];
		++surfaceCount;
	}

	std::array<int, PointLightSlots> pairCounts{};
	for (const auto& entry : ranked) {
		const auto& rect = entry.rect;
		for (int li = 0; li < lightCount; ++li) {
			if ((entry.lightMask & (1u << li)) == 0u)
				continue;
			const auto& light = activePointLights[li];
			const float lightAbove = light.z - entry.surfaceZ;
			int& pairCount = pairCounts[static_cast<size_t>(li)];
			if (lightAbove <= 0.0f || lightAbove > light.reach || pairCount >= PointLightSurfaceSlots)
				continue;
			auto& pair = data.Pairs[static_cast<size_t>(li * PointLightSurfaceSlots + pairCount)];
			pair.Surface[0] = rect.centerX;
			pair.Surface[1] = rect.centerY;
			pair.Surface[2] = rect.halfX;
			pair.Surface[3] = rect.halfY;
			for (int i = 0; i < 4; ++i)
				pair.Rotation[i] = rect.rot[i];
			pair.Params[0] = entry.surfaceZ;
			pair.Params[1] = lightAbove;
			pair.Params[2] = rect.kind;
			pair.Params[3] = 1.0f / lightAbove;
			pair.Velocity[0] = entry.velocity.x;
			pair.Velocity[1] = entry.velocity.y;
			pair.Velocity[2] = 0.0f;
			pair.Velocity[3] = 0.0f;
			++pairCount;
		}
	}
	int totalPairCount = 0;
	for (int li = 0; li < PointLightSlots; ++li) {
		data.PairCounts[li] = static_cast<float>(pairCounts[static_cast<size_t>(li)]);
		totalPairCount += pairCounts[static_cast<size_t>(li)];
	}

	activePointLightCount = lightCount;
	activePointSurfaceCount = surfaceCount;
	data.Counts[0] = static_cast<float>(lightCount);
	data.Counts[1] = static_cast<float>(surfaceCount);
	data.Counts[2] = static_cast<float>(totalPairCount);
	pointLightCB->Update(data);
}

void WaterEffects::ClearShaderCache()
{
	causticsPipelineResetPending.store(true, std::memory_order_release);
}

void WaterEffects::ReleaseCausticsPipeline()
{
	if (causticsClassifyCS) {
		causticsClassifyCS->Release();
		causticsClassifyCS = nullptr;
	}
	if (causticsTraceCS) {
		causticsTraceCS->Release();
		causticsTraceCS = nullptr;
	}
	causticsResultTex = nullptr;
	causticsResultSRV = nullptr;
	causticsResultUAV = nullptr;
	causticsQueueBuf = nullptr;
	causticsQueueSRV = nullptr;
	causticsQueueUAV = nullptr;
	causticsCountBuf = nullptr;
	causticsCountSRV = nullptr;
	causticsCountUAV = nullptr;
	causticsResultWidth = 0;
	causticsResultHeight = 0;
	causticsQueueCapacity = 0;
	causticsPipelineFailed = false;
}

void WaterEffects::ReleaseReflectedCausticsResources()
{
	ReleaseCausticsPipeline();
	causticsSampler = nullptr;
	delete frameCB;
	frameCB = nullptr;
	delete pointLightCB;
	pointLightCB = nullptr;
	waterMaskTex = nullptr;
	waterMaskView = nullptr;
	waterCellHeightTex = nullptr;
	waterCellHeightView = nullptr;
	waterVelocityTex = nullptr;
	waterVelocityView = nullptr;
	std::vector<std::uint32_t>().swap(waterVelocityData);
	waterMaskReady = false;
}

bool WaterEffects::EnsureCausticsPipeline(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_maxItems)
{
	auto* device = globals::d3d::device;
	if (!device || a_width == 0 || a_height == 0 || a_maxItems == 0)
		return false;
	if (causticsPipelineFailed)
		return false;

	if (!causticsClassifyCS || !causticsTraceCS) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "WATER_EFFECTS", nullptr });
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", nullptr });
		causticsClassifyCS = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\WaterEffects\\ReflectedCausticsClassifyCS.hlsl", defines, "cs_5_0", "ClassifyMain"));
		if (!causticsClassifyCS) {
			logger::error("[WaterEffects] Failed to compile caustics classifier shader");
			causticsPipelineFailed = true;
			return false;
		}
		causticsTraceCS = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\WaterEffects\\ReflectedCausticsTraceCS.hlsl", defines, "cs_5_0", "TraceMain"));
		if (!causticsTraceCS) {
			logger::error("[WaterEffects] Failed to compile caustics trace shader");
			causticsPipelineFailed = true;
			return false;
		}
	}

	if (!causticsResultTex || causticsResultWidth != a_width || causticsResultHeight != a_height) {
		causticsResultTex = nullptr;
		causticsResultSRV = nullptr;
		causticsResultUAV = nullptr;
		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = a_width;
		texDesc.Height = a_height;
		texDesc.MipLevels = 1;
		texDesc.ArraySize = 1;
		texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (FAILED(device->CreateTexture2D(&texDesc, nullptr, causticsResultTex.put()))) {
			logger::error("[WaterEffects] Failed to create caustics result texture");
			return false;
		}
		Util::SetResourceName(causticsResultTex.get(), "WaterEffects::CausticsResult");
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		if (FAILED(device->CreateShaderResourceView(causticsResultTex.get(), &srvDesc, causticsResultSRV.put()))) {
			logger::error("[WaterEffects] Failed to create caustics result SRV");
			return false;
		}
		Util::SetResourceName(causticsResultSRV.get(), "WaterEffects::CausticsResult SRV");
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		if (FAILED(device->CreateUnorderedAccessView(causticsResultTex.get(), &uavDesc, causticsResultUAV.put()))) {
			logger::error("[WaterEffects] Failed to create caustics result UAV");
			return false;
		}
		Util::SetResourceName(causticsResultUAV.get(), "WaterEffects::CausticsResult UAV");
		causticsResultWidth = a_width;
		causticsResultHeight = a_height;
	}

	auto makeStructured = [&](std::uint32_t a_elemSize, std::uint32_t a_elemCount,
							  winrt::com_ptr<ID3D11Buffer>& a_buf,
							  winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
							  winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_elemSize * a_elemCount;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = a_elemSize;
		if (FAILED(device->CreateBuffer(&desc, nullptr, a_buf.put())))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = a_elemCount;
		if (FAILED(device->CreateShaderResourceView(a_buf.get(), &srvDesc, a_srv.put())))
			return false;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.NumElements = a_elemCount;
		return SUCCEEDED(device->CreateUnorderedAccessView(a_buf.get(), &uavDesc, a_uav.put()));
	};

	if (!causticsQueueBuf || !causticsQueueSRV || !causticsQueueUAV || causticsQueueCapacity < a_maxItems) {
		causticsQueueBuf = nullptr;
		causticsQueueSRV = nullptr;
		causticsQueueUAV = nullptr;
		if (!makeStructured(sizeof(std::uint32_t), a_maxItems, causticsQueueBuf, causticsQueueSRV, causticsQueueUAV)) {
			logger::error("[WaterEffects] Failed to create caustics queue buffer");
			return false;
		}
		Util::SetResourceName(causticsQueueBuf.get(), "WaterEffects::CausticsQueue");
		Util::SetResourceName(causticsQueueSRV.get(), "WaterEffects::CausticsQueue SRV");
		Util::SetResourceName(causticsQueueUAV.get(), "WaterEffects::CausticsQueue UAV");
		causticsQueueCapacity = a_maxItems;
	}
	if (!causticsCountBuf || !causticsCountSRV || !causticsCountUAV) {
		causticsCountBuf = nullptr;
		causticsCountSRV = nullptr;
		causticsCountUAV = nullptr;
		if (!makeStructured(sizeof(std::uint32_t), 1, causticsCountBuf, causticsCountSRV, causticsCountUAV)) {
			logger::error("[WaterEffects] Failed to create caustics count buffer");
			return false;
		}
		Util::SetResourceName(causticsCountBuf.get(), "WaterEffects::CausticsCount");
		Util::SetResourceName(causticsCountSRV.get(), "WaterEffects::CausticsCount SRV");
		Util::SetResourceName(causticsCountUAV.get(), "WaterEffects::CausticsCount UAV");
	}
	return true;
}

void WaterEffects::RenderCaustics(std::uint32_t a_dispatchX, std::uint32_t a_dispatchY)
{
	if (causticsPipelineResetPending.exchange(false, std::memory_order_acq_rel))
		ReleaseCausticsPipeline();
	auto* context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSrv = nullptr;
	auto clearResult = [&]() {
		if (context)
			context->CSSetShaderResources(105, 1, &nullSrv);
	};
	if (!context || !loaded || bindFailed || causticsView == nullptr || causticsSampler == nullptr || a_dispatchX == 0 || a_dispatchY == 0) {
		clearResult();
		return;
	}
	auto* device = globals::d3d::device;
	if (!device) {
		clearResult();
		return;
	}

	const std::uint32_t width = a_dispatchX * 8u;
	const std::uint32_t height = a_dispatchY * 8u;
	bool pipelineReady = false;
	try {
		pipelineReady = EnsureCausticsPipeline(width, height, width * height);
	} catch (const std::exception& e) {
		logger::error("[WaterEffects] Failed to create caustics pipeline: {}", e.what());
		causticsPipelineFailed = true;
		clearResult();
		return;
	} catch (...) {
		logger::error("[WaterEffects] Failed to create caustics pipeline");
		causticsPipelineFailed = true;
		clearResult();
		return;
	}
	if (!pipelineReady) {
		clearResult();
		return;
	}

	for (UINT slot : { 105u, 106u, 109u })
		context->CSSetShaderResources(slot, 1, &nullSrv);

	std::uint32_t zero = 0;
	context->UpdateSubresource(causticsCountBuf.get(), 0, nullptr, &zero, 0, 0);

	ID3D11UnorderedAccessView* classifyUavs[3]{ causticsResultUAV.get(), causticsQueueUAV.get(), causticsCountUAV.get() };
	context->CSSetUnorderedAccessViews(4, 3, classifyUavs, nullptr);
	context->CSSetShader(causticsClassifyCS, nullptr, 0);
	context->Dispatch(a_dispatchX, a_dispatchY, 1);

	ID3D11UnorderedAccessView* traceUav = causticsResultUAV.get();
	context->CSSetUnorderedAccessViews(4, 1, &traceUav, nullptr);
	ID3D11UnorderedAccessView* nullUavs[2]{ nullptr, nullptr };
	context->CSSetUnorderedAccessViews(5, 2, nullUavs, nullptr);
	ID3D11ShaderResourceView* queueSrv = causticsQueueSRV.get();
	context->CSSetShaderResources(106, 1, &queueSrv);
	ID3D11ShaderResourceView* countSrv = causticsCountSRV.get();
	context->CSSetShaderResources(109, 1, &countSrv);
	context->CSSetShader(causticsTraceCS, nullptr, 0);
	context->Dispatch(kCausticsTraceGroups, 1, 1);

	ID3D11UnorderedAccessView* null3[3]{ nullptr, nullptr, nullptr };
	context->CSSetUnorderedAccessViews(4, 3, null3, nullptr);
	context->CSSetShaderResources(106, 1, &nullSrv);
	context->CSSetShaderResources(109, 1, &nullSrv);
	ID3D11ShaderResourceView* resultSrv = causticsResultSRV.get();
	context->CSSetShaderResources(105, 1, &resultSrv);
	context->CSSetShader(nullptr, nullptr, 0);
}

void WaterEffects::BindCompute()
{
	auto context = globals::d3d::context;
	bindFailed = false;
	if (!context)
		return;
	auto fail = [&](const char* a_reason) {
		logger::error("[WaterEffects] Compute binding failed: {}", a_reason);
		bindFailed = true;
		ID3D11ShaderResourceView* nullSrv = nullptr;
		for (UINT slot : { 65u, 66u, 75u, 76u, 104u, 105u, 106u, 107u, 108u, 109u })
			context->CSSetShaderResources(slot, 1, &nullSrv);
		ID3D11SamplerState* nullSampler = nullptr;
		for (UINT slot : { 2u, 4u })
			context->CSSetSamplers(slot, 1, &nullSampler);
		ID3D11Buffer* nullBuffer = nullptr;
		for (UINT slot : { 1u, 7u })
			context->CSSetConstantBuffers(slot, 1, &nullBuffer);
	};
	try {
		if (!loaded || causticsView == nullptr || causticsSampler == nullptr) {
			if (frameCB) {
				FrameCB data{};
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
			ID3D11ShaderResourceView* nullSrv = nullptr;
			for (UINT slot : { 65u, 66u, 75u, 76u, 104u, 105u, 106u, 107u, 108u, 109u })
				context->CSSetShaderResources(slot, 1, &nullSrv);
			return;
		}

		auto srv = causticsView.get();
		context->CSSetShaderResources(65, 1, &srv);

		++frameCounter;
		UpdateBvhSceneIdentity();
		UpdateWaterMask();
		// Light selection runs first: the occluder set is collected around the lights it is built for.
		if (pointLightCB)
			UpdatePointLightCB();
		RebuildBvhIfNeeded();

		ID3D11ShaderResourceView* maskSrv = (waterMaskReady && waterMaskView) ? waterMaskView.get() : nullptr;
		context->CSSetShaderResources(75, 1, &maskSrv);
		ID3D11ShaderResourceView* heightSrv = (waterMaskReady && waterCellHeightView) ? waterCellHeightView.get() : nullptr;
		context->CSSetShaderResources(76, 1, &heightSrv);
		ID3D11ShaderResourceView* velocitySrv = (waterMaskReady && waterVelocityView) ? waterVelocityView.get() : nullptr;
		context->CSSetShaderResources(104, 1, &velocitySrv);
		ID3D11ShaderResourceView* bvhTriSrv = (bvhReady && bvhTriBuffer) ? bvhTriBuffer->SRV() : nullptr;
		context->CSSetShaderResources(107, 1, &bvhTriSrv);
		ID3D11ShaderResourceView* bvhNodeSrv = (bvhReady && bvhNodeBuffer) ? bvhNodeBuffer->SRV() : nullptr;
		context->CSSetShaderResources(108, 1, &bvhNodeSrv);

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
		                          globals::deferred->directionalShadowLights != nullptr &&
		                          globals::deferred->shadowSampler != nullptr;
		data.Frame[0] = hasSunShadow ? 1.0f : 0.0f;
		data.Frame[1] = (waterMaskReady && waterMaskView && waterCellHeightView) ? 1.0f : 0.0f;
		data.Bvh[0] = (bvhReady && bvhTriBuffer && bvhNodeBuffer) ? 1.0f : 0.0f;
		data.Bvh[1] = static_cast<float>(bvhTriCount);
		data.Bvh[2] = static_cast<float>(bvhReady ? bvhNodeCount : 0);
		data.BvhOrigin[0] = bvhOrigin[0];
		data.BvhOrigin[1] = bvhOrigin[1];
		data.BvhOrigin[2] = bvhOrigin[2];
		data.BvhStep[0] = bvhStep[0];
		data.BvhStep[1] = bvhStep[1];
		data.BvhStep[2] = bvhStep[2];
		frameCB->Update(data);
		auto buffer = frameCB->CB();
		context->CSSetConstantBuffers(1, 1, &buffer);
		if (pointLightCB) {
			auto pointBuffer = pointLightCB->CB();
			context->CSSetConstantBuffers(7, 1, &pointBuffer);
		}
	} catch (const std::exception& e) {
		fail(e.what());
	} catch (...) {
		fail("unknown error");
	}
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}
