#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace rhi
{
	class DevicePtr;
	class Swapchain;
}

namespace RenderGraph::Engine
{
	struct D3D12DeviceOptions
	{
		// The debug layer, and DRED. Slow.
		bool debug = false;
		// DRED breadcrumbs and page-fault reports, logged on device removal.
		bool crashMarkers = false;
		// Debug labels also go to AMD's driver extension, where RGP reads pass names.
		bool debugLabels = false;
		std::uint32_t framesInFlight = 3;
		// 0 lets BasicRHI choose.
		std::uint64_t adapterLuid = 0;
		// Streamline initialized by CS for this device, or null.
		const void* streamlineHost = nullptr;
	};

	/** @brief Creates the render graph's D3D12 device on ResolveD3D12Runtime's runtime. It needs Shader Model 6.6, resource binding tier 3
	*  and enhanced barriers. False with a_reason set on failure. */
	bool CreateD3D12Device(const D3D12DeviceOptions& a_options, std::shared_ptr<rhi::DevicePtr>& a_device, std::string& a_reason);

	/**
	* @brief Chooses the D3D12 runtime, once per process: the system's when it has enhanced barriers (Windows 10 and Windows 11 22H2 lack
	* them), else the Agility SDK shipped in SKSE/Plugins/CommunityShaders/D3D12. Only an executable can export D3D12SDKVersion, so that one
	* is loaded through the system runtime's device factory (Windows 10 22H2 with its 2023 updates, or Windows 11). CS_ORG_D3D12_SDK forces
	* one. a_agility tells which; false with a_reason set when DirectX 12 cannot run here.
	*/
	bool ResolveD3D12Runtime(std::string& a_reason, bool& a_agility);
}
