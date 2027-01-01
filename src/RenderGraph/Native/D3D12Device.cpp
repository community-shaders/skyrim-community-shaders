#include "RenderGraph/Native/D3D12Device.h"
#include "Aftermath.h"

#include "Compat/ReShade.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/GraphSwitches.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/PipelineCache.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"

#include <rhi.h>
#include <rhi_dx12_agility.h>
#include <rhi_interop.h>
#include <rhi_shader_abi.h>

#if defined(CS_ORG_HAS_D3D12)
#	include <d3d12.h>
#	include <directx12-agility/version.h>
#	include <dxgi.h>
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

		// The D3D12SDKVersion of the D3D12Core.dll the package ships in SKSE/Plugins/CommunityShaders/D3D12 (cmake/ports/directx12-agility).
		constexpr UINT kShippedSdkVersion = D3D12_AGILITY_SDK_VERSION;

		/** @brief The runtime the D3D12 device is made on, chosen once per process (ResolveD3D12Runtime). */
		struct RuntimeChoice
		{
			winrt::com_ptr<::IUnknown> factory;              // the Agility SDK's device factory, or null for the system runtime
			bool factoryIsGlobal = false;                    // the factory's runtime is also the one D3D12CreateDevice uses
			std::string error;                               // why DirectX 12 cannot run here, or empty
			std::string description = "the system runtime";  // for the log, which starts after the choice is made
		};

		// CS_ORG_D3D12_SIMULATE plays a system runtime: win10 has no ID3D12Device10, win10-old no device factory either, and win11-22h2 no
		// enhanced barriers.
		bool SimulatesOldSystemRuntime() { return Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10") || Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10-old"); }
		bool SimulatesNoBarriers() { return Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win11-22h2"); }
		bool SimulatesNoDeviceFactory() { return Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "win10-old"); }

		std::filesystem::path ShippedSdkDirectory()
		{
			const auto runtime = Util::PathHelpers::GetRuntimeDir();
			return runtime.empty() ? std::filesystem::path("Data/SKSE/Plugins/CommunityShaders/D3D12") : runtime.parent_path() / "D3D12";
		}

		/** @brief A device a_accept takes, from the default adapter or else the first other one: the game may not run on the default.
		*  a_result is the default's. */
		template <class Make, class Accept>
		winrt::com_ptr<ID3D12Device> DeviceToCheck(Make&& a_make, HRESULT& a_result, Accept&& a_accept)
		{
			winrt::com_ptr<ID3D12Device> device;
			a_result = a_make(nullptr, device.put_void());
			if (SUCCEEDED(a_result) && device && a_accept(*device))
				return device;
			device = nullptr;
			winrt::com_ptr<IDXGIFactory1> adapters;
			// An existing device is the runtime's own refusal, which another adapter would only hide.
			if (a_result == DXGI_ERROR_ALREADY_EXISTS || FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory1), adapters.put_void())))
				return nullptr;
			winrt::com_ptr<IDXGIAdapter1> adapter;
			for (UINT index = 0; adapters->EnumAdapters1(index, adapter.put()) == S_OK; ++index) {
				DXGI_ADAPTER_DESC1 desc{};
				const bool software = SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
				device = nullptr;
				if (!software && SUCCEEDED(a_make(adapter.get(), device.put_void())) && device && a_accept(*device))
					return device;
				adapter = nullptr;
			}
			return nullptr;
		}

		bool AnyDevice(ID3D12Device&) { return true; }

		bool HasEnhancedBarriers(ID3D12Device& a_device)
		{
			D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
			return !SimulatesNoBarriers() && SUCCEEDED(a_device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) &&
			       options.EnhancedBarriersSupported;
		}

		/**
		 * @brief Whether the system runtime's devices have ID3D12Device10 and enhanced barriers. Windows 11 22H2's has the interface, but reports the
		 * barriers as missing with every driver. False with a_reason set, also when no adapter makes a device: CS's own would fail the same way.
		 */
		bool SystemHasEnhancedBarriers(std::string& a_reason)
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
			HRESULT result = S_OK;
			const auto make = [&](IDXGIAdapter1* a_adapter, void** a_out) { return create(a_adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), a_out); };
			auto device = create ? DeviceToCheck(make, result, AnyDevice) : nullptr;
			if (!device) {
				a_reason = fmt::format("the system's D3D12 runtime made no feature level 12_0 device on any adapter (D3D12CreateDevice hr {:#010x})", static_cast<std::uint32_t>(result));
				return false;
			}
			if (!device.try_as<ID3D12Device10>()) {
				a_reason = "the system's D3D12 runtime has no ID3D12Device10 (enhanced barriers)";
				return false;
			}
			// One adapter with them is enough: on the others it is the driver that lacks them, and no runtime helps there.
			if (!HasEnhancedBarriers(*device)) {
				device = nullptr;
				if (!DeviceToCheck(make, result, HasEnhancedBarriers)) {
					a_reason = fmt::format("the system's D3D12 runtime offers no enhanced barriers{}", SimulatesNoBarriers() ? " (simulated by CS_ORG_D3D12_SIMULATE)" : "");
					return false;
				}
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

		/** @brief Whether the factory can make the device DirectX 12 needs, found out before the game commits to DirectX 12. */
		bool FactoryMakesDevice10(::IUnknown* a_factory, std::string& a_reason)
		{
			winrt::com_ptr<ID3D12DeviceFactory> factory;
			if (const HRESULT hr = a_factory->QueryInterface(__uuidof(ID3D12DeviceFactory), factory.put_void()); FAILED(hr)) {
				a_reason = fmt::format("the Agility SDK's factory is not an ID3D12DeviceFactory (hr {:#010x})", static_cast<std::uint32_t>(hr));
				return false;
			}
			HRESULT hr = S_OK;
			const auto device = DeviceToCheck([&](IDXGIAdapter1* a_adapter, void** a_out) { return factory->CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), a_out); }, hr, AnyDevice);
			if (!device) {
				// DXGI_ERROR_ALREADY_EXISTS: another D3D12 device lives on the adapter and the driver cannot run a second, independent one.
				a_reason = fmt::format("the Agility SDK could not make a device (CreateDevice hr {:#010x}{})", static_cast<std::uint32_t>(hr),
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
		 * @brief Makes the SDK the process's D3D12 runtime, so Streamline's plugins and capture tools get the same D3D12Core.dll as CS's device.
		 * Fails while another runtime's device is alive, which CS's device does not mind. Returns a note for the log then.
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
		 * @brief The system runtime when it has enhanced barriers, all that CS needs of a newer one, else the shipped Agility SDK. Tools that hook
		 * D3D12 expect the system's: OBS's game capture misses an SDK made global after it hooked. For tests CS_ORG_D3D12_SDK forces one: 0 the
		 * system's, 1 the shipped SDK, or an SDK version from CS_ORG_D3D12_SDK_PATH.
		 */
		RuntimeChoice Choose()
		{
			RuntimeChoice choice;
			const auto useSdk = [&choice](UINT a_version, const std::filesystem::path& a_directory, std::string_view a_why) {
				const auto global = ApplyToGlobalState(choice.factory.get());
				choice.factoryIsGlobal = global.empty();
				std::error_code error;
				choice.description = fmt::format("the Agility SDK {} from {}{}{}", a_version,
					stl::utf16_to_utf8(std::filesystem::absolute(a_directory, error).wstring()).value_or("?"), a_why, global);
			};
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
				const auto directory = Switches::IsSet("CS_ORG_D3D12_SDK_PATH") ? Switches::Path("CS_ORG_D3D12_SDK_PATH") : ShippedSdkDirectory();
				std::string reason;
				choice.factory = LoadFactory(version, directory, reason);
				if (!choice.factory) {
					choice.error = fmt::format("CS_ORG_D3D12_SDK={} asks for an Agility SDK, but {}", value, reason);
					return choice;
				}
				useSdk(version, directory, fmt::format(" (CS_ORG_D3D12_SDK={})", value));
				return choice;
			}
			std::string systemReason;
			if (SystemHasEnhancedBarriers(systemReason))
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
			useSdk(kShippedSdkVersion, directory, fmt::format(", because {}", systemReason));
			return choice;
		}

		const RuntimeChoice& Runtime()
		{
			// Never destroyed: at process exit the factory's D3D12Core.dll may already be gone.
			static const RuntimeChoice* const choice = new RuntimeChoice(Choose());
			return *choice;
		}

		/** @brief Logs the device and finds out whether vertex stages may read the draw's first instance. */
		bool DescribeDevice(rhi::Device& a_device)
		{
			::AdapterFeatureInfo adapter{};
			::ShaderFeatureInfo shader{};
			::EnhancedBarriersFeatureInfo barriers{};
			adapter.header.pNext = &shader.header;
			shader.header.pNext = &barriers.header;
			if (a_device.QueryFeatureInfo(&adapter.header) != rhi::Result::Ok)
				return false;
			logger::info(
				"[ORG] D3D12 device: {} (vendor {:#06x}, device {:#06x}), {} MiB video memory, Shader Model 6.{}, binding tier 3 {}, "
				"enhanced barriers {}, shader-visible heaps of {} resources and {} samplers",
				adapter.name, adapter.vendorId, adapter.deviceId, adapter.dedicatedVideoMemory >> 20, static_cast<int>(shader.maxShaderModel) - static_cast<int>(::ShaderModel::SM_6_0),
				shader.unboundedDescriptorTables ? "yes" : "no", barriers.enhancedBarriers ? "yes" : "no", shader.maxShaderVisibleResourceDescriptors,
				shader.maxShaderVisibleSamplerDescriptors);
			// With SV_StartInstanceLocation DCLF's indirect draws need no root constant. Shader Model 6.8 alone does not promise it: a GTX 980 Ti has
			// 6.8 without the extended command info, and every pipeline that reads it fails there.
			bool startInstance = false;
			if (shader.maxShaderModel >= ::ShaderModel::SM_6_8) {
				rhi::D3D12DeviceInfo native{};
				D3D12_FEATURE_DATA_D3D12_OPTIONS21 options21{};
				startInstance = rhi::QueryNativeDevice(a_device, rhi::RHI_IID_D3D12_DEVICE, &native, sizeof(native)) && native.device &&
				                SUCCEEDED(static_cast<ID3D12Device*>(native.device)->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &options21, sizeof(options21))) &&
				                options21.ExtendedCommandInfoSupported;
			}
			::RenderGraph::Backend::SetD3D12StartInstance(startInstance);
			::IndirectCommandsFeatureInfo indirect{};
			::RenderGraph::Backend::SetBoundDrawRows(startInstance && a_device.QueryFeatureInfo(&indirect.header) == rhi::Result::Ok &&
													 indirect.constantBufferArguments && indirect.fastConstantBufferArguments);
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
		// ReShade wraps the devices of D3D12CreateDevice, not a factory's, and draws nothing on a device it didn't wrap.
		ci.d3d12DeviceFactory = runtime.factoryIsGlobal && Compat::ReShade::WrapsD3D12() ? nullptr : factory.get();
		ci.d3d12DeviceCreated = &Aftermath::InitializeD3D12;
		ci.streamlineHost = static_cast<const rhi::DeviceCreateInfo::StreamlineHost*>(a_options.streamlineHost);
		const auto pipelineCache = PipelineCache::PathFor(rhi::Backend::D3D12);
		ci.pipelineCachePath = pipelineCache.empty() ? nullptr : pipelineCache.c_str();
		if (a_options.adapterLuid) {
			ci.adapterLuid = a_options.adapterLuid;
			ci.requireAdapterLuid = true;
		}

		InstallGraphSwitches();
		a_device = std::make_shared<rhi::DevicePtr>();
		if (rhi::CreateD3D12Device(ci, *a_device, false) != rhi::Result::Ok || !*a_device)
			return fail(fmt::format("rhi::CreateD3D12Device failed on {} (see BasicRHI's log lines above{})", runtime.description,
				factory ? "" : "; CS_ORG_D3D12_SDK=1 loads the shipped Agility SDK"));
		if (!DescribeDevice(a_device->Get()))
			return fail("BasicRHI could not read the device's features");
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
}
