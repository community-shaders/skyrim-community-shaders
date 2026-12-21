#include "RenderGraph/Native/D3D12Device.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/OrgSwitches.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/PipelineCache.h"
#include "Utils/Switches.h"

#include <rhi.h>
#include <rhi_interop.h>
#include <rhi_shader_abi.h>
#include <rhi_dx12_agility.h>

#if defined(CS_ORG_HAS_D3D12)
#	include "D3D12AgilityVersion.h"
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

		// The D3D12SDKVersion of the D3D12Core.dll the package ships in SKSE/Plugins/CommunityShaders/D3D12 (cmake/RenderGraph.cmake).
		constexpr UINT kShippedSdkVersion = CS_D3D12_AGILITY_VERSION;

		/** @brief The runtime the D3D12 device is made on, chosen once per process (ResolveD3D12Runtime). */
		struct RuntimeChoice
		{
			// The Agility SDK's device factory, or null for the system runtime.
			winrt::com_ptr<::IUnknown> factory;
			// Set when DirectX 12 cannot run here: why, in plain words.
			std::string error;
			// Which runtime and why, for the device's log line (the choice is made before SKSE's log starts).
			std::string description = "the system runtime";
		};

		/** @brief CS_ORG_D3D12_SIMULATE=win10 plays a system runtime without ID3D12Device10, win10-old one without the device factory too. */
		bool SimulatesOldSystemRuntime() { return Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10") || Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10-old"); }
		bool SimulatesNoDeviceFactory() { return Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10-old"); }

		std::filesystem::path ShippedSdkDirectory()
		{
			const auto runtime = Native::RuntimeDirectory();
			return runtime.empty() ? std::filesystem::path("Data/SKSE/Plugins/CommunityShaders/D3D12") : runtime.parent_path() / "D3D12";
		}

		/** @brief Whether the system runtime gives the default adapter's device ID3D12Device10. True when no device can be made to tell. */
		bool SystemHasDevice10(std::string& a_reason)
		{
			if (SimulatesOldSystemRuntime()) {
				a_reason = "the system's D3D12 runtime has no ID3D12Device10 (simulated by CS_ORG_D3D12_SIMULATE)";
				return false;
			}
			using CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
			const HMODULE d3d12 = ::LoadLibraryW(L"d3d12.dll");
			if (!d3d12) {
				a_reason = "the system has no d3d12.dll";
				return false;
			}
			const auto create = reinterpret_cast<CreateDevice>(::GetProcAddress(d3d12, "D3D12CreateDevice"));
			winrt::com_ptr<ID3D12Device> device;
			if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), device.put_void())) || !device) {
				logger::info("[ORG] D3D12: no feature level 12_0 device on the default adapter to check the system runtime with; the device creation decides");
				return true;
			}
			if (!device.try_as<ID3D12Device10>()) {
				a_reason = "the system's D3D12 runtime has no ID3D12Device10 (enhanced barriers)";
				return false;
			}
			return true;
		}

		/** @brief The Agility SDK in a_directory as a device factory, or null with a_reason set. */
		winrt::com_ptr<::IUnknown> LoadFactory(UINT a_version, const std::filesystem::path& a_directory, std::string& a_reason)
		{
			if (SimulatesNoDeviceFactory()) {
				a_reason = fmt::format(
					"the system's D3D12 runtime has no ID3D12SDKConfiguration1 (hr {:#010x}, simulated by CS_ORG_D3D12_SIMULATE), so it "
					"is too old for an Agility SDK in a plugin",
					static_cast<std::uint32_t>(E_NOINTERFACE));
				return nullptr;
			}
			winrt::com_ptr<::IUnknown> factory;
			factory.attach(static_cast<::IUnknown*>(rhi::dx12::LoadAgilityFactory(a_version, a_directory, a_reason)));
			return factory;
		}

		/**
		 * @brief Makes a device on the default adapter through a_factory and checks it has ID3D12Device10, so a factory that loads
		 * but cannot make the device DirectX 12 needs is found before the game commits to DirectX 12.
		 */
		bool FactoryMakesDevice10(::IUnknown* a_factory, std::string& a_reason)
		{
			winrt::com_ptr<ID3D12DeviceFactory> factory;
			if (const HRESULT hr = a_factory->QueryInterface(__uuidof(ID3D12DeviceFactory), factory.put_void()); FAILED(hr)) {
				a_reason = fmt::format("the Agility SDK's factory is not an ID3D12DeviceFactory (hr {:#010x})", static_cast<std::uint32_t>(hr));
				return false;
			}
			winrt::com_ptr<ID3D12Device> device;
			if (const HRESULT hr = factory->CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), device.put_void()); FAILED(hr) || !device) {
				// DXGI_ERROR_ALREADY_EXISTS: another D3D12 device lives on the adapter and the driver cannot run a second, independent one.
				a_reason = fmt::format("the Agility SDK could not make a device on the default adapter (CreateDevice hr {:#010x}{})", static_cast<std::uint32_t>(hr),
					hr == DXGI_ERROR_ALREADY_EXISTS ? ": another D3D12 device exists and the driver has no independent devices" : "");
				return false;
			}
			if (!device.try_as<ID3D12Device10>()) {
				a_reason = "the Agility SDK's device has no ID3D12Device10";
				return false;
			}
			return true;
		}

		/**
		 * @brief Makes the SDK the process's D3D12 runtime, as Windows 10's runtime does by itself at the factory's first device. Other
		 * D3D12 users in the process (Streamline's plugins, a capture tool's hook that makes its own device to find the queue's
		 * functions) then get the same D3D12Core.dll as CS's device. Fails when another runtime's device is alive; CS's device uses the
		 * SDK either way. Returns a note for the log when it failed.
		 */
		std::string ApplyToGlobalState(::IUnknown* a_factory)
		{
			winrt::com_ptr<ID3D12DeviceFactory> factory;
			HRESULT hr = a_factory->QueryInterface(__uuidof(ID3D12DeviceFactory), factory.put_void());
			if (SUCCEEDED(hr))
				hr = factory->ApplyToGlobalState();
			return FAILED(hr) ? fmt::format("; it is not the process's global D3D12 runtime (ApplyToGlobalState hr {:#010x})", static_cast<std::uint32_t>(hr)) : "";
		}

		/**
		 * @brief The system runtime when it has ID3D12Device10, else the shipped Agility SDK. The system runtime goes first: CS needs
		 * nothing the SDK adds beyond enhanced barriers, and the system's D3D12Core.dll is the one other D3D12 users in the process
		 * and tools that hook D3D12 expect, also those that hooked before a plugin could load an SDK (OBS's game capture misses an SDK
		 * made global after it hooked). CS_ORG_D3D12_SDK forces a runtime, for tests: 0 the system's, 1 the shipped SDK, or an
		 * SDK version from CS_ORG_D3D12_SDK_PATH (else the shipped folder).
		 */
		RuntimeChoice Choose()
		{
			RuntimeChoice choice;
			if (Switches::IsSet("CS_ORG_D3D12_SDK")) {
				const auto value = Switches::Value("CS_ORG_D3D12_SDK");
				if (Switches::Off("CS_ORG_D3D12_SDK")) {
					choice.description = "the system runtime (CS_ORG_D3D12_SDK=0)";
					return choice;
				}
				const UINT version = Switches::On("CS_ORG_D3D12_SDK") ? kShippedSdkVersion : static_cast<UINT>(Switches::Number("CS_ORG_D3D12_SDK", 0));
				if (version < 2) {
					choice.error = fmt::format("CS_ORG_D3D12_SDK={} is not 0, 1 or an Agility SDK version number (its D3D12SDKVersion, such as 621)", value);
					return choice;
				}
				const auto directory = Switches::IsSet("CS_ORG_D3D12_SDK_PATH") ? std::filesystem::path(Switches::Value("CS_ORG_D3D12_SDK_PATH")) : ShippedSdkDirectory();
				std::string reason;
				choice.factory = LoadFactory(version, directory, reason);
				if (!choice.factory) {
					choice.error = fmt::format("CS_ORG_D3D12_SDK={} asks for an Agility SDK, but {}", value, reason);
					return choice;
				}
				const auto global = ApplyToGlobalState(choice.factory.get());
				std::error_code error;
				choice.description = fmt::format("the Agility SDK {} from {} (CS_ORG_D3D12_SDK={}){}", version,
					stl::utf16_to_utf8(std::filesystem::absolute(directory, error).wstring()).value_or("?"), value, global);
				return choice;
			}
			std::string systemReason;
			if (SystemHasDevice10(systemReason))
				return choice;
			if (!kShippedSdkVersion) {
				choice.error = systemReason + ", and this build ships no Agility SDK";
				return choice;
			}
			const auto directory = ShippedSdkDirectory();
			std::string reason;
			choice.factory = LoadFactory(kShippedSdkVersion, directory, reason);
			if (choice.factory && !FactoryMakesDevice10(choice.factory.get(), reason))
				choice.factory = nullptr;
			if (!choice.factory) {
				choice.error = fmt::format("{}, and the Agility SDK that Community Shaders ships cannot be used: {}", systemReason, reason);
				return choice;
			}
			const auto global = ApplyToGlobalState(choice.factory.get());
			std::error_code error;
			choice.description = fmt::format("the Agility SDK {} from {}, because {}{}", kShippedSdkVersion,
				stl::utf16_to_utf8(std::filesystem::absolute(directory, error).wstring()).value_or("?"), systemReason, global);
			return choice;
		}

		const RuntimeChoice& Runtime()
		{
			// Never destroyed: releasing the factory at process exit would call into a D3D12Core.dll that may be gone by then.
			static const RuntimeChoice* const choice = new RuntimeChoice(Choose());
			return *choice;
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

		const auto& runtime = Runtime();
		if (!runtime.error.empty())
			return fail(runtime.error);
		const auto& factory = runtime.factory;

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
		InstallOrgSwitches();
		a_device = std::make_shared<rhi::DevicePtr>();
		if (rhi::CreateD3D12Device(ci, *a_device, false) != rhi::Result::Ok || !*a_device)
			return fail(factory ? "rhi::CreateD3D12Device failed with the Agility SDK device factory (see BasicRHI's log lines above)" :
								  "rhi::CreateD3D12Device failed on the system's D3D12 runtime (see BasicRHI's log lines above; CS_ORG_D3D12_SDK=1 loads the shipped Agility SDK)");
		if (!DescribeDevice(a_device->Get()))
			return fail("BasicRHI could not read the device's features");
		// CS_DCLF_CAPTURE dumps DCLF passes, which needs every view, sampler and pipeline recorded from the start.
		if (Switches::IsSet("CS_DCLF_CAPTURE"))
			rhi::dx12::EnableCaptureTables(a_device->Get());
		logger::info("[ORG] D3D12 device created: debug layer {}, DRED {}, {} frames in flight, on {}", a_options.debug ? "on" : "off",
			a_options.debug || a_options.crashMarkers ? "on" : "off", a_options.framesInFlight, runtime.description);
		a_reason.clear();
		return true;
#endif
	}

	bool ResolveD3D12Runtime(std::string& a_reason, bool& a_agility)
	{
		a_reason.clear();
		a_agility = false;
#if !defined(CS_ORG_HAS_D3D12)
		return true;
#else
		const auto& runtime = Runtime();
		a_reason = runtime.error;
		a_agility = runtime.factory != nullptr;
		return runtime.error.empty();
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

