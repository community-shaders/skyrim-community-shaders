#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	/** @brief What a pipeline draws with: the shader descriptors, the raster state and the vertex layout. */
	struct ProgramKey
	{
		std::uint32_t vertexDescriptor = 0;  // after State::ModifyShaderLookup
		std::uint32_t pixelDescriptor = 0;
		std::uint32_t rasterFlags = 0;     // PipelineRasterFlags
		std::uint32_t passDescriptor = 0;  // the raw technique the Setup* functions read. Lighting's is bits 24-29
		std::uint64_t vertexLayout = 0;    // BSGraphics::VertexDesc without the stride

		bool operator==(const ProgramKey&) const = default;
	};
}
