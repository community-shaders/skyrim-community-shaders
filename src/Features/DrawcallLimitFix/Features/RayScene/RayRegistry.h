#pragma once

// The ray scene's registry: which objects it holds, and the distinct geometries they are made of. The snapshot builder keeps it with
// every main payload (a payload product), so the render thread adopts it together with the object slots it names.

#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/Feature.h"
#include "Snapshot/Holders.h"

#include <array>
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
	/** @brief The pool ranges a structure is built from. A held range keeps its bytes and its place. */
	struct GeometryInputs
	{
		std::shared_ptr<const org::Range> vertices, indices;
	};

	/** @brief A vertex buffer of a deformed object. Its vertices' positions follow those of the buffer before it. */
	struct SkinVertices
	{
		RenderGraph::BufferRef vertices;
		std::uint64_t vertexDesc = 0;
		std::uint32_t stride = 0, count = 0;
		std::uint32_t first = 0;  // its first vertex's place among the object's positions
		std::shared_ptr<const org::Range> range;
		bool operator==(const SkinVertices&) const = default;
	};
	/** @brief A partition of a deformed object: one geometry of its structure. */
	struct SkinPart
	{
		std::uint32_t vertices = 0;  // in Skin::vertices
		std::uint32_t firstIndex = 0, indexCount = 0;
		RenderGraph::BufferRef indices;  // of the first index
		std::shared_ptr<const org::Range> range;
		bool operator==(const SkinPart&) const = default;
	};
	/**
	 * @brief What the vertices of a deformed object are made from each frame. The ranges are held as long as the scene names them, because
	 * every frame reads them. The scene's tables hold them as long, so the pool can still move them.
	 */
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
		/** @brief Whether only the wind moves it. Past the wind's reach the mesh it shares with others is exact, and it needs no structure. */
		bool OnlySways() const { return sways && !boneRows && !streamCount; }
		bool operator==(const Skin&) const = default;
	};

	/** @brief One distinct geometry. Its bottom level structure is made on the render thread. */
	struct Geometry : ::Snapshot::Holders::Live<Geometry>
	{
		GeometryKey key;
		std::vector<IndexRange> ranges;  // one geometry of the structure each, in draw order
		std::uint32_t rangeTable = 0;    // where RayScene::Ranges has their first indices, plus one. 0 for a single range.
		bool objectLod = false;          // for the census
		bool deformed = false;           // one object's own (Scene::skins), and rangeTable is a place in RayScene::Parts
		// Whether a run builds or built its structure, or none ever will. Until then the registry keeps what its objects had before.
		// The render thread sets it.
		mutable std::atomic<bool> available{ false };
		// The render thread takes them when it first sees the geometry, and lets go once the structure is built. Holding them
		// longer would keep the pool from emptying their pages.
		mutable std::atomic<std::shared_ptr<const GeometryInputs>> inputs;
	};

	/** @brief An object slot's row, as RayInstancesCS.hlsl reads it. */
	struct SlotRow
	{
		std::uint32_t geometry = 0;    // the geometry's index plus one, or 0 when the ray scene does not hold the object, and kRow* flags
		std::uint32_t material = 0;    // DCLF's material slot, kMaterial* flags, and the alpha threshold in the top byte
		std::uint32_t fadeRoot = ~0u;  // the object's root in the fade rows, ~0u for none
		float fadeDistance = 0.0f;     // where the object is gone (SceneTables::fadeDistance), 0 for nowhere
		std::uint32_t swaying = 0;     // the geometry's index plus one of a rigid tree's own structure, for while it has one. Or 0.
		std::uint32_t shading = 0;     // kShading*: how the surface's colour comes about
		bool operator==(const SlotRow&) const = default;
	};
	static_assert(sizeof(SlotRow) == 24);
	inline constexpr std::uint32_t kRowGeometryMask = 0x000FFFFFu;
	inline constexpr std::uint32_t kRowSurfaceShift = 20, kRowSurfaceMask = 7u << kRowSurfaceShift;  // Surface
	inline constexpr std::uint32_t kRowEffect = 1u << 23;                                            // its material row is laid out as an effect's
	inline constexpr std::uint32_t kRowSeeThrough = 1u << 24;                                        // blended
	inline constexpr std::uint32_t kRowAdds = 1u << 25;                                              // blended, and it only adds light
	inline constexpr std::uint32_t kRowLodLand = 1u << 26;
	inline constexpr std::uint32_t kRowSways = 1u << 27;
	inline constexpr std::uint32_t kRowObjectLod = 1u << 28;
	inline constexpr std::uint32_t kRowFading = 1u << 29;  // drawn blended while it fades
	inline constexpr std::uint32_t kRowCutout = 1u << 30;
	inline constexpr std::uint32_t kRowTwoSided = 1u << 31;
	inline constexpr std::uint32_t kMaterialSlotMask = 0x007FFFFFu;
	inline constexpr std::uint32_t kMaterialThresholdShift = 24;
	inline constexpr std::uint32_t kMaterialVertexAlpha = 1u << 23;  // the surface's alpha is its texture's times the vertices'

	// SlotRow::shading and RaySceneObject::Shading (Common/RayScene.hlsli, kRaySceneShading*). The low byte is where a landscape's
	// vertices have their layer weights, 0 for no landscape.
	inline constexpr std::uint32_t kShadingLandWeightsMask = 0xFFu;
	inline constexpr std::uint32_t kShadingVertexColour = 1u << 8;
	inline constexpr std::uint32_t kShadingSnow = 1u << 9;
	inline constexpr std::uint32_t kShadingPaletteColour = 1u << 10;
	inline constexpr std::uint32_t kShadingPaletteAlpha = 1u << 11;
	inline constexpr std::uint32_t kShadingIgnoreTextureAlpha = 1u << 12;
	inline constexpr std::uint32_t kShadingFalloff = 1u << 13;
	inline constexpr std::uint32_t kShadingGlows = 1u << 14;
	inline constexpr std::uint32_t kShadingTexture = 1u << 15;

	/** @brief Where a geometry's triangles are now, for shaders that read them. It changes when the pool moves the ranges. */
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
	/** @brief MeshRow::layout of a vertex buffer. */
	std::uint32_t VertexLayoutOf(std::uint64_t a_vertexDesc, std::uint32_t a_stride);

	/** @brief Where the triangles of a deformed object's partition are, for shaders that read them. */
	struct PartRow
	{
		RenderGraph::BufferRef vertices, indices;  // the source vertices, and the first index
		RenderGraph::BufferRef positions;          // float3 per vertex, as the deform pass last wrote them
		std::uint32_t layout = 0;                  // as MeshRow's
		std::uint32_t pad = 0;
		bool operator==(const PartRow&) const = default;
	};
	static_assert(sizeof(PartRow) == 32);
	/** @brief The most distinct geometries. The address table is made for this many. */
	inline constexpr std::uint32_t kMaxGeometries = 1u << 17;
	static_assert(kMaxGeometries <= kRowGeometryMask && static_cast<std::uint32_t>(Surface::Count) <= 8);
	/** @brief The most ranges of all geometries that have several, and of one. */
	inline constexpr std::uint32_t kMaxRanges = 1u << 16, kMaxGeometryRanges = 1u << 14;
	/** @brief The most partitions of all deformed objects. */
	inline constexpr std::uint32_t kMaxParts = 1u << 16;

	/** @brief What an object draws with until its new geometry has a structure. */
	struct StandIn
	{
		std::uint32_t slot = 0, geometry = 0;  // the geometry's index
	};

	/** @brief What one payload's objects need. Immutable. */
	struct Scene
	{
		std::vector<SlotRow> rows;                                                       // by object slot
		std::vector<MeshRow> meshes;                                                     // by geometry index
		std::vector<std::shared_ptr<const Geometry>> geometries;                         // by geometry index. Null for a free index.
		std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> verdicts{};  // live objects by Classify's answer
		std::vector<std::shared_ptr<const Skin>> skins;                                  // by geometry index. Null for a rigid one.
		std::uint32_t geometryCount = 0;                                                 // those that are not null
		std::vector<StandIn> standIns;                                                   // of objects that draw another part of their mesh now
		std::uint32_t rangeChanges = 0;                                                  // objects that did so, since the world began
		std::shared_ptr<void> registry;                                                  // the builder's own state, which the next build goes on from
	};

	/** @brief Install. a_install runs on the render thread with the adopted scene, or null when the payload goes. */
	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene));
}
