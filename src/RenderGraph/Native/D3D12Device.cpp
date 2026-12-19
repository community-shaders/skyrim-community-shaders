#include "RenderGraph/Native/D3D12Device.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/PipelineCache.h"
#include "Utils/Switches.h"

#include <rhi.h>
#include <rhi_interop.h>
#include <rhi_shader_abi.h>
#include <rhi_dx12_agility.h>

#if defined(CS_ORG_HAS_D3D12)
#	include <d3d12.h>
#	include <winrt/base.h>
#endif

#include <filesystem>

namespace RenderGraph::Engine
{
#if defined(CS_ORG_HAS_D3D12)
	namespace
	{
		// D3D12 refuses a shader-visible heap above 1,000,000 descriptors. Buffer view ref pairs take slots of the same heap.
		constexpr std::uint32_t kResourceDescriptors = 1'000'000;
		constexpr std::uint32_t kSamplerDescriptors = 2048;

		/** @brief Null means the system runtime. a_reason is set when the SDK was asked for and failed, which is an error, not a fallback. */
		winrt::com_ptr<::IUnknown> AgilityFactory(std::string& a_reason)
		{
			if (!Switches::IsSet("CS_ORG_D3D12_SDK"))
				return nullptr;
			const auto version = static_cast<UINT>(Switches::Number("CS_ORG_D3D12_SDK", 0));
			if (!version) {
				a_reason = fmt::format("CS_ORG_D3D12_SDK={} is not an Agility SDK version number (its D3D12SDKVersion, such as 618)",
					Switches::Value("CS_ORG_D3D12_SDK"));
				return nullptr;
			}
			const std::filesystem::path directory = Switches::IsSet("CS_ORG_D3D12_SDK_PATH") ? std::filesystem::path(Switches::Value("CS_ORG_D3D12_SDK_PATH")) :
			                                                                                   std::filesystem::path("Data/SKSE/Plugins/CommunityShaders/D3D12");
			std::string reason;
			winrt::com_ptr<::IUnknown> factory;
			factory.attach(static_cast<::IUnknown*>(rhi::dx12::LoadAgilityFactory(version, directory, reason)));
			if (!factory) {
				a_reason = fmt::format("CS_ORG_D3D12_SDK={} asks for an Agility SDK, but {}", version, reason);
				return nullptr;
			}
			std::error_code error;
			logger::info("[ORG] D3D12: Agility SDK {} from {}", version, std::filesystem::absolute(directory, error).string());
			return factory;
		}

		const char* ShaderModelName(::ShaderModel a_model)
		{
			switch (a_model) {
			case ::ShaderModel::SM_6_0:
				return "6.0";
			case ::ShaderModel::SM_6_1:
				return "6.1";
			case ::ShaderModel::SM_6_2:
				return "6.2";
			case ::ShaderModel::SM_6_3:
				return "6.3";
			case ::ShaderModel::SM_6_4:
				return "6.4";
			case ::ShaderModel::SM_6_5:
				return "6.5";
			case ::ShaderModel::SM_6_6:
				return "6.6";
			case ::ShaderModel::SM_6_7:
				return "6.7";
			case ::ShaderModel::SM_6_8:
				return "6.8";
			case ::ShaderModel::SM_6_9:
				return "6.9";
			case ::ShaderModel::SM_6_10:
				return "6.10";
			default:
				return "unknown";
			}
		}

		/**
		 * @brief Logs the device and finds out whether vertex stages may read the draw's first instance. What the device must have is
		 * RenderGraph::RequireDeviceFeatures' check.
		 */
		bool DescribeDevice(rhi::Device& a_device)
		{
			::AdapterFeatureInfo adapter{};
			::ShaderFeatureInfo shader{};
			::EnhancedBarriersFeatureInfo barriers{};
			adapter.header.pNext = &shader.header;
			shader.header.pNext = &barriers.header;
			if (a_device.QueryFeatureInfo(&adapter.header) != rhi::Result::Ok)
				return false;
			logger::info("[ORG] D3D12 device: {} (vendor {:#06x}, device {:#06x}), {} MiB video memory, Shader Model {}, binding tier 3 {}, "
						 "enhanced barriers {}, shader-visible heaps of {} resources and {} samplers",
				adapter.name, adapter.vendorId, adapter.deviceId, adapter.dedicatedVideoMemory >> 20, ShaderModelName(shader.maxShaderModel),
				shader.unboundedDescriptorTables ? "yes" : "no", barriers.enhancedBarriers ? "yes" : "no", shader.maxShaderVisibleResourceDescriptors,
				shader.maxShaderVisibleSamplerDescriptors);
			// Vertex stages read the draw's first instance (SV_StartInstanceLocation), so DCLF's indirect draws need no root constant for it.
			// That needs the extended command info cap, not only Shader Model 6.8: a GTX 980 Ti has 6.8 without it, and every
			// pipeline whose vertex stage reads it fails to create there.
			bool startInstance = false;
			if (shader.maxShaderModel >= ::ShaderModel::SM_6_8) {
				rhi::D3D12DeviceInfo native{};
				D3D12_FEATURE_DATA_D3D12_OPTIONS21 options21{};
				startInstance = rhi::QueryNativeDevice(a_device, rhi::RHI_IID_D3D12_DEVICE, &native, sizeof(native)) && native.device &&
				                SUCCEEDED(static_cast<ID3D12Device*>(native.device)->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &options21, sizeof(options21))) &&
				                options21.ExtendedCommandInfoSupported;
			}
			::RenderGraph::Backend::SetD3D12StartInstance(startInstance);
			return true;
		}
	}
#endif

	bool CreateD3D12Device(const D3D12DeviceOptions& a_options, std::shared_ptr<rhi::DevicePtr>& a_device, std::string& a_reason)
	{
		a_device.reset();
#if !defined(CS_ORG_HAS_D3D12)
		(void)a_options;
		a_reason = "this build has no D3D12 backend (built with CS_ORG_D3D12=OFF)";
		return false;
#else
		auto fail = [&](std::string a_why) {
			a_device.reset();
			a_reason = "D3D12 device: " + std::move(a_why);
			logger::error("[ORG] {}", a_reason);
			return false;
		};

		std::string agilityError;
		const auto factory = AgilityFactory(agilityError);
		if (!agilityError.empty())
			return fail(std::move(agilityError));

		rhi::DeviceCreateInfo ci{};
		ci.backend = rhi::Backend::D3D12;
		ci.framesInFlight = a_options.framesInFlight;
		ci.descriptorHeapCapacities.preferredResources = kResourceDescriptors;
		ci.descriptorHeapCapacities.minResources = kResourceDescriptors;
		ci.descriptorHeapCapacities.preferredSamplers = kSamplerDescriptors;
		ci.descriptorHeapCapacities.minSamplers = kSamplerDescriptors;
		ci.enableDebug = a_options.debug;
		ci.enableCrashMarkers = a_options.crashMarkers;
		ci.enableDebugLabels = a_options.debugLabels;
		ci.d3d12DeviceFactory = factory.get();
		ci.streamlineHost = static_cast<const rhi::DeviceCreateInfo::StreamlineHost*>(a_options.streamlineHost);
		const auto pipelineCache = PipelineCache::PathFor(rhi::Backend::D3D12);
		ci.pipelineCachePath = pipelineCache.empty() ? nullptr : pipelineCache.c_str();
		if (a_options.adapterLuid) {
			ci.adapterLuid = a_options.adapterLuid;
			ci.requireAdapterLuid = true;
		}

		// With a Streamline host the device goes through Streamline's manual hooking, on CS's own slInit.
		a_device = std::make_shared<rhi::DevicePtr>();
		if (rhi::CreateD3D12Device(ci, *a_device, false) != rhi::Result::Ok || !*a_device)
			return fail(factory ? "rhi::CreateD3D12Device failed with the Agility SDK device factory (see BasicRHI's log lines above)" :
			                      "rhi::CreateD3D12Device failed on the system's D3D12 runtime (see BasicRHI's log lines above; CS_ORG_D3D12_SDK loads an Agility SDK)");
		if (!DescribeDevice(a_device->Get()))
			return fail("BasicRHI could not read the device's features");
		// CS_DCLF_CAPTURE dumps DCLF passes, which needs every view, sampler and pipeline recorded from the start.
		if (Switches::IsSet("CS_DCLF_CAPTURE"))
			rhi::dx12::EnableCaptureTables(a_device->Get());
		logger::info("[ORG] D3D12 device created: debug layer {}, DRED {}, {} frames in flight, {} runtime", a_options.debug ? "on" : "off",
			a_options.debug || a_options.crashMarkers ? "on" : "off", a_options.framesInFlight, factory ? "Agility SDK" : "system");
		a_reason.clear();
		return true;
#endif
	}

	bool SystemD3D12RuntimeSupported(std::string& a_reason)
	{
		a_reason.clear();
#if !defined(CS_ORG_HAS_D3D12)
		return true;
#else
		using CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
		const HMODULE d3d12 = ::LoadLibraryW(L"d3d12.dll");
		if (!d3d12) {
			a_reason = "the system has no d3d12.dll";
			return false;
		}
		const auto create = reinterpret_cast<CreateDevice>(::GetProcAddress(d3d12, "D3D12CreateDevice"));
		winrt::com_ptr<ID3D12Device> device;
		if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), device.put_void())) || !device) {
			logger::info("[ORG] D3D12: no feature level 12_0 device on the default adapter to check the runtime with; the device creation decides");
			return true;
		}
		if (const auto device10 = device.try_as<ID3D12Device10>(); !device10) {
			a_reason = "the system's D3D12 runtime has no ID3D12Device10 (enhanced barriers): Windows 10's runtime is too old, Windows 11 has it";
			return false;
		}
		return true;
#endif
	}

	bool ConfigureSwapchain(rhi::Swapchain& a_swapchain, const D3D12PresentOptions& a_options)
	{
		bool ok = true;
		const auto wanted = a_options.hdr ? rhi::SwapchainColorSpace::Hdr10St2084 : rhi::SwapchainColorSpace::SrgbNonlinear;
		if (a_options.hdr && !a_swapchain.IsColorSpaceSupported(wanted)) {
			logger::warn("[ORG] HDR is on, but the display path does not take HDR10 (ST.2084, Rec. 2020). Presenting SDR.");
			ok = false;
		} else if (a_swapchain.SetColorSpace(wanted) != rhi::Result::Ok) {
			logger::error("[ORG] The swap chain refused the {} colour space", a_options.hdr ? "HDR10" : "SDR");
			ok = false;
		}
		if (a_options.maximumFrameLatency && a_swapchain.SetMaximumFrameLatency(a_options.maximumFrameLatency) != rhi::Result::Ok) {
			logger::error("[ORG] The swap chain refused a frame latency of {}", a_options.maximumFrameLatency);
			ok = false;
		}
		logger::info("[ORG] {} swap chain: {}, frame latency {}{}", Backend::Name(Backend::Active()), a_options.hdr && ok ? "HDR10" : "SDR",
			a_options.maximumFrameLatency, a_swapchain.FrameLatencyWaitableObject() ? " (waitable object)" : "");
		return ok;
	}
}

