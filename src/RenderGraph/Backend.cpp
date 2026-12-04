#include "RenderGraph/Backend.h"

#include "RenderGraph/Mode.h"

#include <atomic>

namespace RenderGraph::Backend
{
	namespace
	{
		std::atomic<rhi::Backend> s_active{ rhi::Backend::Vulkan };
		std::atomic<bool> s_d3d12StartInstance{ false };
	}

	rhi::Backend Requested()
	{
		return Mode::NativeD3D12() ? rhi::Backend::D3D12 : rhi::Backend::Vulkan;
	}

	const char* Name(rhi::Backend a_backend)
	{
		return a_backend == rhi::Backend::D3D12 ? "D3D12" : "Vulkan";
	}

	void SetActive(rhi::Backend a_backend)
	{
		s_active.store(a_backend, std::memory_order_release);
		logger::info("[ORG] Render graph backend: {}", Name(a_backend));
	}

	rhi::Backend Active()
	{
		return s_active.load(std::memory_order_acquire);
	}

	void SetD3D12StartInstance(bool a_supported)
	{
		s_d3d12StartInstance.store(a_supported, std::memory_order_release);
		logger::info("[ORG] D3D12 first instance: {}", a_supported ? "SV_StartInstanceLocation (Shader Model 6.8)" :
		                                                             "root constant per draw (the device lacks Shader Model 6.8 or extended command info)");
	}

	bool D3D12InstanceWord()
	{
		return IsD3D12() && !s_d3d12StartInstance.load(std::memory_order_acquire);
	}

	bool D3D12Built()
	{
#if defined(CS_ORG_HAS_D3D12)
		return true;
#else
		return false;
#endif
	}
}

