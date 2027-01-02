#pragma once

// Which objects the ray scene holds, and their distinct geometries. The snapshot builder makes it with every main payload, so the render
// thread adopts it together with the object slots it names.

#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/Feature.h"
#include "Snapshot/Holders.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace org
{
	class Range;
}

namespace DCLF::Features::RayScene
{
	/** @brief A held range keeps its bytes and its place. */
	struct GeometryInputs
	{
		std::shared_ptr<const org::Range> vertices, indices;
	};

	/** @brief Its vertices' positions follow those of the buffer before it. */
	struct SkinVertices
	{
		RenderGraph::BufferRef vertices;
		std::uint64_t vertexDesc = 0;
		std::uint32_t stride = 0, count = 0;
		std::uint32_t first = 0;  // its first vertex's place among the object's positions
		std::shared_ptr<const org::Range> range;
		bool operator==(const SkinVertices&) const = default;
	};
	/** @brief One geometry of a deformed object's structure. */
	struct SkinPart
	{
		std::uint32_t vertices = 0;  // in Skin::vertices
		std::uint32_t firstIndex = 0, indexCount = 0;
		RenderGraph::BufferRef indices;  // of the first index
		std::shared_ptr<const org::Range> range;
		bool operator==(const SkinPart&) const = default;
	};
	/** @brief What a deformed object's vertices are made from each frame. The scene's tables hold the ranges too, so the pool can still move them. */
	struct Skin
	{
		std::uint32_t slot = 0;
		std::uint32_t boneOffset = 0, boneRows = 0;     // the palette block (PaletteRowsOf). 0 rows: no bones move it.
		std::uint32_t streamFirst = 0;                  // its vertices in the second vertex stream
		std::uint32_t streamCount = 0;                  // 0: the positions are in the vertex buffers
		std::uint32_t vertexCount = 0, indexCount = 0;  // of all buffers, and of all parts
		bool sways = false;                             // the wind moves its vertices (RayDeformCS.hlsl)
		bool lowers = false;                            // LOD land: it is lowered around the loaded cells
		std::vector<SkinVertices> vertices;
		std::vector<SkinPart> parts;
		/** @brief Past the wind's reach the mesh it shares with others is exact, and it needs no structure. */
		bool OnlySways() const { return sways && !boneRows && !streamCount; }
		bool operator==(const Skin&) const = default;
	};

	struct Geometry : ::Snapshot::Holders::Live<Geometry>
	{
		GeometryKey key;
		std::vector<IndexRange> ranges;  // one geometry of the structure each, in draw order
		std::uint32_t rangeTable = 0;    // where RayScene::Ranges has their first indices, plus one. 0 for a single range.
		bool deformed = false;           // one object's own (Scene::skins), and rangeTable is a place in RayScene::Parts
		// Set by the render thread once a run builds the structure, or none ever will. Until then the registry keeps what the objects had before.
		mutable std::atomic<bool> available{ false };
		// The render thread lets go of them once the structure is built. Holding them would keep the pool from emptying their pages.
		mutable std::atomic<std::shared_ptr<const GeometryInputs>> inputs;
	};

	struct SlotRow
	{
		std::uint32_t geometry = 0;    // the geometry's index plus one, or 0 when the ray scene does not hold the object, and kRow* flags
		std::uint32_t material = 0;    // DCLF's material slot, kMaterial* flags, and the alpha threshold in the top byte
		std::uint32_t fadeRoot = ~0u;  // the object's root in the fade rows, ~0u for none
		float fadeDistance = 0.0f;     // where the object is gone (SceneTables::fadeDistance), 0 for nowhere
		std::uint32_t swaying = 0;     // the geometry's index plus one of a rigid tree's own structure, for while it has one. Or 0.
		bool operator==(const SlotRow&) const = default;
	};
	static_assert(sizeof(SlotRow) == 20);
	inline constexpr std::uint32_t kRowGeometryMask = 0x000FFFFFu;
	inline constexpr std::uint32_t kRowSurfaceShift = 20;      // Surface
	inline constexpr std::uint32_t kRowEffect = 1u << 23;      // its material row is laid out as an effect's
	inline constexpr std::uint32_t kRowSeeThrough = 1u << 24;  // blended
	inline constexpr std::uint32_t kRowAdds = 1u << 25;        // blended, and it only adds light
	inline constexpr std::uint32_t kRowLodLand = 1u << 26;
	inline constexpr std::uint32_t kRowSways = 1u << 27;
	inline constexpr std::uint32_t kRowObjectLod = 1u << 28;
	inline constexpr std::uint32_t kRowFading = 1u << 29;  // drawn blended while it fades
	inline constexpr std::uint32_t kRowCutout = 1u << 30;
	inline constexpr std::uint32_t kRowTwoSided = 1u << 31;
	inline constexpr std::uint32_t kMaterialSlotMask = 0x003FFFFFu;
	inline constexpr std::uint32_t kMaterialMapHidden = 1u << 22;  // out of the structure while the world map hides the world (kObjectMapHidden)
	inline constexpr std::uint32_t kMaterialThresholdShift = 24;
	inline constexpr std::uint32_t kMaterialVertexAlpha = 1u << 23;  // the surface's alpha is its texture's times the vertices'

	/** @brief Changes when the pool moves the ranges. */
	struct MeshRow
	{
		RenderGraph::BufferRef vertices, indices;  // of the first index, or of the whole index buffer when there are several ranges
		std::uint32_t layout = 0;                  // bytes: the vertex stride, the texture coordinates' offset, the colour's offset, or kNoAttribute. Then kLayoutNormalShift.
		std::uint32_t ranges = 0;                  // Geometry::rangeTable
		std::uint32_t pad[2] = {};
		bool operator==(const MeshRow&) const = default;
	};
	static_assert(sizeof(MeshRow) == 32);
	inline constexpr std::uint32_t kNoAttribute = 0xFF;
	inline constexpr std::uint32_t kMeshDeformed = 1u << 24;  // in layout: the buffers and the positions are in RayScene::Parts
	inline constexpr std::uint32_t kLayoutNormalShift = 25;   // in layout: the normal's offset in 32-bit words, or 0 for none
	inline constexpr std::uint32_t kLayoutNormalMask = 0x1Fu << kLayoutNormalShift;
	std::uint32_t VertexLayoutOf(std::uint64_t a_vertexDesc, std::uint32_t a_stride);

	/** @brief MeshRow for a deformed object's partition. */
	struct PartRow
	{
		RenderGraph::BufferRef vertices, indices;  // the source vertices, and the first index
		RenderGraph::BufferRef positions;          // float3 per vertex, as the deform pass last wrote them
		std::uint32_t layout = 0;                  // as MeshRow's
		std::uint32_t pad = 0;
		bool operator==(const PartRow&) const = default;
	};
	static_assert(sizeof(PartRow) == 32);
	inline constexpr std::uint32_t kMaxGeometries = 1u << 17;
	// Geometry indices of the meshes that no object slot has, by the mesh slots of the grass and of the tree LOD. The render thread gives them out.
	inline constexpr std::uint32_t kMaxGrassMeshes = 1024, kMaxTreeLodMeshes = 256;
	inline constexpr std::uint32_t kFirstTreeLodMesh = kMaxGrassMeshes;
	inline constexpr std::uint32_t kFirstGeometry = kFirstTreeLodMesh + kMaxTreeLodMeshes;  // of the scene's
	static_assert(kMaxGeometries <= kRowGeometryMask && static_cast<std::uint32_t>(Surface::Count) <= 8);
	/** @brief The most ranges of all geometries that have several, and of one. */
	inline constexpr std::uint32_t kMaxRanges = 1u << 16, kMaxGeometryRanges = 1u << 14;
	inline constexpr std::uint32_t kMaxParts = 1u << 16;

	/** @brief What an object draws with until its new geometry has a structure. */
	struct StandIn
	{
		std::uint32_t slot = 0, geometry = 0;  // the geometry's index
	};

	/** @brief A mesh that no object slot has: the mirror's leases, or null for a free mesh slot. */
	struct MeshSource
	{
		const std::shared_ptr<const void>*vertices = nullptr, *indices = nullptr;
		std::uint64_t vertexDesc = 0;
		GeometryKey key;  // without the vertex count, which the leased range says
	};
	/** @brief a_mesh: a mirror's (LeasedMeshes), or null. */
	template <class Mesh>
	MeshSource MeshSourceOf(const Mesh* a_mesh)
	{
		if (!a_mesh || !a_mesh->resolved || a_mesh->failed || !a_mesh->vertexOwner || !a_mesh->indexOwner)
			return {};
		return { &a_mesh->vertexOwner, &a_mesh->indexOwner, a_mesh->source.vertexDesc, { .vertexContents = a_mesh->vertexContents, .indexContents = a_mesh->indexContents, .indexCount = a_mesh->row.indexCount, .vertexStride = a_mesh->row.vertexStride } };
	}

	/** @brief Immutable. By geometry index, there is nothing below kFirstGeometry. */
	struct Scene
	{
		std::vector<SlotRow> rows;                                // by object slot
		std::vector<MeshRow> meshes;                              // by geometry index
		std::vector<std::shared_ptr<const Geometry>> geometries;  // by geometry index. Null for a free index.
		std::vector<std::shared_ptr<const Skin>> skins;           // by geometry index. Null for a rigid one.
		std::uint32_t geometryCount = 0;                          // those that are not null
		std::vector<StandIn> standIns;                            // of objects that draw another part of their mesh now
		std::shared_ptr<void> registry;                           // the builder's own state, which the next build goes on from
	};

	/** @brief Install. a_install runs on the render thread with the adopted scene, or null when the payload goes. */
	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene));
}
