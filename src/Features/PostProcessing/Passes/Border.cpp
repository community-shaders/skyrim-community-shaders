
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/Border.h"
#include "Features/Upscaling.h"
#include "Globals.h"

namespace PostChain
{
	namespace
	{
		/** @brief The border draw. It also zeroes the motion vectors under the border, for frame generation. */
		class BorderEffect final : public Effect
		{
		public:
			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				const auto& shape = a_builder.GetShape();
				auto image = a_builder.CreateImage("PostProcessing::Border::Output", shape.mainCopyFormat, D3D11_BIND_UNORDERED_ACCESS);
				const auto constants = a_builder.Latch<Border::BorderCB>();
				a_builder.Dispatch({ .name = "draw",
					.shader = { "PostProcessing/Border/border.cs.hlsl" },
					.bindings = { Bind::Srv(a_builder.Current()), Bind::Srv(a_inputs.depth), Bind::Uav(image), Bind::Latch(constants) },
					.groups = { (shape.width + 7) >> 3, (shape.height + 7) >> 3, 1 } });
				a_builder.SetCurrent(image);
				// The motion vectors keep the world's size under an upscaler, so their dispatch covers that size, given each run.
				const auto clear = a_builder.Latch<Border::BorderCB>();
				const auto clearGate = a_builder.Gate();
				a_builder.Dispatch({ .name = "clear-motion",
					.shader = { "PostProcessing/Border/border_clear_mv.cs.hlsl" },
					.bindings = { Bind::Srv(a_inputs.depth), Bind::Uav(a_inputs.motion), Bind::Latch(clear) },
					.gate = clearGate });
				return MakeRun([constants, clear, clearGate, motion = a_inputs.motion](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					// The shader skips pixels past the display size.
					const auto& border = static_cast<Border&>(a_feature);
					a_commit.Write(constants, border.Constants(a_commit.DisplaySize()));
					if (!globals::features::upscaling.IsFrameGenerationActive())
						return;
					const auto width = motion.Width(), height = motion.Height();
					if (!width || !height)
						return;
					a_commit.Write(clear, border.Constants({ static_cast<float>(width), static_cast<float>(height) }));
					a_commit.Open(clearGate, (width + 7) >> 3, (height + 7) >> 3);
				});
			}
		};
	}

	std::unique_ptr<Effect> MakeBorder() { return std::make_unique<BorderEffect>(); }
}
