#pragma once

// The structures of meshes that no object slot has: grass and tree LOD. One per mesh, for the instances that a pass of the GPU makes.
// Render thread only.

#include "Features/DrawcallLimitFix/Features/RayScene/RayArena.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace SceneRenderer::Api
{
	class CommitContext;
}

namespace DCLF::Features::RayScene
{
	struct GeometryInputs;
	struct Resources;
	struct Run;

	/** @brief A mesh as the passes read it, by its slot. RayGrassCS.hlsl and RayTreeLodCS.hlsl mirror it. */
	struct MeshSetRow
	{
		std::uint64_t address = 0;  // its structure's, or 0
		std::uint32_t layout = 0;   // MeshRow::layout
		std::uint32_t pad = 0;
	};
	static_assert(sizeof(MeshSetRow) == 16);

	struct MeshSetCensus
	{
		std::uint32_t meshes = 0, proven = 0, refused = 0;
		std::uint64_t triangles = 0, bytes = 0, pageBytes = 0;
	};

	/** @brief Built whole and left as they are: together they are a few megabytes at most. */
	class MeshSet
	{
	public:
		struct Source
		{
			const std::shared_ptr<const void>*vertices = nullptr, *indices = nullptr;  // the mirror's leases
			std::uint64_t vertexDesc = 0;
			std::uint32_t vertexStride = 0, indexCount = 0;
		};
		/** @brief A plan's surroundings. */
		struct Planning
		{
			const Api::CommitContext& commit;
			const Resources& resources;
			const std::shared_ptr<Run>& run;  // gets the builds, in a wave after its others
			std::uint32_t completed = 0;
			std::vector<Structure>& released;
			std::vector<std::shared_ptr<const GeometryInputs>>& inputs;
		};

		/** @brief a_name: the pages' and the structures'. */
		MeshSet(const char* a_name, std::uint32_t a_mostMeshes);

		/** @brief a_sources: by mesh slot, without a value for a free one. a_rows gets a MeshSetRow for each of the most meshes. */
		void Plan(const Planning& a_planning, const std::vector<std::optional<Source>>& a_sources, const std::shared_ptr<org::Buffer>& a_rows);
		MeshSetCensus TakeCensus() const;
		std::uint64_t PageBytes() const { return arena.Bytes(); }
		std::uint32_t MostMeshes() const { return mostMeshes; }

	private:
		struct Mesh
		{
			bool held = false;
			std::weak_ptr<const void> source;  // the mirror's lease. It must not be held here: the pool could not move the buffer.
			Structure structure;
			std::shared_ptr<const Run> evidence;  // the run whose build is waited for
			bool proven = false, refused = false;
			std::uint32_t triangles = 0;
		};
		const char* name;
		std::uint32_t mostMeshes;
		Arena arena;
		std::vector<Mesh> meshes;  // by slot
		std::vector<MeshSetRow> sent;
	};
}
