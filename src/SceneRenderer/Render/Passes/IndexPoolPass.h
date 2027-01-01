#pragma once

#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Internal.h"

#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>

namespace SceneRenderer::Draws
{
	/** @brief The latch of the commit that gave out the frame's new ranges, and where the copy dispatch is in it. */
	struct IndexPoolLatch
	{
		std::shared_ptr<const org::LatchBlock> latch;
		std::uint32_t poolOffset = 0;
	};

	/** @brief Copies this frame's new index pool ranges before draws read the pool. a_latchOf(preparation) is an IndexPoolLatch. */
	template <class LatchOf>
	std::shared_ptr<org::RenderPass> MakeIndexPoolPass(std::shared_ptr<IndexPool> a_pool, LatchOf a_latchOf)
	{
		org::services::DispatchPassDesc<IndexPoolConstants> desc;
		desc.declare = [pool = a_pool](org::PassBuilder& a_builder, auto& a_views) {
			a_views.Bind(&IndexPoolConstants::copiesIndex, a_builder.ShaderResource(*pool->copies).View());
			a_views.Bind(&IndexPoolConstants::poolIndex, a_builder.UnorderedAccess(*pool->indices).View());
		};
		desc.prepare = [pool = std::move(a_pool), latchOf = std::move(a_latchOf)](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<IndexPoolConstants> dispatch;
			const IndexPoolLatch latch = latchOf(a_preparation);
			if (!latch.latch)
				return dispatch;
			dispatch.kernel = pool->program;
			dispatch.latch = latch.latch;
			dispatch.latchOffset = latch.poolOffset;
			dispatch.latchedGroups = latch.poolOffset;
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}
