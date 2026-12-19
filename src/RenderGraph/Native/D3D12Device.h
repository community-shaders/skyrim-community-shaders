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
		// Also turns DRED on. Slow, for development runs.
		bool debug = false;
		// DRED breadcrumbs and page-fault reports, logged on device removal.
		bool crashMarkers = false;
		// Debug labels also go to AMD's driver extension, where RGP reads pass names.
		bool debugLabels = false;
		std::uint32_t framesInFlight = 3;
		// The adapter's LUID as one 64-bit pattern. 0 lets BasicRHI choose.
		std::uint64_t adapterLuid = 0;
		// Streamline initialized by CS for this device, or null.
		const void* streamlineHost = nullptr;
	};

	/**
	* @brief Creates the render graph's D3D12 device through BasicRHI, for CS_ORG_NATIVE_BACKEND=d3d12, on the runtime
	* ResolveD3D12Runtime chooses.
	* The device needs Shader Model 6.6, resource binding tier 3 and enhanced barriers.
	* @return False with a_reason set when the device could not be made.
	*/
	bool CreateD3D12Device(const D3D12DeviceOptions& a_options, std::shared_ptr<rhi::DevicePtr>& a_device, std::string& a_reason);

	/**
	* @brief Chooses, once per process, the D3D12 runtime the device is made on. BasicRHI's D3D12 backend needs ID3D12Device10
	* (enhanced barriers), which Windows 10's runtime lacks, and only an executable can export D3D12SDKVersion. So the system
	* runtime is used when it has ID3D12Device10, else the Agility SDK shipped in SKSE/Plugins/CommunityShaders/D3D12, loaded
	* through the system runtime's device factory (independent devices: Windows 10 22H2 with its 2023 updates, or Windows 11).
	* CS_ORG_D3D12_SDK forces one, for tests. Makes and drops a device on the default adapter to check.
	* @param a_agility Set when the device will come from the Agility SDK.
	* @return False with a_reason set when DirectX 12 cannot run here.
	*/
	bool ResolveD3D12Runtime(std::string& a_reason, bool& a_agility);

	struct D3D12PresentOptions
	{
		// HDR10 output in the ST.2084 PQ colour space with Rec. 2020 primaries.
		bool hdr = false;
		// The frame paces on the waitable object.
		std::uint32_t maximumFrameLatency = 2;
	};

	/**
	* @brief Also correct on Vulkan, through the same BasicRHI calls. HDR the display cannot take is logged and left off.
	* @return False when a setting was refused.
	*/
	bool ConfigureSwapchain(rhi::Swapchain& a_swapchain, const D3D12PresentOptions& a_options);
}
