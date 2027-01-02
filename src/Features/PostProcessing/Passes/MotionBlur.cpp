
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/MotionBlur.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"

namespace PostChain
{
	namespace
	{
		constexpr DXGI_FORMAT kGridFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr UINT kGrid = MotionBlur::FixedGridSize;
		constexpr std::uint32_t kGridGroups = (kGrid + 7) >> 3;

		D3D11_TEXTURE2D_DESC GridDesc(UINT a_height)
		{
			return CD3D11_TEXTURE2D_DESC(kGridFormat, kGrid, a_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		}

		/** @brief Velocity reductions into a 20 x 20 grid, its neighbour max, then the blur. */
		class MotionBlurEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies&) override
			{
				using namespace RenderGraph::Frame;
				// One texel while the effect is off, so it holds no memory then.
				horizontal = DeclareTexture2D("PostProcessing::MotionBlur::Horizontal", DependsOn(Vars::DisplaySize()), [](const Inputs& a_in) { return GridDesc((std::max)(a_in.Get(Vars::DisplaySize()).height, 1u)); }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient }, ExistsWhen(a_feature.enabled));
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				const auto& shape = a_builder.GetShape();
				// The fixed grids never change size, so they are not declared.
				const auto fixedGrid = [](std::unique_ptr<GraphResources::Texture2D>& a_grid, const char* a_name) {
					if (!a_grid)
						a_grid = std::make_unique<GraphResources::Texture2D>(GridDesc(kGrid), a_name, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
				};
				fixedGrid(vertical, "PostProcessing::MotionBlur::Vertical");
				fixedGrid(neighborMax, "PostProcessing::MotionBlur::NeighborMax");
				a_builder.Register(*horizontal);
				a_builder.Register(*vertical);
				a_builder.Register(*neighborMax);

				const auto input = a_builder.Current();
				auto image = a_builder.CreateImage("PostProcessing::MotionBlur::Output", input.format, D3D11_BIND_UNORDERED_ACCESS);
				const auto reduction = a_builder.Latch<MotionBlur::ReductionPassConstantBuffer>();
				const auto blur = a_builder.Latch<MotionBlur::MotionBlurConstantBuffer>();
				const std::uint32_t width = shape.width;
				const std::uint32_t height = shape.height;

				a_builder.Dispatch({ .name = "horizontal",
					.shader = { "PostProcessing/MotionBlur/motionblur_horizontalpass.cs.hlsl" },
					.bindings = { Bind::Srv(a_inputs.motion), Bind::Uav(*horizontal), Bind::Latch(reduction) },
					.groups = { kGridGroups, (height + 7) >> 3, 1 } });
				a_builder.Dispatch({ .name = "vertical",
					.shader = { "PostProcessing/MotionBlur/motionblur_verticalpass.cs.hlsl" },
					.bindings = { Bind::Srv(*horizontal), Bind::Uav(*vertical) },
					.groups = { kGridGroups, kGridGroups, 1 } });
				a_builder.Dispatch({ .name = "neighbor-max",
					.shader = { "PostProcessing/MotionBlur/motionblur_neighborpass.cs.hlsl" },
					.bindings = { Bind::Srv(*vertical), Bind::Uav(*neighborMax) },
					.groups = { kGridGroups, kGridGroups, 1 } });
				a_builder.Dispatch({ .name = "blur",
					.shader = { "PostProcessing/MotionBlur/motionblur_blurpass.cs.hlsl" },
					.bindings = { Bind::Srv(input), Bind::Srv(a_inputs.motion), Bind::Srv(*neighborMax), Bind::Srv(a_inputs.depth), Bind::Uav(image),
						Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp), Bind::Sampler(ShaderBindings::SamplerPreset::PointClamp), Bind::Latch(blur) },
					.groups = { (width + 7) >> 3, (height + 7) >> 3, 1 } });
				a_builder.SetCurrent(image);
				return MakeRun([reduction, blur, size = float2(static_cast<float>(width), static_cast<float>(height))](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					const auto constants = static_cast<MotionBlur&>(a_feature).Constants(size);
					a_commit.Write(reduction, constants.reduction);
					a_commit.Write(blur, constants.blur);
				});
			}

		private:
			RenderGraph::Frame::DeclaredTexture2D horizontal;
			std::unique_ptr<GraphResources::Texture2D> vertical, neighborMax;
		};
	}

	std::unique_ptr<Effect> MakeMotionBlur() { return std::make_unique<MotionBlurEffect>(); }
}
