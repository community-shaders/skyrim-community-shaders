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

namespace SceneRenderer::Api
{
	class PassContext;
}

namespace SceneRenderer::FrameValuesScatter
{
	/** @brief The scatter pass, or null before the scene's set is made. Core registers it in the shadow and depth epochs. */
	std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext& a_context);

	// Must match FrameValuesScatterCS.hlsl.
	inline constexpr std::uint32_t kChunkBytes = 16384;
	inline constexpr std::uint32_t kGroups = 256;  // of 64 threads; each group copies every kGroups-th chunk
	inline constexpr std::uint32_t kLatchBytes = 16;  // the header's view and offset, 0 when the run copies nothing

	/**
	 * @brief The start of the upload's own staging region. Kick writes it with the targets and no chunks. The upload job writes the
	 * table and the rows, in its own region or in the lent overflow region, then their view, the table's place and the chunk count,
	 * before it signals. A run reads it once its batch's frame wait passed. A BufferRef per target (FrameValueBuffers order) follows it.
	 * view and table name the region with the chunk table; each chunk names the region holding its rows.
	 */
	struct Header
	{
		std::uint32_t chunks = 0;
		std::uint32_t view = 0;   // the region holding the chunk table
		std::uint32_t table = 0;  // the chunk table's first byte in that view
		std::uint32_t targets = 0;
	};
	static_assert(sizeof(Header) == 16 && sizeof(RenderGraph::BufferRef) == 8);
	/** @brief The header's bytes with a_targets refs. */
	inline constexpr std::uint64_t HeaderBytes(std::size_t a_targets) { return sizeof(Header) + a_targets * sizeof(RenderGraph::BufferRef); }

	/**
	 * @brief Where a staging region holds the chunk table and the rows, and what each holds at most. Kick makes the regions and sizes
	 * them, so the job never makes memory: the scatter's batch is submitted before the job runs (FrameArena).
	 */
	struct Layout
	{
		std::uint32_t tableAt = 0, tableEntries = 0;
		std::uint64_t dataAt = 0, dataBytes = 0;
		std::uint64_t Bytes() const { return dataAt + dataBytes; }
	};

	/**
	 * @brief One copy of at most kChunkBytes, 16-byte aligned at both ends, from the staging region whose view it names. srcByte
	 * counts from that view's start. A staging area larger than kStagingPartBytes is split in several regions (FrameValues'
	 * AcquireParts), so each chunk names its own.
	 */
	struct Chunk
	{
		std::uint32_t target = 0;
		std::uint32_t dstByte = 0;
		std::uint32_t srcByte = 0;
		std::uint32_t bytes = 0;
		std::uint32_t view = 0;
		std::uint32_t padding[3]{};
	};
	static_assert(sizeof(Chunk) == 32);

	/**
	 * @brief The largest staging region the scatter takes: a staging area larger than this is split in regions of this size. On
	 * D3D12 an arena chunk this size or larger is a committed buffer of its own, which the render thread releases in the free slices
	 * at about 0.3-0.55 ms a MB; a 4 MB one fits a frame's slack where the 8-39 MB regions of one piece took 2-11 ms. Smaller chunks
	 * would share the arena's 32 MB blocks, whose release costs as much as a large chunk's.
	 */
	inline constexpr std::uint64_t kStagingPartBytes = 4ull << 20;
}
