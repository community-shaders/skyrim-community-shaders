#pragma once

// Copies the upload job's staged rows into the scene set's frame value buffers (FrameValuesScatterCS.hlsl).

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Gpu/ScatterRuns.h"

namespace org
{
	class RenderPass;
}

namespace SceneRenderer::Api
{
	class PassContext;
}

namespace SceneRenderer::FrameValuesScatter
{
	/** @brief Null before the scene's set is made. For the shadow and depth epochs. */
	std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext& a_context);

	// Must match FrameValuesScatterCS.hlsl.
	inline constexpr std::uint32_t kChunkBytes = 16384;
	inline constexpr std::uint32_t kGroups = 256;     // of 64 threads. Each group copies every kGroups-th chunk
	inline constexpr std::uint32_t kLatchBytes = 16;  // the staging buffer's view and the slice's offset, 0 when the run copies nothing

	/** @brief The start of a frame's staging slice. A BufferRef per target, the chunk table and the rows follow. */
	struct Header
	{
		std::uint32_t chunks = 0;
		std::uint32_t table = 0;  // the chunk table's first byte in the buffer
		std::uint32_t targets = 0;
		std::uint32_t padding = 0;
	};
	static_assert(sizeof(Header) == 16 && sizeof(RenderGraph::BufferRef) == 8);

	/** @brief One copy of at most kChunkBytes, 16-byte aligned at both ends. srcByte counts from the buffer's start. */
	struct Chunk
	{
		std::uint32_t target = 0;
		std::uint32_t dstByte = 0;
		std::uint32_t srcByte = 0;
		std::uint32_t bytes = 0;
	};
	static_assert(sizeof(Chunk) == 16);

	/** @brief Where the chunk table starts in a slice. */
	inline constexpr std::uint64_t TableAt(std::size_t a_targets) { return (sizeof(Header) + a_targets * sizeof(RenderGraph::BufferRef) + 15) & ~std::uint64_t(15); }
	/** @brief The most table and rows one upload takes for a version of a_bytes, sent whole or in any runs. */
	inline constexpr std::uint64_t MostBytes(std::uint64_t a_bytes) { return ScatterRuns::MostBytes(a_bytes, kChunkBytes, sizeof(Chunk)); }
}
