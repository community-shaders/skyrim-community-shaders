// What a pool reads of the frame's engine globals and of its version, and the pools' posted rows.

#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

namespace SceneRenderer::Api
{
	std::uint32_t FrameRowSetProducer::TextureTransformBuffer() const { return globals ? globals->material.vanilla.textureTransformBuffer : 0u; }
}

namespace SceneRenderer::Extensions
{
	std::uint32_t FrameRowSetIndex(Api::FrameRowSetId a_pool) { return FrameValues::Get().RowSetIndex(a_pool); }

	void PostFrameRowSetRows(std::vector<std::uint32_t>& a_out)
	{
		const auto pools = RegisteredRowSets();
		a_out.assign(pools.size(), 0u);
		for (std::size_t i = 0; i < pools.size(); ++i)
			if (pools[i].postRows)
				a_out[i] = pools[i].postRows();
	}
}
