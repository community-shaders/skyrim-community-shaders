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
		NotDrawn,           // no view a ray stands for draws it: the volumetric copy, or an object that has no part in the main view yet
		NoDraw,             // it has no geometry, or its level draws none of its ranges
		Decal,              // it lies on another surface, which the ray scene has
		BlendedHands,       // a blended surface of the first person: the glow of a spell
		Particles,          // a particle system's quads: the vertex stage makes them
		VertexStream,       // its positions are in a second stream that does not hold all of them
		NotPooled,          // its buffers are not in the geometry pool, or a rigid object's ranges name several
		ShadowCutout,       // a shadow caster with holes that nothing else draws: the scene has no texture for it
		TooManyGeometries,  // the geometry index is out of numbers (kMaxGeometries)
		Count
	};
	std::string_view NameOf(Refusal a_refusal);

	/**
	 * @brief What kind of surface an object is. Every kind but Solid has an instance mask of its own, which a ray asks for
	 * (Common/RayScene.hlsli, kRaySceneSurface*). Three bits of SlotRow::geometry.
	 */
	enum class Surface : std::uint8_t
	{
		Solid,    // an opaque mesh of the main view, with or without holes
		Blended,  // a Lighting surface that is blended or refracts: glass, ice, hair, a ghost
		Effect,   // an effect that is blended, or that has holes: a glow, a light beam, a web, mist
		Water,
		ShadowOnly,   // drawn only into shadow maps: the player's body in first person
		FirstPerson,  // the arms and what they hold, which only the first-person camera draws
		Grass,        // no object of the tables: RayGrass.h
		Count
	};
	std::string_view NameOf(Surface a_surface);
	/** @brief Of an object Classify takes. */
	Surface SurfaceOf(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief Whether an object Classify takes blends what is behind it. */
	bool SeeThrough(const SceneTables& a_tables, std::uint32_t a_slot);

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

	/** @brief Whether a_slot is one of the main view's objects whose vertex stage sways it in the wind: a tree or a plant. */
	bool Sways(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief Whether a_slot is LOD land, which its vertex stage lowers around the loaded cells. */
	bool IsLodLand(const SceneTables& a_tables, std::uint32_t a_slot);
	/**
	 * @brief Whether a_slot's vertices move in its own space: a skin, a shape whose positions DCLF uploads (a face), or LOD land. Such an
	 * object has a structure of its own, over positions a pass writes. A rigid tree is none: it has one only while the wind moves it.
	 */
	bool IsDeformed(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief Whether a deformed object's vertex stage blends bones. One without keeps its positions as they are uploaded. */
	bool BlendsBones(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief The vertices of a geometry's buffer. A skin partition counts its own, and indexes the whole skin's. */
	inline std::uint32_t VerticesOf(const GeometryBuffers& a_geometry)
	{
		return a_geometry.vertexStride ? static_cast<std::uint32_t>(a_geometry.vertexBytes / a_geometry.vertexStride) : 0;
	}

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
		std::uint64_t owner = 0;       // a deformed object's identity: nothing shares its structure. 0 for a rigid one.
		bool SameBuffers(const GeometryKey& a_other) const { return vertexContents == a_other.vertexContents && indexContents == a_other.indexContents; }
		bool operator==(const GeometryKey&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<GeometryKey>);
	struct GeometryKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const GeometryKey& a_key) const noexcept { return ankerl::unordered_dense::detail::wyhash::hash(&a_key, sizeof(a_key)); }
	};
	/** @brief The key of an object Classify takes, and its ranges in draw order. A deformed one's ranges may be in several index buffers. */
	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges);
	/** @brief The key of a structure that is a_slot's alone, whether or not its mesh could be shared. */
	GeometryKey OwnKeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges);
	/** @brief The geometry slots a_slot draws, in draw order: its own, a skin's partitions of any level, or an object LOD shape's shown ranges. */
	template <class F>
	void ForEachRange(const SceneTables& a_tables, std::uint32_t a_slot, F&& a_visit)
	{
		const std::uint32_t partitions = a_tables.skinPartitions[a_slot];
		if (partitions == kNoPartitions)
			return;
		const bool chain = (partitions & kPartitionChain) != 0;
		std::uint32_t geometry = a_tables.objects[a_slot].geometryIndex;
		const std::uint32_t links = chain ? partitions & kPartitionChainCount : DecalSpanOf(partitions);
		for (std::uint32_t link = 0; link < links && geometry < a_tables.geometries.size(); ++link) {
			if (chain || !partitions || ((partitions >> link) & 1))
				a_visit(geometry);
			geometry = a_tables.geometries[geometry].nextPartition;
		}
	}
	/** @brief Whether a_slot draws one of the geometry slots marked in a_written. */
	bool DrawsAnyOf(const SceneTables& a_tables, std::uint32_t a_slot, const std::vector<std::uint8_t>& a_written);
	/** @brief Whether a_slot is a shape of the object LOD. */
	bool IsObjectLod(const SceneTables& a_tables, std::uint32_t a_slot);
}
