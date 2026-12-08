// What a pool reads of the frame's engine globals and of its version, and the pools' posted rows.

#include "Features/DrawcallLimitFix/Core/Extensions/FrameValuePools.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"

namespace DCLF::Api
{
	std::uint32_t FrameValuePoolProducer::TextureTransformBuffer() const { return globals ? globals->material.vanilla.textureTransformBuffer : 0u; }
}

namespace DCLF::Extensions
{
	std::uint32_t FrameValuePoolIndex(Api::FrameValuePoolId a_pool) { return FrameValues::Get().PoolIndex(a_pool); }
	std::uint64_t FrameValuePoolRows(Api::FrameValuePoolId a_pool) { return FrameValues::Get().PoolRows(a_pool); }

	void PostFrameValuePoolRows(std::vector<std::uint32_t>& a_out)
	{
		const auto pools = RegisteredPools();
		a_out.assign(pools.size(), 0u);
		for (std::size_t i = 0; i < pools.size(); ++i)
			if (pools[i].postRows)
				a_out[i] = pools[i].postRows();
	}
}
