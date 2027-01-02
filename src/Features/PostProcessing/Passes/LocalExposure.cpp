
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/LocalExposure.h"
#include "Globals.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"

#include <algorithm>
#include <format>
#include <optional>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/LocalExposure/localexposure.cs.hlsl";
		constexpr DXGI_FORMAT kLuminanceFormat = DXGI_FORMAT_R16_FLOAT;
		constexpr DXGI_FORMAT kGridFormat = DXGI_FORMAT_R32G32_FLOAT;

		std::uint32_t Groups8(std::uint32_t a_size) { return (a_size + 7) >> 3; }

		/** @brief Rounded up, where the level's texture is rounded down. */
		std::uint32_t DispatchSize(std::uint32_t a_size, std::uint32_t a_mip) { return (std::max)(1u, (a_size + ((1u << a_mip) - 1u)) >> a_mip); }

		struct Sizes
		{
			UINT width, height, blurMip, blurWidth, blurHeight, gridWidth, gridHeight;

			Sizes(UINT a_width, UINT a_height) :
				width((std::max)(1u, a_width)), height((std::max)(1u, a_height))
			{
				// Each level halves, rounded down, as mips do.
				blurMip = LocalExposure::BlurMip(LocalExposure::MipCount(width, height));
				blurWidth = (std::max)(1u, width >> blurMip);
				blurHeight = (std::max)(1u, height >> blurMip);
				gridWidth = (width + LocalExposure::s_GridTileSize - 1) / LocalExposure::s_GridTileSize;
				gridHeight = (height + LocalExposure::s_GridTileSize - 1) / LocalExposure::s_GridTileSize;
			}
		};

		/** @brief Each pyramid level is its own transient texture, so every pass reads and writes whole textures. */
		class LocalExposureEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies&) override
			{
				using namespace RenderGraph::Frame;
				// One texel while the effect is off. The chain's size is the display's.
				grid = DeclareTexture3D("PostProcessing::LocalExposure::LuminanceGrid", DependsOn(Vars::DisplaySize()), [](const Inputs& a_in) {
						const auto display = a_in.Get(Vars::DisplaySize());
						const Sizes sizes(display.width, display.height);
						return CD3D11_TEXTURE3D_DESC(kGridFormat, sizes.gridWidth, sizes.gridHeight, LocalExposure::s_GridDepth, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS); }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent }, ExistsWhen(a_feature.enabled));
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs&) override
			{
				const auto shape = a_builder.GetShape();
				if (!mirrorSampler)
					mirrorSampler = ShaderBindings::CreateSampler(rhi::SamplerDesc{ .addressU = rhi::AddressMode::Mirror, .addressV = rhi::AddressMode::Mirror });
				const Sizes sizes(shape.width, shape.height);
				std::vector<Image> levels;
				for (UINT mip = 0; mip <= sizes.blurMip; ++mip)
					levels.push_back(a_builder.CreateImage(std::format("PostProcessing::LocalExposure::LogLuminance{}", mip), kLuminanceFormat,
						D3D11_BIND_UNORDERED_ACCESS, (std::max)(sizes.width >> mip, 1u), (std::max)(sizes.height >> mip, 1u)));
				const auto blurTemp = a_builder.CreateImage("PostProcessing::LocalExposure::BlurTemp", kLuminanceFormat, D3D11_BIND_UNORDERED_ACCESS,
					sizes.blurWidth, sizes.blurHeight);
				const auto blurred = a_builder.CreateImage("PostProcessing::LocalExposure::BlurredLuminance", kLuminanceFormat, D3D11_BIND_UNORDERED_ACCESS,
					sizes.blurWidth, sizes.blurHeight);
				a_builder.Register(*grid);

				const auto constants = a_builder.ConstantLatch<LocalExposure::LocalExposureCB>();
				const auto linear = Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
				const auto mirror = Bind::Handle(mirrorSampler.Index());
				// Every entry takes the whole list, and each reads only its own.
				auto bindings = [&](Bind a_color, Bind a_logLuminance, Bind a_output, Bind a_grid) {
					return std::vector<Bind>{ Bind::Shared(), std::move(a_color), std::move(a_logLuminance), Bind::Unused(), Bind::Unused(), linear, mirror,
						std::move(a_output), std::move(a_grid), Bind::Latch(constants) };
				};

				a_builder.Dispatch({ .name = "setup",
					.shader = { kShader, L"CSSetupLogLuminance" },
					.bindings = bindings(Bind::Srv(a_builder.Current()), Bind::Unused(), Bind::Uav(levels[0]), Bind::Unused()),
					.groups = { Groups8(sizes.width), Groups8(sizes.height), 1 } });
				for (std::uint32_t mip = 1; mip <= sizes.blurMip; ++mip) {
					a_builder.Dispatch({ .name = std::format("pyramid{}", mip),
						.shader = { kShader, L"CSDownsampleLogLuminance" },
						.bindings = bindings(Bind::Unused(), Bind::Srv(levels[mip - 1]), Bind::Uav(levels[mip]), Bind::Unused()),
						.groups = { Groups8(DispatchSize(sizes.width, mip)), Groups8(DispatchSize(sizes.height, mip)), 1 } });
				}
				a_builder.Dispatch({ .name = "blur-horizontal",
					.shader = { kShader, L"CSBlurHorizontal" },
					.bindings = bindings(Bind::Unused(), Bind::Srv(levels[sizes.blurMip]), Bind::Uav(blurTemp), Bind::Unused()),
					.groups = { Groups8(sizes.blurWidth), Groups8(sizes.blurHeight), 1 } });
				a_builder.Dispatch({ .name = "blur-vertical",
					.shader = { kShader, L"CSBlurVertical" },
					.bindings = bindings(Bind::Unused(), Bind::Srv(blurTemp), Bind::Uav(blurred), Bind::Unused()),
					.groups = { Groups8(sizes.blurWidth), Groups8(sizes.blurHeight), 1 } });
				a_builder.Dispatch({ .name = "grid",
					.shader = { kShader, L"CSBuildLuminanceGrid" },
					.bindings = bindings(Bind::Unused(), Bind::Srv(levels[0]), Bind::Unused(), Bind::Uav(*grid)),
					.groups = { sizes.gridWidth, sizes.gridHeight, 1 } });

				a_builder.Publish(Published::kLogLuminance, levels[0]);
				a_builder.Publish(Published::kLuminanceGrid, ImageOf(*grid, kGridFormat));
				a_builder.Publish(Published::kBlurredLuminance, blurred);
				a_builder.PublishLatch(Published::kLocalExposureConstants, constants);
				return MakeRun([constants, sizes](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					a_commit.Write(constants, static_cast<LocalExposure&>(a_feature).Constants(sizes.width, sizes.height, sizes.blurWidth, sizes.blurHeight));
				});
			}

		private:
			RenderGraph::Frame::DeclaredTexture3D grid;
			org::OwnedDescriptorBinding mirrorSampler;
		};
	}

	std::unique_ptr<Effect> MakeLocalExposure() { return std::make_unique<LocalExposureEffect>(); }
}
