
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/Camera.h"
#include "RenderGraph/ShaderBindings.h"

namespace PostChain
{
	namespace
	{
		class CameraEffect final : public Effect
		{
		public:
			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs&) override
			{
				const auto format = a_builder.GetShape().mainCopyFormat;
				auto lens = a_builder.CreateImage("PostProcessing::Camera::Lens", format, D3D11_BIND_RENDER_TARGET);
				auto image = a_builder.CreateImage("PostProcessing::Camera::Output", format, D3D11_BIND_RENDER_TARGET);
				const auto constants = a_builder.Latch<Camera::CameraCB>();
				const auto colorSampler = Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
				a_builder.Draw({ .name = "lens",
					.shader = { "PostProcessing/Camera/camera.ps.hlsl" },
					.bindings = { Bind::Shared(), Bind::Srv(a_builder.Current()), colorSampler, Bind::Latch(constants) },
					.target = lens });
				a_builder.Draw({ .name = "finish",
					.shader = { "PostProcessing/Camera/camera_finish.ps.hlsl" },
					.bindings = { Bind::Shared(), Bind::Srv(lens), colorSampler, Bind::Latch(constants) },
					.target = image });
				a_builder.SetCurrent(image);
				return MakeRun([constants](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					a_commit.Write(constants, static_cast<Camera&>(a_feature).Constants(a_commit.DisplaySize()));
				});
			}
		};
	}

	std::unique_ptr<Effect> MakeCamera() { return std::make_unique<CameraEffect>(); }
}
