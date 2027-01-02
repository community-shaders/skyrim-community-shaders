
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/Vignette.h"

namespace PostChain
{
	namespace
	{
		class VignetteEffect final : public Effect
		{
		public:
			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs&) override
			{
				auto image = a_builder.CreateImage("PostProcessing::Vignette::Output", a_builder.GetShape().mainCopyFormat, D3D11_BIND_RENDER_TARGET);
				const auto constants = a_builder.Latch<Vignette::VignetteCB>();
				a_builder.Draw({ .name = "draw",
					.shader = { "PostProcessing/Vignette/vignette.ps.hlsl" },
					.bindings = { Bind::Srv(a_builder.Current()), Bind::Latch(constants) },
					.target = image });
				a_builder.SetCurrent(image);
				return MakeRun([constants](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					a_commit.Write(constants, static_cast<Vignette&>(a_feature).Constants(a_commit.DisplaySize()));
				});
			}
		};
	}

	std::unique_ptr<Effect> MakeVignette() { return std::make_unique<VignetteEffect>(); }
}
