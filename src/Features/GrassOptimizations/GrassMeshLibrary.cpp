#include "GrassMeshLibrary.h"
#include "Features/GrassLighting.h"
#include "RenderGraph/Async/Lanes.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/VertexView.h"

namespace
{
	[[maybe_unused]] const bool g_grassLodHolders = Snapshot::Holders::Register({ .name = "Grass.LodMeshes", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = GrassMeshLibrary::Get().LoadedLODMeshes() }; }, .holds = "a grass LOD mesh's model and textures, while a bucket of that grass lives" });
}

GrassMeshLibrary& GrassMeshLibrary::Get()
{
	static GrassMeshLibrary library;
	return library;
}

GrassMeshLibrary::~GrassMeshLibrary() = default;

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
	const auto stem = StemOf(modelPath);
	std::scoped_lock lock(meshMutex);
	auto [entry, inserted] = meshes.try_emplace(stem);
	if (inserted)
		entry->second.stem = stem;

	return entry->second;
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

std::shared_ptr<const GrassMeshLibrary::Lods> GrassMeshLibrary::Load(RegisteredMesh& mesh)
{
	if (auto inUse = mesh.lods.lock())
		return inUse;
	if (mesh.noLods.load(std::memory_order_acquire))
		return nullptr;

	// On the main thread, since the last reference to a model runs the engine's destructors.
	std::shared_ptr<Lods> lods(new Lods, [](Lods* a_lods) {
		Snapshot::Retire::PushOwner(std::shared_ptr<Lods>(a_lods));
	});
	mesh.lods = lods;
	if (!loader)
		loader = new RenderGraph::Frame::JobLane<std::function<void()>>({ "grass loader", RenderGraph::Frame::Executor::Streaming },
			[](std::function<void()>& a_job) { a_job(); });
	loader->Post([target = &mesh, wanted = std::weak_ptr(lods)] {
		const auto loading = wanted.lock();
		if (!loading)
			return;
		for (uint32_t tier = 0; tier < (uint32_t)LODTier::kCount; ++tier)
			LoadLODMesh(loading->tiers[tier], target->stem, (LODTier)tier);
		if (std::ranges::none_of(loading->tiers, &LODMesh::usable))
			target->noLods.store(true, std::memory_order_release);
		loading->ready.store(true, std::memory_order_release);
	});
	return lods;
}

const GrassMeshLibrary::LODMesh* GrassMeshLibrary::Lods::Of(LODTier a_tier) const
{
	if (tiers[(size_t)a_tier].usable)
		return &tiers[(size_t)a_tier];

	const auto& middle = tiers[(size_t)LODTier::kMiddle];
	return a_tier == LODTier::kFar && middle.usable ? &middle : nullptr;
}

size_t GrassMeshLibrary::LoadedLODMeshes()
{
	size_t count = 0;
	std::scoped_lock lock(meshMutex);
	for (const auto& [stem, mesh] : meshes)
		if (const auto lods = mesh.lods.lock(); lods && lods->ready.load(std::memory_order_acquire))
			count += std::ranges::count_if(lods->tiers, [](const LODMesh& a_mesh) { return a_mesh.modelRoot != nullptr; });
	return count;
}

bool GrassMeshLibrary::LODMaterial::HasMaps(uint32_t pbrFlags) const
{
	const auto reads = [pbrFlags](PBRShaderFlags flag) { return (pbrFlags & static_cast<uint32_t>(flag)) != 0; };
	return normal && rmaos &&
	       (features0 || !reads(PBRShaderFlags::HasFeaturesTexture0)) &&
	       (features1 || !reads(PBRShaderFlags::HasFeaturesTexture1)) &&
	       (emissive || !reads(PBRShaderFlags::HasEmissive)) &&
	       (displacement || !reads(PBRShaderFlags::HasDisplacement));
}

GrassMeshLibrary::LODMaterial GrassMeshLibrary::ReadMaterial(RE::BSTriShape* shape)
{
	const auto* property = shape->GetGeometryRuntimeData().shaderProperty.get();
	if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() || !property->material)
		return {};

	// The engine gives a material without a diffuse the flat normal map.
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
	const auto& defaults = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData();
	const auto unless = [](const RE::NiPointer<RE::NiSourceTexture>& texture, const RE::NiPointer<RE::NiSourceTexture>& placeholder) {
		return texture == placeholder ? RE::NiPointer<RE::NiSourceTexture>{} : texture;
	};

	LODMaterial result;
	result.diffuse = unless(material->diffuseTexture, defaults.defaultTextureNormalMap);
	if (result.diffuse && IsMaterialOfType<BSLightingShaderMaterialPBR>(material)) {
		const auto* pbr = static_cast<const BSLightingShaderMaterialPBR*>(material);
		result.normal = pbr->normalTexture;
		// The white placeholder would read as metal.
		result.rmaos = unless(pbr->rmaosTexture, defaults.defaultTextureWhite);
		result.features0 = unless(pbr->featuresTexture0, defaults.defaultTextureWhite);
		result.features1 = unless(pbr->featuresTexture1, defaults.defaultTextureWhite);
		result.emissive = unless(pbr->emissiveTexture, defaults.defaultTextureBlack);
		result.displacement = unless(pbr->displacementTexture, defaults.defaultTextureBlack);
	}
	return result;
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

void GrassMeshLibrary::LoadLODMesh(LODMesh& entry, const std::string& stem, LODTier tier)
{
	const std::string modelPath = "LOD\\Grass\\" + stem + (tier == LODTier::kFar ? "_LOD1.nif" : "_LOD0.nif");

	RE::BSModelDB::DBTraits::ArgsType args{};
	args.unk8 = false;
	args.unkA = false;
	args.postProcess = false;
	RE::NiPointer<RE::NiNode> root;

	if (RE::BSModelDB::Demand(modelPath.c_str(), root, args) == RE::BSResource::ErrorCode::kNone && root) {
		RE::BSTriShape* ts = nullptr;

		if (FindLODShape(root.get(), ts) && ts) {
			auto& grd = ts->GetGeometryRuntimeData();
			auto* rd = grd.rendererData;

			if (rd && rd->vertexBuffer && rd->indexBuffer) {
				entry.vertexBuffer = reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer);
				entry.indexBuffer = reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer);
				// Match the source grass instancing flags while retaining the LOD vertex format.
				entry.vertexDesc = *reinterpret_cast<const uint64_t*>(&grd.vertexDesc) | 0x8000000000000080ull;
				const auto vertexStride = static_cast<uint32_t>((4 * entry.vertexDesc) & 0x3C);
				entry.indexCount = 3u * ts->GetTrishapeRuntimeData().triangleCount;
				entry.vertexCount = ts->GetTrishapeRuntimeData().vertexCount;
				const auto& bound = ts->GetModelData().modelBound;
				entry.canopyHeight = GrassLighting::GetCanopyHeight(ts);
				entry.occlusionRadius = bound.radius + std::hypot(bound.center.x, bound.center.y, bound.center.z - 0.5f * std::abs(entry.canopyHeight));
				entry.pinBase = NeedsBasePin(ts);

				if (vertexStride != 0 && entry.indexCount != 0) {
					entry.material = ReadMaterial(ts);
					entry.modelRoot = RE::NiPointer<RE::NiAVObject>(root.get());
					entry.usable = true;
				} else {
					logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} rejected: indices={} stride={} descVal={:016X}", modelPath, entry.indexCount, vertexStride, entry.vertexDesc);
				}
			} else {
				logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} has no GPU buffers", modelPath);
			}
		} else {
			logger::warn("[GRASS OPTIMIZATIONS] LOD mesh {} requires one TriShape with baked node and geometry transforms", modelPath);
		}
		// The last reference to a rejected model must go on the main thread.
		Snapshot::Retire::Release(std::move(root));
	}
}
