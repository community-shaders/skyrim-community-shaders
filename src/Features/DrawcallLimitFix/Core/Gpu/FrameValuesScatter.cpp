// The frame values' scatter pass, first in the shadow and depth epochs. It copies the upload job's staged rows into the scene set's
// frame value buffers. Only the frame's first committed epoch opens it (FrameValues::LatchScatter); the other runs' latches are zeroed.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "Features/DrawcallLimitFix/Core/Render/Main/Resources.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValuesScatter.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SetupPrograms.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Latched.h"

#include "RenderGraph/ComputeProgram.h"
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <rhi.h>

#include <cstdint>
#include <memory>
#include <span>

namespace DCLF::FrameValuesScatter
{
	namespace
	{
		constexpr const char* kShader = "DrawcallLimitFix/FrameValuesScatterCS.hlsl";
		struct Constants
		{
			std::uint32_t latchIndex = 0, latchOffset = 0;
			std::uint32_t padding[2]{};
		};
		static_assert(sizeof(Constants) == 16);

		const SetupPrograms::Compute kProgram{ "DCLF frame values scatter", [] {
			return ComputeProgram::Desc{ .source = kShader, .constantWords = sizeof(Constants) / 4 };
		} };

		struct Bindings
		{};

		struct Prepared
		{
			std::shared_ptr<const ComputeProgram> program;
			std::shared_ptr<const org::LatchBlock> latch;
		};

		/**
		 * @brief Writes every frame value buffer but the GPU-written row sets'. The graph orders it after the earlier frames' reads of those versions and before
		 * this frame's, since every reader declares them (FrameValues::DeclareReads).
		 */
		class ScatterPass final : public org::TypedRenderGraphPass<ScatterPass, Prepared, Bindings>
		{
		public:
			ScatterPass(FrameValueBuffers a_buffers, std::shared_ptr<const ComputeProgram> a_program, std::shared_ptr<const org::LatchBlock> a_latch) :
				buffers(std::move(a_buffers)), program(std::move(a_program)), latch(std::move(a_latch)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const std::span<const org::UavView> noViews{};
				for (std::size_t b = 0; b < buffers.size(); ++b)
					if (buffers[b] && FrameValues::Scattered(b))
						(void)a_builder.UnorderedAccess(*buffers[b], noViews);
				// Its batch waits for the upload job's signal. Every reader of the buffers follows it through the graph.
				if (const auto wait = FrameValues::Get().FrameWaitBuffer())
					(void)a_builder.ShaderResource(*wait, std::span<const org::SrvView>{});
				return {};
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Prepared Prepare(const Bindings&, const org::PassPrepareContext&) const { return { program, latch }; }

			static void Record(const Bindings&, const Prepared& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.program || !a_frame.latch)
					return;
				Constants constants{};
				org::SetLatchWords(constants, *a_frame.latch, a_recording.Run());
				Draws::RecordDispatch(a_recording, *a_frame.program, constants, kGroups);
			}

		private:
			FrameValueBuffers buffers;
			std::shared_ptr<const ComputeProgram> program;
			std::shared_ptr<const org::LatchBlock> latch;
		};
	}

	std::shared_ptr<org::RenderPass> MakePass(const Api::PassContext&)
	{
		auto buffers = FrameValues::Get().Buffers();
		if (buffers.empty() || !buffers[0])
			return nullptr;
		return std::make_shared<ScatterPass>(std::move(buffers), kProgram.Get(), FrameValues::Get().ScatterLatch());
	}
}
