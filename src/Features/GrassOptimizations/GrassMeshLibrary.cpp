#include "GrassMeshLibrary.h"
#include "Features/GrassLighting.h"
#include "GrassLODGenerator.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/VertexView.h"

GrassMeshLibrary::~GrassMeshLibrary()
{
	loader.reset();
}

std::string GrassMeshLibrary::StemOf(const char* path)
{
	const std::string_view p = path;
	const size_t slash = p.find_last_of("\\/");
	const size_t start = slash == std::string::npos ? 0 : slash + 1;
	const size_t dot = p.find_last_of('.');
	const size_t len = (dot == std::string::npos || dot < start) ? std::string::npos : dot - start;
	return std::string(p.substr(start, len));
}

GrassMeshLibrary::RegisteredMesh& GrassMeshLibrary::RegisterMesh(const char* modelPath)
{
	// Meshes in different folders can share a file name.
	std::scoped_lock lock(meshMutex);
	auto [entry, inserted] = meshes.try_emplace(modelPath);
	if (inserted)
		entry->second.stem = StemOf(modelPath);

	return entry->second;
}

bool GrassMeshLibrary::CreateDrawResources(GrassDrawResources& asset, RE::BSMultiStreamInstanceTriShape* geometryTemplate)
{
	asset.proxy.reset(static_cast<RE::BSMultiStreamInstanceTriShape*>(geometryTemplate->Clone()));
	if (!asset.proxy)
		return false;

	auto& geometry = asset.proxy->GetGeometryRuntimeData();
	geometry.vertexDesc = std::bit_cast<RE::BSGraphics::VertexDesc>(asset.key.vertexDesc);
	geometry.shaderProperty.reset(static_cast<RE::BSShaderProperty*>(geometry.shaderProperty->Clone()));

	auto* property = static_cast<RE::BSGrassShaderProperty*>(geometry.shaderProperty.get());
	property->SetMaterial(asset.material.get(), false);
	property->GetGrassRuntimeData().wavePeriod = asset.key.draw.wavePeriod;

	if (asset.key.draw.uniformScale)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);

	if (asset.key.draw.pbrMaterial)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen);

	if (asset.key.draw.sphereNormal)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);

	++asset.key.mesh->activeBuckets;
	++complexCache[asset.diffuseTexture.get()].activeUsers;

	return true;
}

void GrassMeshLibrary::ReleaseDrawResources(const GrassDrawResources& asset)
{
	ReleaseTextureUser(asset.diffuseTexture.get());
	ReleaseMesh(*asset.key.mesh);
}

void GrassMeshLibrary::ReleaseTextureUser(RE::NiSourceTexture* texture)
{
	if (auto it = complexCache.find(texture); it != complexCache.end()) {
		if (--it->second.activeUsers == 0)
			complexCache.erase(it);
	}
}

GrassMaterialKey GrassMeshLibrary::CaptureMaterial(RE::BSShaderMaterial* material, bool pbr)
{
	auto* m = static_cast<RE::BSLightingShaderMaterialBase*>(material);
	GrassMaterialKey key;
	if (pbr) {
		auto* pm = static_cast<BSLightingShaderMaterialPBR*>(material);
		key.textures = { m->diffuseTexture.get(), m->normalTexture.get(), pm->rmaosTexture.get(), pm->featuresTexture0.get(), pm->featuresTexture1.get(), pm->emissiveTexture.get(), pm->displacementTexture.get() };
		key.clampMode = (uint32_t)m->textureClampMode;
		key.constants = TruePBR::GetGrassPBRConstants(pm);
	} else {
		key.textures[0] = m->diffuseTexture.get();
	}

	return key;
}

bool GrassMeshLibrary::NeedsBasePin(RE::BSTriShape* shape)
{
	// Unreadable meshes keep the pin, which only ever holds a base down.
	const auto* data = shape->GetGeometryRuntimeData().rendererData;
	if (!data)
		return true;

	using Vertex = RE::BSGraphics::Vertex;
	auto desc = data->vertexDesc;  // GetSize is not const.
	if (!desc.HasFlag(Vertex::VF_COLORS))
		return false;  // No vertex alpha: vanilla wind does not move the mesh, and the cap would change nothing.

	Util::VertexView vertices;
	const uint32_t colorOffset = desc.GetAttributeOffset(Vertex::VA_COLOR);
	if (!Util::GetVertices(shape, vertices) || colorOffset + sizeof(uint32_t) > vertices.stride)
		return true;

	float lowest = FLT_MAX, highest = -FLT_MAX;
	for (uint32_t vertexIndex = 0; vertexIndex < vertices.count; ++vertexIndex) {
		const float height = vertices(vertexIndex).z;
		lowest = std::min(lowest, height);
		highest = std::max(highest, height);
	}

	// Vanilla grass paints alpha 0 at the ground. A mesh needs the pin only if a vertex near its base has alpha.
	// RunGrass caps sway from z = 0, so roots below the ground do not lower the base.
	constexpr float kBaseBand = 0.1f;
	constexpr uint8_t kBaseAlpha = 26;  // About 0.1.
	const float base = std::max(lowest, 0.0f);
	const float baseTop = base + std::max(highest - base, 0.0f) * kBaseBand;
	for (uint32_t vertexIndex = 0; vertexIndex < vertices.count; ++vertexIndex) {
		const uint8_t alpha = vertices.raw[static_cast<size_t>(vertices.stride) * vertexIndex + colorOffset + 3];
		if (alpha > kBaseAlpha && vertices(vertexIndex).z <= baseTop)
			return true;
	}
	return false;
}

void GrassMeshLibrary::ClearShaderCache()
{
	detectCS = nullptr;
	detectCSFailed = false;
}

ID3D11ShaderResourceView* GrassMeshLibrary::GetTextureClassification(RE::NiSourceTexture* tex, ID3D11DeviceContext* ctx)
{
	// Without a classification the pixel shader tests the texture itself.
	const auto found = complexCache.find(tex);
	if (found == complexCache.end())
		return nullptr;

	auto& entry = found->second;
	auto* rt = tex ? tex->rendererTexture : nullptr;
	auto* resourceView = rt ? REX::W32::AsReal(rt->resourceView) : nullptr;
	if (entry.normalLength && entry.resourceView == resourceView) {
		return entry.normalLength->srv.get();
	}

	if (!resourceView || !GetDetectCS())
		return nullptr;  // Retry textures whose renderer resource is not ready yet.

	if (!entry.normalLength) {
		try {
			const float unknown = 0.0f;
			D3D11_SUBRESOURCE_DATA init{ &unknown, 0, 0 };
			entry.normalLength = std::make_unique<Buffer>(StructuredBufferDesc<float>(uint64_t{ 1 }), &init, "GrassOptimizations::NormalLength");

			D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
			sv.Format = DXGI_FORMAT_UNKNOWN;
			sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sv.Buffer.NumElements = 1;
			entry.normalLength->CreateSRV(sv);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
			uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uv.Buffer.NumElements = 1;
			entry.normalLength->CreateUAV(uv);

		} catch (...) {
			entry.normalLength.reset();
			return nullptr;
		}
	}
	// The previous grass draw may still have this result bound for reading.
	ID3D11ShaderResourceView* nullSRV = nullptr;
	ctx->VSSetShaderResources(5, 1, &nullSRV);

	ID3D11UnorderedAccessView* resultUAV = entry.normalLength->uav.get();
	ctx->CSSetUnorderedAccessViews(0, 1, &resultUAV, nullptr);

	ctx->CSSetShader(detectCS.get(), nullptr, 0);
	ctx->CSSetShaderResources(0, 1, &resourceView);
	ctx->Dispatch(1, 1, 1);

	ID3D11UnorderedAccessView* nullUAV = nullptr;
	ctx->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	ctx->CSSetShaderResources(0, 1, &nullSRV);

	entry.resourceView = resourceView;
	return entry.normalLength->srv.get();
}

ID3D11ComputeShader* GrassMeshLibrary::GetDetectCS()
{
	if (!detectCS && !detectCSFailed) {
		detectCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GrassOptimizations\\DetectComplexCS.hlsl", {}, "cs_5_0")));

		if (!detectCS) {
			detectCSFailed = true;
			logger::error("[GRASS OPTIMIZATIONS] detect CS load failed — complex detection disabled");
		}
	}

	return detectCS.get();
}

void GrassMeshLibrary::EnsureLODMeshes(const GrassDrawResources& source, bool generateMissing)
{
	auto& mesh = *source.key.mesh;
	for (uint32_t tier = 0; tier < (uint32_t)LODTier::kCount; ++tier) {
		auto& entry = mesh.lodMeshes[tier];
		if (entry.state != LoadState::kUnrequested)
			continue;

		entry.state = LoadState::kQueued;
		if (!loader)
			loader = std::make_unique<BS::thread_pool<>>(1);

		loader->detach_task([this, target = &mesh, tier = (LODTier)tier] {
			LODLoadResult result{ target, &target->lodMeshes[(size_t)tier], {} };
			LoadLODMesh(result.mesh, target->stem, tier);
			std::scoped_lock lock(resultMutex);
			results.push_back(std::move(result));
		});
	}

	if (generateMissing && mesh.generated.state == LoadState::kUnrequested &&
		std::ranges::all_of(mesh.lodMeshes, [](const LODMesh& entry) { return entry.state == LoadState::kUnavailable; })) {
		auto capture = GrassLODGenerator::Capture(source);
		mesh.generated.state = capture ? LoadState::kQueued : LoadState::kUnavailable;
		if (capture) {
			loader->detach_task([this, target = &mesh, capture = std::move(*capture)]() mutable {
				GrassLODGenerator::Build(capture, target->stem);
				std::scoped_lock lock(resultMutex);
				results.push_back({ target, &target->generated, std::move(capture.lod) });
			});
		}
	}
}

void GrassMeshLibrary::CommitLoadedLODMeshes()
{
	if (!loader)
		return;

	static thread_local std::vector<LODLoadResult> done;
	done.clear();
	{
		std::scoped_lock lk(resultMutex);
		done.swap(results);
	}

	if (!done.empty())
		++lodGeneration;

	for (auto& result : done) {
		auto& entry = *result.entry;
		if (!result.target->activeBuckets || result.mesh.state != LoadState::kReady) {
			// Release unused model trees and keep failed loads cached.
			entry = {};
			if (result.mesh.state != LoadState::kReady)
				entry.state = LoadState::kUnavailable;
			continue;
		}
		entry = std::move(result.mesh);
		if (entry.material)
			++complexCache[entry.material->diffuseTexture.get()].activeUsers;
	}

	done.clear();
}

const GrassMeshLibrary::LODMesh* GrassMeshLibrary::GetLODMesh(const RegisteredMesh& mesh, LODTier tier, bool allowGenerated)
{
	const auto& entries = mesh.lodMeshes;
	if (entries[(size_t)tier].state == LoadState::kReady)
		return &entries[(size_t)tier];

	const auto& middle = entries[(size_t)LODTier::kMiddle];
	if (tier == LODTier::kFar && middle.state == LoadState::kReady)
		return &middle;

	return allowGenerated && mesh.generated.state == LoadState::kReady ? &mesh.generated : nullptr;
}

void GrassMeshLibrary::ReleaseMesh(RegisteredMesh& mesh)
{
	if (--mesh.activeBuckets)
		return;

	for (auto& entry : mesh.lodMeshes) {
		if (entry.state != LoadState::kReady)
			continue;

		if (entry.material)
			ReleaseTextureUser(entry.material->diffuseTexture.get());
		entry = {};
	}
}

bool GrassMeshLibrary::FindLODShape(RE::NiAVObject* object, RE::BSTriShape*& shape)
{
	if (!object)
		return true;

	if (object->local != RE::NiTransform{})
		return false;

	if (auto* geometry = object->AsTriShape()) {
		if (shape)
			return false;

		shape = geometry;
	} else if (auto* node = object->AsNode()) {
		for (const auto& child : node->GetChildren()) {
			if (!FindLODShape(child.get(), shape))
				return false;
		}
	}

	return true;
}

const RE::BSLightingShaderMaterialBase* GrassMeshLibrary::FindLODMaterial(RE::BSTriShape* shape)
{
	const auto* property = shape->GetGeometryRuntimeData().shaderProperty.get();
	if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() || !property->material)
		return nullptr;

	// The engine loads a model's textures while linking it.
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
	const auto& diffuse = material->diffuseTexture;
	return diffuse && diffuse != globals::game::graphicsState->GetRuntimeData().defaultTextureNormalMap ? material : nullptr;
}

void GrassMeshLibrary::LoadLODMesh(LODMesh& entry, const std::string& stem, LODTier tier)
{
	entry.state = LoadState::kUnavailable;

	const std::string modelPath = "LOD\\Grass\\" + stem + (tier == LODTier::kFar ? "_LOD1.nif" : "_LOD0.nif");

	RE::BSModelDB::DBTraits::ArgsType args{};
	args.unk8 = false;
	args.unkA = false;
	args.postProcess = false;
	RE::NiPointer<RE::NiNode> root;

	if (RE::BSModelDB::Demand(modelPath.c_str(), root, args) == RE::BSResource::ErrorCode::kNone && root) {
		entry.modelRoot = RE::NiPointer<RE::NiAVObject>(root.get());
		RE::BSTriShape* ts = nullptr;

		if (FindLODShape(root.get(), ts) && ts) {
			auto& grd = ts->GetGeometryRuntimeData();
			auto* rd = grd.rendererData;

			if (rd && rd->vertexBuffer && rd->indexBuffer) {
				entry.vertexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer));
				entry.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer));
				// Match the source grass instancing flags while retaining the LOD vertex format.
				entry.vertexDesc = *reinterpret_cast<const uint64_t*>(&grd.vertexDesc) | 0x8000000000000080ull;
				entry.vertexStride = VertexStrideFromDesc(entry.vertexDesc);
				entry.indexCount = 3u * ts->GetTrishapeRuntimeData().triangleCount;
				const auto& bound = ts->GetModelData().modelBound;
				entry.boundExtent = bound.center.Length() + bound.radius;
				entry.canopyHeight = GrassLighting::GetCanopyHeight(ts);
				entry.occlusionRadius = bound.radius + std::hypot(bound.center.x, bound.center.y, bound.center.z - 0.5f * std::abs(entry.canopyHeight));
				entry.pinBase = NeedsBasePin(ts);
				entry.material = FindLODMaterial(ts);

				if (entry.vertexStride != 0 && entry.indexCount != 0)
					entry.state = LoadState::kReady;
				else
					logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} rejected: indices={} stride={} descVal={:016X}", modelPath, entry.indexCount, entry.vertexStride, entry.vertexDesc);

			} else {
				logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} has no GPU buffers", modelPath);
			}
		} else {
			logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} requires one TriShape with baked node and geometry transforms", modelPath);
		}
	}
}
