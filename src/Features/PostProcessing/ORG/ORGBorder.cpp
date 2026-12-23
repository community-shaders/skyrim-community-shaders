// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/PostProcessing/ORGPostEffect.h"

#include "Features/PostProcessing/Border.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/ShaderBindings.h"

#include <Resources/ExternalTextureResource.h>

namespace ORGPostChain
{
	namespace
	{
		// BORDER_RESOURCES order.
		struct BorderBlock
		{
			ShaderBindings::Handle inputTexture, depthTexture, outputTexture;
			ShaderBindings::Latch border;
		};

		// BORDER_CLEAR_RESOURCES order.
		struct ClearBlock
		{
			ShaderBindings::Handle depthTexture, motionTexture;
			ShaderBindings::Latch border;
		};

		/** @brief One build's latch regions, and the motion clear's gate entry. */
		class BorderRun final : public Run
		{
		public:
			BorderRun(LatchRegion<Border::BorderCB> a_constants, LatchRegion<Border::BorderCB> a_clear, GateEntry a_clearGate, FrameAnchors::Texture a_motion) :
				constants(a_constants), clear(a_clear), clearGate(a_clearGate), motion(std::move(a_motion)) {}

			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				// The shader skips pixels past this frame's dynamic size.
				const auto& border = static_cast<Border&>(a_feature);
				a_commit.Write(constants, border.Constants(a_commit.DisplaySize()));
				// The part of the motion vectors the world drew.
				const auto ratios = RenderGraph::Frame::Vars::WorldRatios(RenderGraph::Frame::Revision::Adopted());
				const auto width = static_cast<std::uint32_t>(static_cast<float>(motion.Width()) * ratios.x);
				const auto height = static_cast<std::uint32_t>(static_cast<float>(motion.Height()) * ratios.y);
				if (!width || !height)
					return;
				a_commit.Write(clear, border.Constants({ static_cast<float>(width), static_cast<float>(height) }));
				a_commit.Open(clearGate, (width + 7) >> 3, (height + 7) >> 3);
			}

		private:
			LatchRegion<Border::BorderCB> constants, clear;
			GateEntry clearGate;
			FrameAnchors::Texture motion;
		};

		/** @brief Border::Draw on the graph. Also zeroes the motion vectors under the border. ClearMotionVectorsForFrameGen stays on D3D11. */
		class BorderEffect final : public Effect
		{
		public:
			const char* Update(PostProcessFeature&, std::vector<std::uint64_t>&) override
			{
				depth = SceneDepth();
				motion = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
				if (!depth || !motion)
					return "the main depth or the motion vectors cannot be imported";
				return nullptr;
			}

			void Programs(ProgramSource& a_programs, PostProcessFeature&, std::span<const std::uint64_t>) override
			{
				LoadProgram(a_programs);
				LoadClear(a_programs);
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, PostProcessFeature&, std::span<const std::uint64_t>) override
			{
				const auto& shape = a_builder.GetShape();
				// The output takes kMAIN_COPY's format.
				auto image = a_builder.CreateImage("PostProcessing::Border::Output", shape.mainCopyFormat, D3D11_BIND_UNORDERED_ACCESS);
				const auto constants = a_builder.Latch<Border::BorderCB>();
				// The dispatch covers kMAIN. The shader skips what is past the dynamic size in the constants.
				a_builder.Dispatch({ .name = "draw",
					.program = LoadProgram(a_builder),
					.bindings = { Bind::Srv(a_builder.Current()), Bind::Srv(depth), Bind::Uav(image), Bind::Latch(constants) },
					.groups = { (shape.width + 7) >> 3, (shape.height + 7) >> 3, 1 } });
				a_builder.SetCurrent(image);
				// The motion vectors keep the world's size under an upscaler, so their dispatch covers that size, given each run.
				const auto clear = a_builder.Latch<Border::BorderCB>();
				const auto clearGate = a_builder.Gate();
				a_builder.Dispatch({ .name = "clear-motion",
					.program = LoadClear(a_builder),
					.bindings = { Bind::Srv(depth), Bind::Uav(motion), Bind::Latch(clear) },
					.gate = clearGate });
				if (a_builder.Failed())
					return nullptr;
				return std::make_shared<BorderRun>(constants, clear, clearGate, motion);
			}

		private:
			/** @brief Listed in Programs and built on the programs lane. */
			static std::shared_ptr<const ComputeProgram> LoadProgram(ProgramSource& a_programs)
			{
				return a_programs.Compute("PostProcessing/Border/border.cs.hlsl", ShaderBindings::Words<BorderBlock>());
			}

			static std::shared_ptr<const ComputeProgram> LoadClear(ProgramSource& a_programs)
			{
				return a_programs.Compute("PostProcessing/Border/border_clear_mv.cs.hlsl", ShaderBindings::Words<ClearBlock>());
			}

			// The engine's slots, stable for the session. The build binds them.
			FrameAnchors::Texture depth, motion;
		};
	}

	std::unique_ptr<Effect> MakeBorder() { return std::make_unique<BorderEffect>(); }
}

