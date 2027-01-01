// The frame values' scatter pass, first in the shadow and depth epochs. Only the frame's first committed epoch opens it
// (FrameValues::LatchScatter); the other runs' latches are zeroed.

#include "SceneRenderer/Gpu/FrameValuesScatter.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <rhi.h>

namespace SceneRenderer::FrameValuesScatter
{
	namespace
	{
		constexpr const char* kShader = "SceneRenderer/FrameValuesScatterCS.hlsl";
		struct Constants
		{
			std::uint32_t latchIndex = 0, latchOffset = 0;
			std::uint32_t padding[2]{};
		};
		static_assert(sizeof(Constants) == 16);

		const SetupPrograms::Compute kProgram{ "DCLF frame values scatter", [] {
												  return ComputeProgram::Desc{ .source = kShader, .constantWords = sizeof(Constants) / 4 };
											  } };

	}

	/** @brief Not the GPU-written row sets. Every reader declares the buffers, so the graph orders this between the frames' reads. */
	std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext&)
	{
		auto buffers = FrameValues::Get().Buffers();
		if (buffers.empty() || !buffers[0])
			return nullptr;
		org::services::DispatchPassDesc<Constants> desc;
		desc.declare = [buffers = std::move(buffers)](org::PassBuilder& a_builder, auto&) {
			const std::span<const org::UavView> noViews{};
			for (std::size_t b = 0; b < buffers.size(); ++b)
				if (buffers[b] && FrameValues::Scattered(b))
					(void)a_builder.UnorderedAccess(*buffers[b], noViews);
			// Its batch waits for the upload job's signal. Every reader of the buffers follows it through the graph.
			if (const auto wait = FrameValues::Get().FrameWaitBuffer())
				(void)a_builder.ShaderResource(*wait, std::span<const org::SrvView>{});
		};
		desc.prepare = [program = kProgram.Get(), latch = FrameValues::Get().ScatterLatch()](const org::PassPrepareContext&) {
			org::services::Dispatch<Constants> dispatch;
			if (latch)
				dispatch.kernel = program;
			dispatch.latch = latch;
			dispatch.x = kGroups;
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}
