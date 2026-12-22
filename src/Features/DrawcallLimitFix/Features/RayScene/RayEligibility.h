#pragma once

// Which objects the ray scene holds, decided from the scene's tables alone.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace DCLF::Features::RayScene
{
	/** @brief Why an object is left out. The first rule that refuses it names the reason. */
	enum class Refusal : std::uint8_t
	{
		None,               // the ray scene holds it
		NotMainView,        // only other views draw it: shadow casters, first person, the volumetric copy
		NoDraw,             // it has no geometry, or its level draws none of its ranges
		Blended,            // a decal, a blended or a refracting surface, or water
		PaletteVertices,    // a skin's bones or a particle system's quads place its vertices
		TreeAnimation,      // its vertex stage sways it
		LodLand,            // its vertex stage lowers it around the loaded cells
		VertexStream,       // its positions are in a second, engine-written stream
		NotPooled,          // its buffers are not in the geometry pool
		EffectCutout,       // an effect whose texture cuts holes: its shader mixes the alpha from more than the texture
		TooManyGeometries,  // the geometry index is out of numbers (kMaxGeometries)
		Count
	};
	std::string_view NameOf(Refusal a_refusal);

	/** @brief a_slot's verdict. A free slot has none, so ask only for live ones (IsLive). */
	Refusal Classify(const SceneTables& a_tables, std::uint32_t a_slot);
	bool IsLive(const SceneTables& a_tables, std::uint32_t a_slot);

	/**
	 * @brief A feature object bit (SceneTables::featureBits): an opaque object that is blended only because it fades in or out. Its
	 * record looks like a blended surface's, whose other causes stay.
	 */
	inline constexpr std::uint32_t kFeatureFading = 1u << 2;
	bool FadesOnly(const Api::LightingJoinView& a_view);
	/**
	 * @brief Likewise: a shape of the object LOD. DCLF draws no other sub-index shape. The technique does not tell: tree LOD shapes and
	 * others that a LOD generator copies draw with the technique of the full mesh.
	 */
	inline constexpr std::uint32_t kFeatureObjectLod = 1u << 3;
	bool IsObjectLodShape(const Api::LightingJoinView& a_view);

	/** @brief A part of a shape's index list that is drawn. An object LOD shape has one per run of its shown segments, others have one. */
	struct IndexRange
	{
		std::uint32_t first = 0, count = 0;
		bool operator==(const IndexRange&) const = default;
	};

	/**
	 * @brief What a bottom level structure is built from. Objects with the same key share one. The contents ids name the bytes and
	 * stay the same when the pool moves them (GpuResources::ContentsOf).
	 */
	struct GeometryKey
	{
		std::uint64_t vertexContents = 0, indexContents = 0;
		std::uint32_t firstIndex = 0, indexCount = 0;  // the first range's first, and all ranges' count
		std::uint32_t vertexCount = 0, vertexStride = 0;
		std::uint64_t rangesHash = 0;  // of the ranges, 0 for a single one
		bool SameBuffers(const GeometryKey& a_other) const { return vertexContents == a_other.vertexContents && indexContents == a_other.indexContents; }
		bool operator==(const GeometryKey&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<GeometryKey>);
	struct GeometryKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const GeometryKey& a_key) const noexcept { return ankerl::unordered_dense::detail::wyhash::hash(&a_key, sizeof(a_key)); }
	};
	/** @brief The key of an object Classify takes, and its ranges in draw order. */
	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges);
	/** @brief Whether a_slot draws one of the geometry slots marked in a_written. */
	bool DrawsAnyOf(const SceneTables& a_tables, std::uint32_t a_slot, const std::vector<std::uint8_t>& a_written);
	/** @brief Whether a_slot is a shape of the object LOD. */
	bool IsObjectLod(const SceneTables& a_tables, std::uint32_t a_slot);
}
