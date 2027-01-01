#pragma once

// Hook points where rows that name static geometry leave for the GPU, for the lease check.

#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Gpu/LeasedPlace.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Render/Payload/KeptStores.h"

#include <cstdint>

namespace SceneRenderer::Draws
{
	struct StreamViews;
}

namespace DCLF::Diagnostics
{
	/** @brief A snapshot with these streams is about to be posted. The snapshot builder's thread. */
	struct GeometryPosted
	{
		const Draws::StreamViews& streams;
	};

	/** @brief A mirror sends a mesh's row. Render thread. */
	struct MeshRowSent
	{
		const char* table;
		std::uint32_t slot;
		const char* outside;  // MeshOutsideLease's answer
	};

	/** @brief Tells the lease check about a mesh of the grass or tree LOD mirror, whose row is sent now. */
	template <class Mesh>
	void NoteMeshRowSent(const char* a_table, std::uint32_t a_slot, const Mesh* a_mesh)
	{
		if (a_mesh && Armed<MeshRowSent>())
			Notify(MeshRowSent{ a_table, a_slot, MeshOutsideLease(a_mesh->row, GpuResources::PlaceOf(a_mesh->vertexOwner), GpuResources::PlaceOf(a_mesh->indexOwner)) });
	}
}
