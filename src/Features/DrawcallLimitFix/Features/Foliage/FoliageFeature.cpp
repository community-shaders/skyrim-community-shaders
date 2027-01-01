#include "Features/DrawcallLimitFix/Features/Foliage/Foliage.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <cmath>
#include <optional>

namespace DCLF::Features::Foliage
{
	namespace
	{
		// Must match FoliageSamplers in Common/DCLFObjects.hlsli.
		struct SamplerTable
		{
			// An engine sampler's index, then from bit 16 that of its twin with the bias. 0 for a sampler the engine has not made.
			std::array<std::uint32_t, GpuTextures::kEngineSamplerCount> twins{};
			float gradientScale = 1.0f;  // the bias the twins leave out
			std::uint32_t padding[3]{};
		};
		static_assert(sizeof(SamplerTable) == 96);

		// Compute has no SampleBias. Some GPUs take the anisotropic samples closer together for a gradient scaled by the bias, but a sampler's own bias
		// acts as SampleBias does on every GPU.
		std::span<const std::byte> Samplers()
		{
			static SamplerTable table;
			// The graph never frees a sampler, so the twins come in steps. The rest of the bias is in the gradients.
			constexpr float kStep = 1.0f / 16.0f;
			const float bias = globals::state->lastSharedData.MipBias;
			const float stepped = std::round(bias / kStep) * kStep;
			static std::optional<float> madeFor;
			auto& textures = GpuTextures::Get();
			if (madeFor != stepped && textures.SamplerBinding(0, 0)) {
				madeFor = stepped;
				for (std::uint32_t i = 0; i < table.twins.size(); ++i) {
					const auto plain = textures.SamplerBinding(i / 5, i % 5);
					table.twins[i] = 0;
					if (!plain)
						continue;
					D3D11_SAMPLER_DESC desc{};
					RenderGraph::Engine::Pipeline::EngineSamplerState(i / 5, i % 5)->GetDesc(&desc);
					desc.MipLODBias += stepped;
					table.twins[i] = plain.index | (ShaderBindings::CreateSamplerFromD3D11(desc).Index() << 16);
				}
			}
			table.gradientScale = std::exp2(bias - stepped);
			return std::as_bytes(std::span(&table, 1));
		}

		void Install(Api::InstallContext& a_context)
		{
			RegisterPasses(a_context);
			a_context.RegisterFrameData({ .name = "foliage samplers", .textureRegister = kSamplersRegister, .stride = 16, .elements = sizeof(SamplerTable) / 16, .contents = &Samplers });
		}
	}

	Api::Feature Feature()
	{
		return { "foliage", &Install };
	}
}
