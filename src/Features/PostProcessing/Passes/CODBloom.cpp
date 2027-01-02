
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/CODBloom.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/D3D.h"

#include <format>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/CODBloom/bloom.ps.hlsl";
		constexpr std::uint32_t kMips = static_cast<std::uint32_t>(CODBloom::s_BloomMips);

		/**
		* @brief Threshold into mip 0, downsamples, then upsamples back to mip 1 by blending. A kept recording would freeze a blend factor, so
		* the shader returns CurrentMipMult in alpha and the blend scales by it. The pass count follows the used mips, so a scene layer that
		* blends the factors builds nothing unless the count changes.
		*/
		class CODBloomEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				usedMips = RenderGraph::Frame::DeriveFromSetting<std::array<float, CODBloom::s_BloomMips - 1>>("PostProcessing.CODBloom.usedMips",
					static_cast<CODBloom&>(a_feature).settings.MipBlendFactor,
					[](const std::array<float, CODBloom::s_BloomMips - 1>& a_factors) { return static_cast<std::uint32_t>(CODBloom::UsedMipsFor(a_factors)); });
				a_dependencies.push_back(RenderGraph::Frame::DependencyOf(usedMips));
			}

			void Key(const RenderGraph::Frame::Inputs& a_values, const PostProcessFeature&, std::vector<std::uint64_t>& a_key) override
			{
				a_key.push_back(a_values.Get(usedMips));
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				// Key's one word. Zero before the variable has a value (no graph) builds every mip.
				const auto keyMips = a_inputs.key.empty() ? 0u : static_cast<std::uint32_t>(a_inputs.key[0]);
				// A minimized window shrinks kMAIN_COPY below kMips levels.
				const auto& shape = a_builder.GetShape();
				const auto chainMips = Util::MipChainLength(shape.width, shape.height, kMips);
				if (chainMips < 2) {
					a_builder.Fail("its target is too small for a mip chain");
					return nullptr;
				}
				const int mips = static_cast<int>(std::min(keyMips >= 2 && keyMips <= kMips ? keyMips : kMips, chainMips));

				const auto format = shape.mainCopyFormat;
				auto image = a_builder.CreateMipChain("PostProcessing::CODBloom::Bloom", format, D3D11_BIND_RENDER_TARGET, chainMips);

				// [0] is the threshold's, [i] the upsample into mip i.
				std::array<LatchRegion<CODBloom::BloomCB>, kMips> constants{};
				const auto linear = Bind::Sampler(ShaderBindings::SamplerPreset::LinearBorder);
				constants[0] = a_builder.Latch<CODBloom::BloomCB>();
				a_builder.Draw({ .name = "threshold",
					.shader = { kShader, L"PS_Threshold" },
					.bindings = { Bind::Shared(), Bind::Srv(a_builder.Current()), Bind::Unused(), linear, Bind::Latch(constants[0]) },
					.target = image.Mip(0) });

				// The downsamples read no constants and take the threshold's region.
				for (int i = 0; i < mips - 1; ++i) {
					const auto mip = static_cast<std::uint32_t>(i);
					a_builder.Draw({ .name = std::format("downsample-{}", mip + 1),
						.shader = { kShader, L"PS_Downsample", i == 0 ? Defines{ { "FIRST_MIP", "" } } : Defines{} },
						.bindings = { Bind::Shared(), Bind::Unused(), Bind::Srv(image.Mip(mip)), linear, Bind::Latch(constants[0]) },
						.target = image.Mip(mip + 1) });
				}

				for (int i = mips - 2; i >= 1; --i) {
					const auto mip = static_cast<std::uint32_t>(i);
					constants[mip] = a_builder.Latch<CODBloom::BloomCB>();
					a_builder.Draw({ .name = std::format("upsample-{}", mip),
						.shader = { kShader, L"PS_Upsample" },
						.blend = { .enable = true,
							.srcColor = rhi::BlendFactor::One,
							.dstColor = rhi::BlendFactor::SrcAlpha,
							.colorOp = rhi::BlendOp::Add,
							.srcAlpha = rhi::BlendFactor::One,
							.dstAlpha = rhi::BlendFactor::Zero,
							.alphaOp = rhi::BlendOp::Add,
							.writeMask = static_cast<rhi::ColorWriteEnable>(rhi::ColorWriteEnable::R | rhi::ColorWriteEnable::G | rhi::ColorWriteEnable::B) },
						.bindings = { Bind::Shared(), Bind::Unused(), Bind::Srv(image.Mip(mip + 1)), linear, Bind::Latch(constants[mip]) },
						.target = image.Mip(mip) });
				}

				a_builder.Publish(Published::kBloomOutput, image.Mip(1));
				return MakeRun([constants, mips](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					const auto& bloom = static_cast<CODBloom&>(a_feature);
					a_commit.Write(constants[0], bloom.Constants(0, mips));
					for (int i = mips - 2; i >= 1; --i)
						a_commit.Write(constants[static_cast<std::size_t>(i)], bloom.Constants(i, mips));
				});
			}

		private:
			RenderGraph::Frame::Vars::Var<std::uint32_t> usedMips;
		};
	}

	std::unique_ptr<Effect> MakeCODBloom() { return std::make_unique<CODBloomEffect>(); }
}
