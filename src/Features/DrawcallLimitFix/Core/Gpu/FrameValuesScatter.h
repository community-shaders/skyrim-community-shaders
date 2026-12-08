#pragma once

// The frame values' scatter: the upload job's staged rows copied into the scene set's frame value buffers on the GPU.
// FrameValues.cpp writes the header and staging, FrameValuesScatter.cpp records the pass, FrameValuesScatterCS.hlsl copies.

#include "RenderGraph/BufferRef.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace org
{
	class RenderPass;
}

namespace DCLF::Api
{
	class PassContext;
}

namespace DCLF::FrameValuesScatter
{
	/** @brief The scatter pass, or null before the scene's set is made. Core registers it in the shadow and depth epochs. */
	std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext& a_context);

	// Must match FrameValuesScatterCS.hlsl.
	inline constexpr std::uint32_t kChunkBytes = 16384;
	inline constexpr std::uint32_t kGroups = 256;  // of 64 threads; each group copies every kGroups-th chunk
	inline constexpr std::uint32_t kLatchBytes = 16;  // the header's view and offset, 0 when the run copies nothing

	/**
	 * @brief Kick writes it with the targets and no chunks. The upload job sets staging, then the chunk count, before it signals.
	 * A run reads it once its batch's frame wait passed. A BufferRef per target (FrameValueBuffers order) follows it.
	 */
	struct Header
	{
		std::uint32_t chunks = 0;
		std::uint32_t staging = 0;  // the staging region's view: the chunk table at offset 0, then the rows
		std::uint32_t targets = 0;
		std::uint32_t padding = 0;
	};
	static_assert(sizeof(Header) == 16 && sizeof(RenderGraph::BufferRef) == 8);
	/** @brief The header's bytes with a_targets refs. */
	inline constexpr std::uint64_t HeaderBytes(std::size_t a_targets) { return sizeof(Header) + a_targets * sizeof(RenderGraph::BufferRef); }

	/** @brief One copy of at most kChunkBytes, 16-byte aligned at both ends. srcByte counts from the staging view's start. */
	struct Chunk
	{
		std::uint32_t target = 0;
		std::uint32_t dstByte = 0;
		std::uint32_t srcByte = 0;
		std::uint32_t bytes = 0;
	};
	static_assert(sizeof(Chunk) == 16);
}
