#pragma once

// The second vertex stream: per-frame float4 positions for objects whose engine draws read BSDynamicTriShape::dynamicData.
// Core's draws have a single second-stream slot, so only one stream exists. Dynamic shapes wait until they have a row.

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace org
{
	class VersionedBuffer;
	namespace services
	{
		class NamedVersions;
	}
}

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
	class CommitUploads;
}

namespace SceneRenderer::Api
{
	struct VertexStreamRow
	{
		static constexpr std::uint32_t kNoObject = ~0u;
		static constexpr std::uint32_t kNoFirst = ~0u;
		std::uint32_t object = kNoObject;  // kNoObject marks a free row
		std::uint32_t first = kNoFirst;
		std::uint32_t count = 0;
		std::uint64_t generation = 0;     // a new value triggers an upload
		const float* vertices = nullptr;  // float4 per vertex, valid while owner is held
		std::shared_ptr<const std::vector<float>> owner;
	};

	// Features/Faces defines both.

	/** @brief Render thread, after scene resources setup. The stream's buffer. */
	std::shared_ptr<org::VersionedBuffer> VertexStreamOf(const Draws::SceneBuffers& a_scene);
	/** @brief Render thread, first in each commit. Returns how many rows it sent. */
	std::uint32_t UploadVertexStream(const org::services::NamedVersions& a_adopted, std::span<const VertexStreamRow> a_rows, const Draws::SceneBuffers& a_scene,
		Draws::CommitUploads& a_uploads);
}
