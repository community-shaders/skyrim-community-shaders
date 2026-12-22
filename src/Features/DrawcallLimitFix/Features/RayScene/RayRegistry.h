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

	/** @brief One distinct geometry. Its bottom level structure is made on the render thread. */
	struct Geometry : ::Snapshot::Holders::Live<Geometry>
	{
		GeometryKey key;
		// The render thread takes them when it first sees the geometry, and lets go once the structure is built. Holding them
		// longer would keep the pool from emptying their pages.
		mutable std::atomic<std::shared_ptr<const GeometryInputs>> inputs;
	};

	/** @brief An object slot's row, as RayInstancesCS.hlsl reads it. */
	struct SlotRow
	{
		std::uint32_t geometry = 0;  // the geometry's index plus one, or 0 when the ray scene does not hold the object, and kRow* flags
		std::uint32_t material = 0;  // DCLF's material slot, kMaterial* flags, and the alpha threshold in the top byte
		bool operator==(const SlotRow&) const = default;
	};
	static_assert(sizeof(SlotRow) == 8);
	inline constexpr std::uint32_t kRowGeometryMask = 0x00FFFFFFu;
	inline constexpr std::uint32_t kRowCutout = 1u << 30;
	inline constexpr std::uint32_t kRowTwoSided = 1u << 31;
	inline constexpr std::uint32_t kMaterialSlotMask = 0x007FFFFFu;
	inline constexpr std::uint32_t kMaterialThresholdShift = 24;
	inline constexpr std::uint32_t kMaterialVertexAlpha = 1u << 23;  // the surface's alpha is its texture's times the vertices'

	/** @brief Where a geometry's triangles are now, for shaders that read them. It changes when the pool moves the ranges. */
	struct MeshRow
	{
		RenderGraph::BufferRef vertices, indices;  // of the first index
		std::uint32_t layout = 0;                  // bytes: the vertex stride, the texture coordinates' offset, the colour's offset, or kNoAttribute
		std::uint32_t pad[3] = {};
		bool operator==(const MeshRow&) const = default;
	};
	static_assert(sizeof(MeshRow) == 32);
	inline constexpr std::uint32_t kNoAttribute = 0xFF;
	/** @brief The most distinct geometries. The address table is made for this many. */
	inline constexpr std::uint32_t kMaxGeometries = 1u << 17;

	/** @brief What one payload's objects need. Immutable. */
	struct Scene
	{
		std::vector<SlotRow> rows;                                                       // by object slot
		std::vector<MeshRow> meshes;                                                     // by geometry index
		std::vector<std::shared_ptr<const Geometry>> geometries;                         // by geometry index. Null for a free index.
		std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> verdicts{};  // live objects by Classify's answer
		std::uint32_t geometryCount = 0;                                                 // those that are not null
		std::shared_ptr<void> registry;                                                  // the builder's own state, which the next build goes on from
	};

	/** @brief Install. a_install runs on the render thread with the adopted scene, or null when the payload goes. */
	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene));
}
