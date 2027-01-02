#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <vector>

namespace DCLF::Features::RayScene
{
	/** @brief Why an object is left out. The first rule that refuses it names the reason. */
	enum class Refusal : std::uint8_t
	{
		None,          // the ray scene holds it
		NotDrawn,      // no view a ray stands for draws it: the volumetric copy, or an object that has no part in the main view yet
		NoDraw,        // it has no geometry, or its level draws none of its ranges
		Decal,         // it lies on another surface, which the ray scene has
		BlendedHands,  // a blended surface of the first person: the glow of a spell
		Particles,     // a particle system's quads: the vertex stage makes them
		VertexStream,  // its positions are in a second stream that does not hold all of them
		NotPooled,     // its buffers are not in the geometry pool, or a rigid object's ranges name several
		ShadowCutout   // a shadow caster with holes that nothing else draws: the scene has no texture for it
	};

	/** @brief Every kind but Solid has an instance mask of its own (Common/RayScene.hlsli, kRaySceneSurface*). Three bits of SlotRow::geometry. */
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
	Surface SurfaceOf(const SceneTables& a_tables, std::uint32_t a_slot);
	bool SeeThrough(const SceneTables& a_tables, std::uint32_t a_slot);

	/** @brief Only for live slots (IsLive). */
	Refusal Classify(const SceneTables& a_tables, std::uint32_t a_slot);
	bool IsLive(const SceneTables& a_tables, std::uint32_t a_slot);

	/** @brief A feature object bit (SceneTables::featureBits): an opaque object that is blended only because it fades in or out. */
	inline constexpr std::uint32_t kFeatureFading = 1u << 2;
	bool FadesOnly(const Api::LightingJoinView& a_view);
	/** @brief Likewise: a shape of the object LOD. The technique does not tell, because LOD generators copy shapes with the full mesh's. */
	inline constexpr std::uint32_t kFeatureObjectLod = 1u << 3;
	bool IsObjectLodShape(const Api::LightingJoinView& a_view);

	/** @brief A tree or plant of the main view that its vertex stage sways. */
	bool Sways(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief Its vertex stage lowers it around the loaded cells. */
	bool IsLodLand(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief A skin, a face, or LOD land: it has a structure of its own. A rigid tree is none, since it has one only while the wind moves it. */
	bool IsDeformed(const SceneTables& a_tables, std::uint32_t a_slot);
	bool BlendsBones(const SceneTables& a_tables, std::uint32_t a_slot);
	/** @brief The whole shape's, also for an object LOD range, whose indices reach all of them. */
	inline std::uint32_t VerticesOf(const GeometryBuffers& a_geometry)
	{
		return a_geometry.vertexStride ? static_cast<std::uint32_t>(a_geometry.vertexBytes / a_geometry.vertexStride) : 0;
	}

	/** @brief An object LOD shape has one per run of its shown segments, others have one. */
	struct IndexRange
	{
		std::uint32_t first = 0, count = 0;
		bool operator==(const IndexRange&) const = default;
	};

	/** @brief Objects with the same key share a structure. The contents ids stay the same when the pool moves the bytes. */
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
	/** @brief The ranges are in draw order. A deformed object's may be in several index buffers. */
	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges);
	GeometryKey OwnKeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges);
	/** @brief In draw order: its own slot, or an object LOD shape's shown ranges. */
	template <class F>
	void ForEachRange(const SceneTables& a_tables, std::uint32_t a_slot, F&& a_visit)
	{
		const std::uint32_t ranges = a_tables.drawnRanges[a_slot];
		std::uint32_t geometry = a_tables.objects[a_slot].geometryIndex;
		const std::uint32_t links = ranges & kRangeChain ? ranges & kRangeChainCount : 1u;
		for (std::uint32_t link = 0; link < links && geometry < a_tables.geometries.size(); ++link) {
			a_visit(geometry);
			geometry = a_tables.geometries[geometry].nextRange;
		}
	}
	bool DrawsAnyOf(const SceneTables& a_tables, std::uint32_t a_slot, const std::vector<std::uint8_t>& a_written);
	bool IsObjectLod(const SceneTables& a_tables, std::uint32_t a_slot);
}
