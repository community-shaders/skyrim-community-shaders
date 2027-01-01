
#include "RenderGraph/ShaderBindings.h"

#include "EnginePorts/Pipeline/StateConversion.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/Host/HostDescriptors.h>
#include <Render/LatchBlock.h>

#include <exception>
#include <memory>

namespace ShaderBindings
{
	namespace
	{
		const org::services::host::HostDescriptors& Descriptors()
		{
			static const org::services::host::HostDescriptors s_descriptors(RenderGraph::MakeHostHooks(), [] { return RenderGraphRuntime::Get().DeviceOwner(); });
			return s_descriptors;
		}
	}

	org::OwnedDescriptorBinding TryCreateSampler(const rhi::SamplerDesc& a_desc, std::string& a_why) { return Descriptors().TrySampler(a_desc, a_why); }

	org::OwnedDescriptorBinding CreateSampler(const rhi::SamplerDesc& a_desc) { return Descriptors().Sampler(a_desc); }

	org::OwnedDescriptorBinding CreateSamplerFromD3D11(const D3D11_SAMPLER_DESC& a_desc)
	{
		return CreateSampler(RenderGraph::Engine::Pipeline::SamplerFromD3D11(a_desc));
	}

	org::OwnedDescriptorBinding CreateShaderResourceView(rhi::Resource a_resource, std::shared_ptr<const void> a_owner, const rhi::SrvDesc& a_desc)
	{
		return Descriptors().ShaderResourceView(a_resource, std::move(a_owner), a_desc);
	}
}

namespace RenderGraph
{
	std::shared_ptr<org::LatchBlock> MakeLatch(std::string a_name, std::uint32_t a_bytes)
	{
		try {
			return org::LatchBlock::Create(std::move(a_name), a_bytes);
		} catch (const std::exception& e) {
			Fatal("latch block", e.what());
		}
	}
}
