#pragma once

#include "TextureStreaming/MeshChunks.h"

#include <chrono>
#include <memory>
#include <vector>

namespace RE
{
	class BSGeometry;
}

/**
 * @brief The chunks of the scene's unskinned meshes (TextureStreaming/MeshChunks.h), which texture streaming estimates resolutions from.
 * A capture copies a mesh's positions and UVs, once per vertex buffer, since the engine may free its own copy later. The streaming worker
 * turns the copies into chunks.
 */
namespace SceneRenderer::MeshDetail
{
	class Detail;

	/** @brief At install, before any capture (CS_DCLF_TEX_MESH_CHUNKS). Without it Capture copies nothing and no mesh has chunks. */
	void Enable();
	/** @brief Any thread. */
	bool Enabled();

	/** @brief In a capture, where the geometry can be read. Null for a mesh without chunks: skinned, dynamic or instanced, or with no copy of its own. */
	std::shared_ptr<Detail> Capture(const RE::BSGeometry& a_geometry);

	/** @brief The streaming worker. Makes the waiting meshes' chunks, for a_most at most. */
	void BuildWaiting(std::chrono::milliseconds a_most);

	/** @brief The streaming worker. The mesh's chunks, or null while they are not made. Empty if no part of it needs resolution. */
	const std::vector<TextureStreaming::MeshChunks::Chunk>* ChunksOf(const Detail* a_detail);
}
