#pragma once

#include <d3d11.h>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "RenderGraph/Async/Lanes.h"

/** @brief The grass meshes by source .nif stem, with their LOD meshes. The LOD state is the render thread's. */
class GrassMeshLibrary
{
public:
	static GrassMeshLibrary& Get();
	/** @brief Leaves the loader's lane, which lives for the process. */
	~GrassMeshLibrary();

	/** @brief Identifies the distance band served by an LOD mesh. */
	enum class LODTier : uint32_t
	{
		kMiddle = 0,
		kFar = 1,
		kCount = 2
	};

	/** @brief The maps are a True PBR material's. Null for a missing or placeholder one. */
	struct LODMaterial
	{
		RE::NiPointer<RE::NiSourceTexture> diffuse, normal, rmaos, features0, features1, emissive, displacement;  // holder: Grass.LodMeshes

		bool HasMaps(uint32_t pbrFlags) const;
	};

	/** @brief Retains a mesh loaded from meshes\LOD\Grass\<stem>_LOD0.nif or <stem>_LOD1.nif. */
	struct LODMesh
	{
		// Null unless usable.
		RE::NiPointer<RE::NiAVObject> modelRoot;  // holder: Grass.LodMeshes
		LODMaterial material;
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		uint32_t indexCount = 0;
		uint32_t vertexCount = 0;
		float canopyHeight = 1.0f;
		float occlusionRadius = 0.0f;
		bool pinBase = true;
		// The LOD .nif is authored separately, so its vertex format need not match the source mesh's.
		uint64_t vertexDesc = 0;
		bool usable = false;
	};

	/** @brief One load of a stem's LOD meshes. Buckets hold it, and the last reference hands the models to the main thread. */
	struct Lods
	{
		std::array<LODMesh, (size_t)LODTier::kCount> tiers;  // the loader's until ready
		std::atomic<bool> ready = false;

		/** @brief Once ready. The middle mesh serves a far tier without one. Null when the tier has no mesh. */
		const LODMesh* Of(LODTier a_tier) const;
	};

	/** @brief Stable identity of a mesh stem. */
	struct RegisteredMesh
	{
		std::string stem;
		std::weak_ptr<Lods> lods;          // render thread
		std::atomic<bool> noLods = false;  // a load found no usable LOD mesh, so none is tried again
	};

	/** @brief Returns a stable mesh registration for a model path. */
	RegisteredMesh& RegisterMesh(const char* modelPath);
	/** @brief True when vertices near the ground have alpha, so wind would slide the base unless sway is capped by height. */
	static bool NeedsBasePin(RE::BSTriShape* shape);
	/** @brief The LOD meshes in use, or a load begun now. Null when the grass has none. Render thread. */
	std::shared_ptr<const Lods> Load(RegisteredMesh& mesh);
	/** @brief The models of the loads that are ready. Render thread. */
	size_t LoadedLODMeshes();

private:
	static bool FindLODShape(RE::NiAVObject* object, RE::BSTriShape*& shape);
	static std::string StemOf(const char* path);
	/** @brief Runs on the loader lane, which owns the model until its Lods are ready. */
	static LODMaterial ReadMaterial(RE::BSTriShape* shape);

	/** @brief Runs on the loader lane. */
	static void LoadLODMesh(LODMesh& entry, const std::string& stem, LODTier tier);

	std::unordered_map<std::string, RegisteredMesh> meshes;
	std::mutex meshMutex;
	// A blocking lane, because the loads read files. Never destroyed.
	RenderGraph::Frame::JobLane<std::function<void()>>* loader = nullptr;
};
