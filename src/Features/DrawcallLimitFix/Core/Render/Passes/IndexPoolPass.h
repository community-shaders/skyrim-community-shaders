#pragma once

// The index pool's copy pass, made for the main and shadow epochs.

#include "Features/DrawcallLimitFix/Core/Render/Internal.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"

#include <Render/PassBuilders.h>

namespace DCLF::Draws
{
	struct IndexPoolBindings
	{
		org::DeclaredViewToken copies, indices;
	};

	struct IndexPoolPrepared
	{
		std::shared_ptr<const IndexPool> pool;
		std::shared_ptr<const org::LatchBlock> latch;
		std::uint32_t poolOffset = 0;  // ShadowLatchLayout::PoolOffset
		IndexPoolConstants constants{};
	};

	/** @brief Copies this frame's new index pool ranges before draws read the pool. Dispatched from the latch. */
	class IndexPoolPass final : public org::TypedRenderGraphPass<IndexPoolPass, IndexPoolPrepared, IndexPoolBindings>
	{
	public:
		// The latch holding the pool's dispatch, from whichever commit gave out ranges.
		struct LatchOf
		{
			std::shared_ptr<const org::LatchBlock> latch;
			std::uint32_t poolOffset = 0;
		};
		IndexPoolPass(std::shared_ptr<IndexPool> a_pool, std::function<LatchOf(const org::PassPrepareContext&)> a_latch) :
			pool(std::move(a_pool)), latchOf(std::move(a_latch)) {}

		IndexPoolBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			IndexPoolBindings bindings{};
			bindings.copies = a_builder.ShaderResource(*pool->copies).View();
			bindings.indices = a_builder.UnorderedAccess(*pool->indices).View();
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		IndexPoolPrepared Prepare(const IndexPoolBindings&, const org::PassPrepareContext& a_preparation) const
		{
			IndexPoolPrepared prepared{};
			const auto latch = latchOf(a_preparation);
			if (!latch.latch)
				return prepared;
			prepared.pool = pool;
			prepared.latch = latch.latch;
			prepared.poolOffset = latch.poolOffset;
			return prepared;
		}

		static void Record(const IndexPoolBindings& a_bindings, const IndexPoolPrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.pool || !a_prepared.latch)
				return;
			auto constants = a_prepared.constants;
			constants.copiesIndex = a_recording.Index(a_bindings.copies);
			constants.poolIndex = a_recording.Index(a_bindings.indices);
			const auto region = a_prepared.latch->At(a_recording.Run());
			const std::uint64_t offset = region.offset + a_prepared.poolOffset;
			constants.latchIndex = region.srvIndex;
			constants.latchOffset = static_cast<std::uint32_t>(offset);
			auto& commands = a_recording.Commands();
			const auto& program = *a_prepared.pool->program;
			commands.BindLayout(program.layout->GetHandle());
			commands.BindPipeline(program.Pipeline(a_recording));
			commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, kIndexPoolConstantWords, reinterpret_cast<const std::uint32_t*>(&constants));
			commands.ExecuteIndirect(a_prepared.pool->dispatchSignature->GetHandle(), region.buffer->GetAPIResource().GetHandle(), offset, {}, 0, 1);
		}

	private:
		std::shared_ptr<IndexPool> pool;
		std::function<LatchOf(const org::PassPrepareContext&)> latchOf;
	};
}
