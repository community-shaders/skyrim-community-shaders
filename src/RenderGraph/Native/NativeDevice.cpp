// Making the native device and its queues, and handing the engine its handles.

#include "EnginePorts/Tripwire/ForeignDraws/DxvkInterop.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "RenderGraph/DeviceFeatures.h"
#include "RenderGraph/GraphSwitches.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/Native/Presentation.h"
#include "RenderGraph/Validation/Memcheck.h"
#include "Utils/VulkanLayers.h"

// Not rhi_interop_dx12.h: its DirectX-Headers clash with this unit's Windows SDK headers.
#include <rhi_interop.h>

#include <OpenRenderGraph/Host/HostOptions.h>

namespace RenderGraph::Engine::Native
{
	namespace detail
	{
		NativeState* g_device = nullptr;

		bool OnD3D12()
		{
			return ::RenderGraph::Backend::IsD3D12();
		}

		/** @brief Crash markers name the work by it. */
		void BeginLabel(rhi::CommandList& a_list, const std::string& a_label)
		{
			static constexpr float kColor[4] = { 0.4f, 0.7f, 1.0f, 1.0f };
			if (a_list.SupportsDebugLabels())
				a_list.vt->beginDebugLabel(&a_list, kColor, a_label.c_str());
		}

		void EndLabel(rhi::CommandList& a_list)
		{
			if (a_list.SupportsDebugLabels())
				a_list.vt->endDebugLabel(&a_list);
		}
	}

	namespace
	{
		// CS's own code resolves Vulkan entry points through BasicRHI's loader, not volk's globals.
		PFN_vkGetInstanceProcAddr LoaderProc()
		{
			static const auto s_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(::GetProcAddress(::LoadLibraryW(L"vulkan-1.dll"), "vkGetInstanceProcAddr"));
			return s_proc;
		}

		VkBaseOutStructure* FindStruct(const void* a_chain, VkStructureType a_type)
		{
			for (auto* s = static_cast<VkBaseOutStructure*>(const_cast<void*>(a_chain)); s; s = s->pNext)
				if (s->sType == a_type)
					return s;
			return nullptr;
		}

		/** @brief What the Vulkan device was made with, kept for DXVK to adopt it (DescribeDeviceForDxvk). Written once, at device creation. */
		struct DxvkAdoptionRecord
		{
			std::vector<std::string> instanceExtensions;
			std::vector<std::string> deviceExtensions;
			std::vector<std::unique_ptr<std::byte[]>> structs;  // a copy of the feature chain, in its order
			VkPhysicalDeviceFeatures2 root{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
			bool recorded = false;
		};
		DxvkAdoptionRecord g_adoption;

		/** @brief For the feature structs DXVK reads from a device's chain. 0 for others, which the copy leaves out. */
		size_t FeatureStructSize(VkStructureType a_type)
		{
			static constexpr std::pair<VkStructureType, size_t> kSizes[] = {
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, sizeof(VkPhysicalDeviceVulkan11Features) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, sizeof(VkPhysicalDeviceVulkan12Features) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, sizeof(VkPhysicalDeviceVulkan13Features) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, sizeof(VkPhysicalDeviceRobustness2FeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, sizeof(VkPhysicalDeviceDepthClipEnableFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, sizeof(VkPhysicalDeviceCustomBorderColorFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, sizeof(VkPhysicalDeviceExtendedDynamicState3FeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT, sizeof(VkPhysicalDeviceLineRasterizationFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, sizeof(VkPhysicalDeviceTransformFeedbackFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT, sizeof(VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, sizeof(VkPhysicalDeviceMaintenance5FeaturesKHR) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, sizeof(VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT) },
				{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT, sizeof(VkPhysicalDeviceMemoryPriorityFeaturesEXT) },
			};
			for (const auto& [type, size] : kSizes)
				if (type == a_type)
					return size;
			return 0;
		}

		void RecordForDxvk(const VkDeviceCreateInfo& a_info)
		{
			auto& record = g_adoption;
			record.deviceExtensions.assign(a_info.ppEnabledExtensionNames, a_info.ppEnabledExtensionNames + a_info.enabledExtensionCount);
			record.structs.clear();
			record.root = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
			if (a_info.pEnabledFeatures)
				record.root.features = *a_info.pEnabledFeatures;
			void** link = &record.root.pNext;
			for (auto* s = static_cast<const VkBaseInStructure*>(a_info.pNext); s; s = s->pNext) {
				if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
					record.root.features = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(s)->features;
					continue;
				}
				const size_t size = FeatureStructSize(s->sType);
				if (!size)
					continue;
				auto copy = std::make_unique<std::byte[]>(size);
				std::memcpy(copy.get(), s, size);
				auto* base = reinterpret_cast<VkBaseOutStructure*>(copy.get());
				base->pNext = nullptr;
				*link = base;
				link = reinterpret_cast<void**>(&base->pNext);
				record.structs.push_back(std::move(copy));
			}
			record.recorded = true;
		}

		/** @brief Enables the features CS's and other plugins' shaders may use: every supported one but robustBufferAccess, sparse binding
		*  and protected memory. */
		struct FeatureHook
		{
			VkPhysicalDeviceFeatures core{};
			VkPhysicalDeviceRobustness2FeaturesEXT robustness2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
			VkPhysicalDeviceDepthClipEnableFeaturesEXT depthClip{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT };
			VkPhysicalDevicePerformanceQueryFeaturesKHR performanceQuery{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR };
			std::vector<const char*> extensions;
			std::string summary;

			static bool OnInstance(void*, void* a_createInfo)
			{
				const auto* info = static_cast<const VkInstanceCreateInfo*>(a_createInfo);
				g_adoption.instanceExtensions.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
				return true;
			}

			static bool OnDevice(void* a_user, void* a_instance, void* a_physicalDevice, void* a_createInfo)
			{
				auto* self = static_cast<FeatureHook*>(a_user);
				auto* info = static_cast<VkDeviceCreateInfo*>(a_createInfo);
				const auto instance = static_cast<VkInstance>(a_instance);
				const auto physical = static_cast<VkPhysicalDevice>(a_physicalDevice);
				const auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(LoaderProc()(instance, "vkGetPhysicalDeviceFeatures2"));
				const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(LoaderProc()(instance, "vkEnumerateDeviceExtensionProperties"));
				if (!getFeatures2 || !enumerate)
					return true;  // the graph's binding check names anything missing

				uint32_t count = 0;
				enumerate(physical, nullptr, &count, nullptr);
				std::vector<VkExtensionProperties> available(count);
				enumerate(physical, nullptr, &count, available.data());
				const auto has = [&](const char* a_name) {
					return std::ranges::any_of(available, [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, a_name) == 0; });
				};

				VkPhysicalDeviceRobustness2FeaturesEXT robustness{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
				VkPhysicalDeviceVulkan13Features vk13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
				vk13.pNext = has(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) ? &robustness : nullptr;
				VkPhysicalDeviceVulkan12Features vk12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
				vk12.pNext = &vk13;
				VkPhysicalDeviceVulkan11Features vk11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
				vk11.pNext = &vk12;
				VkPhysicalDeviceFeatures2 supported{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
				supported.pNext = &vk11;
				getFeatures2(physical, &supported);

				VkPhysicalDeviceFeatures wanted = supported.features;
				wanted.robustBufferAccess = VK_FALSE;
				wanted.sparseBinding = VK_FALSE;
				wanted.sparseResidencyBuffer = wanted.sparseResidencyImage2D = wanted.sparseResidencyImage3D = VK_FALSE;
				wanted.sparseResidency2Samples = wanted.sparseResidency4Samples = wanted.sparseResidency8Samples = wanted.sparseResidency16Samples = VK_FALSE;
				wanted.sparseResidencyAliased = VK_FALSE;
				const auto orCore = [&](VkPhysicalDeviceFeatures& a_into) {
					auto* into = reinterpret_cast<VkBool32*>(&a_into);
					const auto* from = reinterpret_cast<const VkBool32*>(&wanted);
					for (size_t i = 0; i < sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32); ++i)
						into[i] |= from[i];
				};
				if (auto* features2 = reinterpret_cast<VkPhysicalDeviceFeatures2*>(FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2))) {
					orCore(features2->features);
				} else {
					self->core = info->pEnabledFeatures ? *info->pEnabledFeatures : VkPhysicalDeviceFeatures{};
					orCore(self->core);
					info->pEnabledFeatures = &self->core;
				}

				// DCLF needs drawIndirectCount. A version BasicRHI has no struct for is skipped: its single-feature structs may be in the
				// chain, and both
				// together are invalid.
				const auto orAll = [](void* a_into, const void* a_from, size_t a_size) {
					auto* into = reinterpret_cast<VkBool32*>(static_cast<std::byte*>(a_into) + sizeof(VkBaseOutStructure));
					const auto* from = reinterpret_cast<const VkBool32*>(static_cast<const std::byte*>(a_from) + sizeof(VkBaseOutStructure));
					for (size_t i = 0; i < (a_size - sizeof(VkBaseOutStructure)) / sizeof(VkBool32); ++i)
						into[i] |= from[i];
				};
				auto* chain12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES));
				if (chain12)
					orAll(chain12, &vk12, sizeof(vk12));
				// It changes how queues and memory are made, and nothing uses it.
				vk11.protectedMemory = VK_FALSE;
				if (auto* chain11 = FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES))
					orAll(chain11, &vk11, sizeof(vk11));
				if (auto* chain13 = FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES))
					orAll(chain13, &vk13, sizeof(vk13));

				self->extensions.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
				const auto addExtension = [&](const char* a_name) {
					if (std::ranges::none_of(self->extensions, [&](const char* e) { return std::strcmp(e, a_name) == 0; }))
						self->extensions.push_back(a_name);
					info->enabledExtensionCount = static_cast<uint32_t>(self->extensions.size());
					info->ppEnabledExtensionNames = self->extensions.data();
				};

				// BasicRHI reads the null descriptor flag from the create info.
				bool nullDescriptor = false;
				if (vk13.pNext && robustness.nullDescriptor) {
					auto* chainRobustness =
						reinterpret_cast<VkPhysicalDeviceRobustness2FeaturesEXT*>(FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT));
					if (!chainRobustness) {
						self->robustness2.pNext = const_cast<void*>(info->pNext);
						info->pNext = &self->robustness2;
						chainRobustness = &self->robustness2;
					}
					chainRobustness->nullDescriptor = VK_TRUE;
					addExtension(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
					nullDescriptor = true;
				}

				// The Intel GPU capture's counters, only when a session asks, so that others run the driver as shipped.
				if (GpuCounters::DriverCountersRequested() && has(VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME)) {
					VkPhysicalDevicePerformanceQueryFeaturesKHR supportedQuery{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR };
					VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
					query.pNext = &supportedQuery;
					getFeatures2(physical, &query);
					if (supportedQuery.performanceCounterQueryPools) {
						self->performanceQuery.performanceCounterQueryPools = VK_TRUE;
						self->performanceQuery.pNext = const_cast<void*>(info->pNext);
						info->pNext = &self->performanceQuery;
						addExtension(VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME);
					}
				}
				// For other plugins' D3D11 device (ForeignDraws' side device, DXVK on this one).
				if (!Switches::Off("CS_FOREIGN_DRAWS")) {
					if (has(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME) && !FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT)) {
						self->depthClip.depthClipEnable = VK_TRUE;
						self->depthClip.pNext = const_cast<void*>(info->pNext);
						info->pNext = &self->depthClip;
						addExtension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
					}
					if (has(VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME))
						addExtension(VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
					else if (has(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME))
						addExtension(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
				}
				RecordForDxvk(*info);

				self->summary = chain12 ? fmt::format("every supported core and Vulkan 1.1-1.3 feature, null descriptors {}, memory model device scope {}, separate depth/stencil layouts {}, indirect count {}",
											  nullDescriptor, static_cast<bool>(chain12->vulkanMemoryModelDeviceScope), static_cast<bool>(chain12->separateDepthStencilLayouts),
											  static_cast<bool>(chain12->drawIndirectCount)) :
				                          fmt::format("every supported core feature, null descriptors {}; BasicRHI's chain has no Vulkan 1.2 struct, so its own 1.2 features", nullDescriptor);
				return true;
			}
		};

		/** @brief Before the device exists, so it can come up through Streamline. When this fails, the upscalers fall back to TAA. */
		bool NativeStreamline(rhi::DeviceCreateInfo::StreamlineHost& a_host, uint64_t a_adapterLuid)
		{
			if (!globals::features::upscaling.loaded)
				return false;
			auto* streamline = Streamline::GetSingleton();
			if (!streamline->InitializeForNative(a_adapterLuid) || !streamline->InterposerModule())
				return false;
			a_host.interposer = streamline->InterposerModule();
			a_host.features = streamline->LoadedFeatures().data();
			a_host.featureCount = static_cast<uint32_t>(streamline->LoadedFeatures().size());
			a_host.pluginDirectory = streamline->PluginDirectory().c_str();
			return true;
		}

		uint64_t g_adapterLuid = 0;

		bool CreateBasicRhiDevice(IDXGIAdapter* a_adapter, std::shared_ptr<rhi::DevicePtr>& a_out, std::string& a_reason)
		{
			static rhi::DeviceCreateInfo::StreamlineHost streamlineHost{};
			// The adapter the game's INI picked (RendererData +0x00).
			DXGI_ADAPTER_DESC adapter{};
			const bool described = a_adapter && SUCCEEDED(a_adapter->GetDesc(&adapter));
			if (described)
				g_adapterLuid = (static_cast<uint64_t>(static_cast<uint32_t>(adapter.AdapterLuid.HighPart)) << 32) | adapter.AdapterLuid.LowPart;
			// D3D12 too: Streamline's plugins and the libraries they load can make a Vulkan instance of their own.
			Util::VulkanLayers::SkipBlockedRtssLayer();
			// After the adapter's LUID: its vendor decides what Streamline loads.
			const bool streamline = NativeStreamline(streamlineHost, g_adapterLuid);
			if (::RenderGraph::Mode::NativeD3D12()) {
				D3D12DeviceOptions options{};
				// SARP_D3D12_GPU_VALIDATION=1 adds GPU-based validation.
				options.debug = Switches::On("CS_ORG_NATIVE_VALIDATION");
				// DRED, with DXVK's hang mode.
				options.crashMarkers = Switches::Equals("DXVK_DEBUG", "hang");
				// Pass names for RGP. The AMD GPU capture's profile mode sets the switch.
				options.debugLabels = Switches::On("CS_ORG_NATIVE_DEBUG_LABELS");
				options.framesInFlight = RenderGraphRuntime::kGameFramesInFlight;
				options.adapterLuid = g_adapterLuid;
				options.streamlineHost = streamline ? &streamlineHost : nullptr;
				if (!Engine::CreateD3D12Device(options, a_out, a_reason))
					return false;
				::RenderGraph::Backend::SetActive(rhi::Backend::D3D12);
				::RenderGraph::Memcheck::Unsupported("D3D12");
				Stage("device", fmt::format("BasicRHI D3D12 device on '{}' (debug layer {}, GPU-based validation {}, DRED {})",
									stl::utf16_to_utf8(adapter.Description).value_or("?"), options.debug,
									options.debug && Switches::On("SARP_D3D12_GPU_VALIDATION"), options.debug || options.crashMarkers));
				return true;
			}
			FeatureHook hook;
			rhi::DeviceCreateInfo::VulkanCreateHooks hooks{ &hook, &FeatureHook::OnInstance, &FeatureHook::OnDevice };
			rhi::DeviceCreateInfo ci{};
			ci.backend = rhi::Backend::Vulkan;
			ci.framesInFlight = RenderGraphRuntime::kGameFramesInFlight;
			ci.enableDebug = Switches::On("CS_ORG_NATIVE_VALIDATION");
			// Pass names without the validation layer, as above.
			ci.enableDebugLabels = Switches::On("CS_ORG_NATIVE_DEBUG_LABELS");
			ci.enableCrashMarkers = Switches::Equals("DXVK_DEBUG", "hang");
			// Every debug label sets an Aftermath checkpoint then, so dumps name the pass.
			if (Aftermath::IsEnabled()) {
				ci.vulkanRegisterCheckpoint = &Aftermath::RegisterGraphCheckpoint;
				ci.vulkanDetailedCheckpoints = ci.enableCrashMarkers;
			}
			// Devices without mutable descriptors (Pascal) use the sets, updated after bind.
			ci.vulkanBindingModels = rhi::vulkan::BindingModel_DescriptorBuffer | rhi::vulkan::BindingModel_DescriptorSets;
			// Plays a driver that offers this many queues of each family (1 on Intel).
			if (const auto cap = Switches::Number("CS_ORG_VK_QUEUES"); cap > 0)
				ci.vulkanQueuesPerFamily = static_cast<uint32_t>(cap);
			// Plays a device whose set layouts hold fewer descriptors than its limits say (65535 on Intel Arc under Mesa).
			if (const auto cap = Switches::Number("CS_ORG_VK_RESOURCE_HEAP"); cap != 0)
				ci.descriptorHeapCapacities.preferredResources = static_cast<uint32_t>(
					std::clamp<std::uint64_t>(cap, ci.descriptorHeapCapacities.minResources, ci.descriptorHeapCapacities.preferredResources));
			// ORG's uploader needs a queue of its own: DCLF's payloads would wait for it forever on the primary copy queue, and DCLF would never
			// draw. So it gets a transfer family's only queue (RX 9070 XT) and the graph copies on the graphics queue, or without such a family
			// (RADV) a compute queue. On a device with one queue (Apple) BasicRHI orders the submissions.
			ci.vulkanSpareSingleCopyQueue = true;
			ci.vulkanCreateHooks = &hooks;
			const auto pipelineCache = PipelineCache::PathFor(rhi::Backend::Vulkan);
			ci.pipelineCachePath = pipelineCache.empty() ? nullptr : pipelineCache.c_str();
			ci.adapterLuid = g_adapterLuid;
			ci.requireAdapterLuid = described;
			InstallGraphSwitches();
			a_out = std::make_shared<rhi::DevicePtr>();
			ci.streamlineHost = streamline ? &streamlineHost : nullptr;
			if (rhi::CreateVulkanDevice(ci, *a_out, false) != rhi::Result::Ok || !*a_out) {
				a_reason = ci.requireAdapterLuid ? "rhi::CreateVulkanDevice failed on the game's adapter (see BasicRHI's log lines above)" :
				                                   "rhi::CreateVulkanDevice failed (see BasicRHI's log lines above)";
				a_out.reset();
				return false;
			}
			::RenderGraph::Backend::SetActive(rhi::Backend::Vulkan);
			// Before anything copies the device: the layer replaces its table.
			::RenderGraph::Memcheck::Install(a_out->Get());
			const bool debugUtils = ci.enableDebug;
			Stage("device", fmt::format("BasicRHI Vulkan device on '{}' ({}; validation {}, crash markers {})", stl::utf16_to_utf8(adapter.Description).value_or("?"),
								hook.summary.empty() ? std::string("BasicRHI's own feature set") : hook.summary, debugUtils, ci.enableCrashMarkers));
			return true;
		}

		/**
		 * @brief Guards the graphics queue, which others use too (DXVK for plugins' overlays, NvPerf's frame boundaries). BasicRHI locks its other
		 * queues itself, so a long present does not hold them all up.
		 */
		std::mutex g_queueLock;

		/** @brief a_graphics is the hooks' user. A null queue means every queue. */
		bool OthersUse(void* a_graphics, VkQueue a_queue) { return !a_queue || a_queue == static_cast<VkQueue>(a_graphics); }

		void LockQueue(void* a_graphics, VkQueue a_queue)
		{
			if (OthersUse(a_graphics, a_queue))
				g_queueLock.lock();
		}
		void UnlockQueue(void* a_graphics, VkQueue a_queue)
		{
			if (OthersUse(a_graphics, a_queue))
				g_queueLock.unlock();
		}

		/** @brief The engine sets frame latency through it, and CreateSwapChain finds its factory by GetAdapter. Methods the engine does not
		*  use fail. */
		class DxgiDevice final : public IDXGIDevice1
		{
		public:
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(IDXGIObject) || a_riid == __uuidof(IDXGIDevice) || a_riid == __uuidof(IDXGIDevice1)) {
					AddRef();
					*a_out = static_cast<IDXGIDevice1*>(this);
					return S_OK;
				}
				if (auto* const device = Tripwire::EngineDevice(); device && a_riid == __uuidof(ID3D11Device))
					return device->QueryInterface(a_riid, a_out);
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --refs;
				if (!left)
					delete this;
				return left;
			}
			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* a_size, void*) override
			{
				if (a_size)
					*a_size = 0;
				return DXGI_ERROR_NOT_FOUND;
			}
			HRESULT STDMETHODCALLTYPE GetParent(REFIID a_riid, void** a_out) override { return GetAdapterAs(a_riid, a_out); }
			HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** a_out) override { return GetAdapterAs(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(a_out)); }
			HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC*, UINT, DXGI_USAGE, const DXGI_SHARED_RESOURCE*, IDXGISurface** a_out) override
			{
				if (a_out)
					*a_out = nullptr;
				return E_NOTIMPL;
			}
			HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const*, DXGI_RESIDENCY* a_status, UINT a_count) override
			{
				for (UINT i = 0; a_status && i < a_count; ++i)
					a_status[i] = DXGI_RESIDENCY_FULLY_RESIDENT;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT) override { return S_OK; }
			HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* a_priority) override
			{
				if (!a_priority)
					return E_POINTER;
				*a_priority = 0;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT a_frames) override
			{
				Presentation::Get().SetFrameLatency(a_frames);
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* a_frames) override
			{
				if (!a_frames)
					return E_POINTER;
				*a_frames = Presentation::Get().FrameLatency();
				return S_OK;
			}

		private:
			HRESULT GetAdapterAs(REFIID a_riid, void** a_out)
			{
				if (!a_out)
					return E_POINTER;
				*a_out = nullptr;
				if (!g_device || !g_device->adapter)
					return DXGI_ERROR_NOT_FOUND;
				return g_device->adapter->QueryInterface(a_riid, a_out);
			}

			std::atomic<ULONG> refs{ 1 };
		};

		HRESULT QueryDxgiDevice(REFIID a_riid, void** a_out)
		{
			return g_device->dxgiDevice->QueryInterface(a_riid, a_out);
		}
	}

	bool Active()
	{
		return g_device != nullptr;
	}

	std::shared_ptr<rhi::DevicePtr> Device()
	{
		return g_device ? g_device->device : nullptr;
	}

	std::shared_ptr<org::Runtime> TakeGraphRuntime()
	{
		return g_device ? std::move(g_device->graphRuntime) : nullptr;
	}

	HRESULT CreateDeviceAndSwapChain(IDXGIAdapter* a_adapter, DXGI_SWAP_CHAIN_DESC* a_desc, IDXGISwapChain** a_swapChain, ID3D11Device** a_device,
		D3D_FEATURE_LEVEL* a_featureLevel, ID3D11DeviceContext** a_context)
	{
		if (g_device)
			Fail("a second device", "the game asked for a second D3D11 device; native makes one");
		if (!a_desc || !a_swapChain || !a_device || !a_context)
			Fail("the game's device creation", "D3D11CreateDeviceAndSwapChain was called without a swap chain, a device or a context");

		auto* state = new NativeState();
		state->adapter.copy_from(a_adapter);
		std::string reason;
		if (!CreateBasicRhiDevice(a_adapter, state->device, reason)) {
			DXGI_ADAPTER_DESC adapter{};
			const bool described = a_adapter && SUCCEEDED(a_adapter->GetDesc(&adapter));
			::RenderGraph::DeviceCreationFailed(described ? stl::utf16_to_utf8(adapter.Description).value_or("?") : std::string("?"), reason);
		}
		// Before anything is made on it: a missing required feature stops the game here with a message.
		::RenderGraph::RequireDeviceFeatures(state->Rhi());
		state->validation = Switches::On("CS_ORG_NATIVE_VALIDATION");
		if (state->validation)
			logger::info(
				"[ORG native] validation: VK_LAYER_KHRONOS_validation requested (BasicRHI warns above when the layer is missing); its warnings and "
				"errors are logged as \"Vulkan validation: ...\" lines, drained at every present");
		state->graphics = state->Rhi().GetQueue(rhi::QueueKind::Graphics);
		if (!OnD3D12()) {
			if (rhi::vulkan::ShareVulkanDevice(state->Rhi(), rhi::vulkan::QueueSubmissionHooks{ rhi::vulkan::get_queue(state->graphics), &LockQueue, &UnlockQueue, nullptr }) != rhi::Result::Ok)
				Fail("the native device", "BasicRHI could not take the queue lock hooks");
		}
		// External work, the one way to submit outside the graphs, starts before the first context call.
		try {
			state->graphRuntime = RenderGraphRuntime::CreateGraphRuntime(*state->device);
		} catch (const std::exception& e) {
			Fail("the native device", fmt::format("ORG's runtime could not be made on it: {}", e.what()));
		}
		if (!state->graphRuntime)
			Fail("the native device", "ORG's runtime could not be made on it");
		::RenderGraph::ExternalWork::Start(state->graphRuntime, state->Rhi());
		if (!state->immediate.Init(state->Rhi()))
			Fail("the native device", "the context's timeline or descriptor heaps could not be made");
		if (!state->creations.Init(state->Rhi(), state->graphics))
			Fail("the native device", "the timeline of new resources' contents could not be made");

		g_device = state;
		Presentation::Get().Create(*a_desc);

		Tripwire::NativeServices services{};
		services.createTexture1D = &CreateTexture1D;
		services.createTexture2D = &CreateTexture2D;
		services.createTexture3D = &CreateTexture3D;
		services.createBuffer = &CreateBuffer;
		services.nameResource = &NameResource;
		services.queryDxgiDevice = &QueryDxgiDevice;
		services.present = [](UINT a_syncInterval, UINT a_flags) { return Presentation::Get().Present(a_syncInterval, a_flags); };
		services.getBuffer = [](UINT a_buffer, REFIID a_riid, void** a_out) { return Presentation::Get().GetBuffer(a_buffer, a_riid, a_out); };
		services.resizeBuffers = [](UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT) -> HRESULT {
			Presentation::Get().ResizeBuffers(a_count, a_width, a_height, a_format);
			return S_OK;
		};
		services.getDesc = [](DXGI_SWAP_CHAIN_DESC* a_out) -> HRESULT {
			Presentation::Get().FillDesc(*a_out);
			return S_OK;
		};
		services.getContainingOutput = &SwapChainGetContainingOutput;
		services.getFactory = &SwapChainGetFactory;
		// Wraps as DXGI's does.
		services.lastPresentCount = [] { return static_cast<UINT>(Presentation::Get().Presents()); };
		services.checkFeatureSupport = &CheckFeatureSupport;
		services.checkFormatSupport = &CheckFormatSupport;
		services.map = &ContextMap;
		services.unmap = &ContextUnmap;
		services.updateSubresource = &ContextUpdateSubresource;
		services.copyResource = &ContextCopyResource;
		services.clearRenderTargetView = &ContextClearRenderTargetView;
		services.clearDepthStencilView = &ContextClearDepthStencilView;
		services.queryContext = &ContextQueryInterface;
		services.end = &ContextEnd;
		services.getData = &ContextGetData;
		Tripwire::SetNativeServices(services);
		state->dxgiDevice.attach(new DxgiDevice());

		auto device = Tripwire::CreateDevice({ .name = "Engine::Device (native)" });
		auto context = Tripwire::CreateDeviceContext({ .name = "Engine::ImmediateContext (native)" });
		auto swapChain = Tripwire::CreateSwapChain({ .name = "Engine::SwapChain (native)" });
		Tripwire::InstallEngineObjects({ device.get(), context.get(), swapChain.get() });
		PluginPresents::NoteMade(swapChain.get());

		Stage("handles", fmt::format("the engine gets native handles: device {}, context {}, swap chain {}", fmt::ptr(device.get()), fmt::ptr(context.get()),
							 fmt::ptr(swapChain.get())));
		*a_device = device.detach();
		*a_context = context.detach();
		*a_swapChain = swapChain.detach();
		if (a_featureLevel)
			*a_featureLevel = D3D_FEATURE_LEVEL_11_1;
		return S_OK;
	}

	uint64_t AdapterLuid()
	{
		return g_adapterLuid;
	}

	bool StreamlineLacksQueues(uint32_t a_feature)
	{
		return g_device && rhi::vulkan::StreamlineLacksQueues(g_device->Rhi(), a_feature);
	}

	HWND Window()
	{
		return Presentation::Get().Window();
	}

	bool DescribeVulkanDevice(NativeVulkanDeviceInfo& a_info)
	{
		if (!g_device || OnD3D12())
			return false;
		const auto device = g_device->Rhi();
		a_info = {};
		a_info.getInstanceProcAddr = LoaderProc();
		a_info.instance = rhi::vulkan::get_instance(device);
		a_info.instanceApiVersion = rhi::vulkan::get_api_version(device);
		a_info.physicalDevice = rhi::vulkan::get_physical_device(device);
		a_info.device = rhi::vulkan::get_device(device);
		a_info.graphicsQueue = rhi::vulkan::get_queue(g_device->graphics);
		a_info.graphicsQueueFamily = rhi::vulkan::get_queue_family_index(g_device->graphics);
		a_info.mutableDescriptors = rhi::vulkan::SupportsMutableDescriptors(device);
		return a_info.getInstanceProcAddr && a_info.instance && a_info.physicalDevice && a_info.device && a_info.graphicsQueue;
	}

	bool DescribeDeviceForDxvk(DxvkOrgImportDeviceInfo& a_info, std::vector<const char*>& a_instanceExtensions, std::vector<const char*>& a_deviceExtensions)
	{
		if (!g_device || OnD3D12() || !g_adoption.recorded)
			return false;
		const auto device = g_device->Rhi();
		a_instanceExtensions.clear();
		for (const auto& name : g_adoption.instanceExtensions)
			a_instanceExtensions.push_back(name.c_str());
		a_deviceExtensions.clear();
		for (const auto& name : g_adoption.deviceExtensions)
			a_deviceExtensions.push_back(name.c_str());
		a_info = {};
		a_info.version = 1;
		a_info.getInstanceProcAddr = LoaderProc();
		a_info.instance = rhi::vulkan::get_instance(device);
		a_info.instanceExtensionCount = static_cast<uint32_t>(a_instanceExtensions.size());
		a_info.instanceExtensions = a_instanceExtensions.data();
		a_info.physicalDevice = rhi::vulkan::get_physical_device(device);
		a_info.device = rhi::vulkan::get_device(device);
		a_info.queue = rhi::vulkan::get_queue(g_device->graphics);
		a_info.queueFamily = rhi::vulkan::get_queue_family_index(g_device->graphics);
		a_info.queueIndex = 0;
		a_info.deviceExtensionCount = static_cast<uint32_t>(a_deviceExtensions.size());
		a_info.deviceExtensions = a_deviceExtensions.data();
		a_info.enabledFeatures = &g_adoption.root;
		a_info.lockQueue = [](void*, BOOL a_lock) {
			if (a_lock)
				g_queueLock.lock();
			else
				g_queueLock.unlock();
		};
		return a_info.getInstanceProcAddr && a_info.instance && a_info.physicalDevice && a_info.device && a_info.queue;
	}

	bool DescribeDeviceForD3D11On12(IUnknown*& a_device, IUnknown*& a_queue)
	{
		a_device = nullptr;
		a_queue = nullptr;
		if (!g_device || !OnD3D12())
			return false;
		rhi::D3D12DeviceInfo device{};
		rhi::D3D12QueueInfo queue{};
		if (!rhi::QueryNativeDevice(g_device->Rhi(), rhi::RHI_IID_D3D12_DEVICE, &device, sizeof(device)) ||
			!rhi::QueryNativeQueue(g_device->graphics, rhi::RHI_IID_D3D12_QUEUE, &queue, sizeof(queue)))
			return false;
		a_device = static_cast<IUnknown*>(device.device);
		a_queue = static_cast<IUnknown*>(queue.queue);
		return a_device && a_queue;
	}

	HRESULT __stdcall RunOnGraphicsQueue(ID3D11Device*, void (*a_callback)(void*, VkQueue_T*), void* a_user)
	{
		if (!g_device || OnD3D12() || !a_callback)
			return E_FAIL;
		const VkQueue queue = rhi::vulkan::get_queue(g_device->graphics);
		std::lock_guard guard(g_queueLock);
		a_callback(a_user, queue);
		return S_OK;
	}

	void Shutdown()
	{
		Presentation::Get().Shutdown();
	}
}
