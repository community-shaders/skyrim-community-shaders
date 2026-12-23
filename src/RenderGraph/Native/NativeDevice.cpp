// The native device and its queues: BasicRHI device creation (features DXVK enabled, Streamline), stage 3's device and
// swap chain entry, the device handle's IDXGIDevice1, the queue lock, and the device's lifetime (g_device, Shutdown).

#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "RenderGraph/DeviceFeatures.h"
#include "RenderGraph/OrgSwitches.h"
#include "RenderGraph/Validation/Memcheck.h"
#include "Utils/VulkanLayers.h"

#include <dxgi1_4.h>
// Not rhi_interop_dx12.h: it brings DirectX-Headers' d3d12.h, which clashes with this unit's Windows SDK headers.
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
	}

	namespace
	{
		// ---- Device creation -------------------------------------------------------------------------------------------------

		// CS's own code must resolve Vulkan entry points through BasicRHI's loader, not volk's globals.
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

		/**
		 * @brief What the Vulkan device was made with, kept for DXVK to adopt it (DescribeDeviceForDxvk): the instance's and the
		 * device's extensions, and a copy of the device's feature chain. Written once, at device creation.
		 */
		struct DxvkAdoptionRecord
		{
			std::vector<std::string> instanceExtensions;
			std::vector<std::string> deviceExtensions;
			std::vector<std::unique_ptr<std::byte[]>> structs;  // the feature structs, in chain order
			VkPhysicalDeviceFeatures2 root{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
			bool recorded = false;
		};
		DxvkAdoptionRecord g_adoption;

		/** @brief The size of the feature structs DXVK reads from a device's chain. 0 for others, which the copy leaves out. */
		size_t FeatureStructSize(VkStructureType a_type)
		{
			switch (a_type) {
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
				return sizeof(VkPhysicalDeviceVulkan11Features);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
				return sizeof(VkPhysicalDeviceVulkan12Features);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
				return sizeof(VkPhysicalDeviceVulkan13Features);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceRobustness2FeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceDepthClipEnableFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceCustomBorderColorFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceExtendedDynamicState3FeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceLineRasterizationFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceTransformFeedbackFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR:
				return sizeof(VkPhysicalDeviceMaintenance5FeaturesKHR);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT);
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT:
				return sizeof(VkPhysicalDeviceMemoryPriorityFeaturesEXT);
			default:
				return 0;
			}
		}

		/** @brief Records the device's extensions and copies its feature chain into g_adoption. */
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

		/**
		 * @brief Enables what DXVK's device enabled, since the ports were written against it. That is every supported core feature
		 * except robustBufferAccess and sparse binding, plus null descriptors and the graph's requested Vulkan 1.2 features.
		 */
		struct FeatureHook
		{
			VkPhysicalDeviceFeatures core{};
			VkPhysicalDeviceRobustness2FeaturesEXT robustness2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
			VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT generatedCommands{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT };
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

				// Enable every supported 1.1 to 1.3 feature, as DXVK does. DCLF needs drawIndirectCount.
				// Skip versions BasicRHI has no struct for, because the chain may hold single-feature structs and both together are invalid.
				const auto orAll = [](void* a_into, const void* a_from, size_t a_size) {
					auto* into = reinterpret_cast<VkBool32*>(static_cast<std::byte*>(a_into) + sizeof(VkBaseOutStructure));
					const auto* from = reinterpret_cast<const VkBool32*>(static_cast<const std::byte*>(a_from) + sizeof(VkBaseOutStructure));
					for (size_t i = 0; i < (a_size - sizeof(VkBaseOutStructure)) / sizeof(VkBool32); ++i)
						into[i] |= from[i];
				};
				auto* chain12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES));
				if (chain12)
					orAll(chain12, &vk12, sizeof(vk12));
				// Protected memory changes how queues and memory are made, and nothing uses it.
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

				// DCLF's GPU-driven draws need device-generated commands. BasicRHI reads them from the create info.
				bool generated = false;
				// CS_ORG_DEVICE_GENERATED=0 leaves the extension off, for GPU-assisted validation; DCLF then draws with plain indirect draws.
				if (has(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && !Switches::Off("CS_ORG_DEVICE_GENERATED")) {
					VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT supportedGenerated{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT };
					VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
					query.pNext = &supportedGenerated;
					getFeatures2(physical, &query);
					if (supportedGenerated.deviceGeneratedCommands) {
						auto* chainGenerated = reinterpret_cast<VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT*>(
							FindStruct(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT));
						if (!chainGenerated) {
							self->generatedCommands.pNext = const_cast<void*>(info->pNext);
							info->pNext = &self->generatedCommands;
							chainGenerated = &self->generatedCommands;
						}
						chainGenerated->deviceGeneratedCommands = VK_TRUE;
						chainGenerated->dynamicGeneratedPipelineLayout |= supportedGenerated.dynamicGeneratedPipelineLayout;
						addExtension(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME);
						generated = true;
					}
				}
				// The Intel GPU capture's counters. Only for a session that asks for them, so that others run the driver as shipped.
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
				// What other plugins' D3D11 device needs (ForeignDraws' side device, DXVK on this device): depth clip control and LOAD_OP_NONE.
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

				self->summary = chain12 ? fmt::format("every supported core and Vulkan 1.1-1.3 feature, null descriptors {}, device-generated commands {}, memory model device scope {}, separate depth/stencil layouts {}, indirect count {}",
											  nullDescriptor, generated, static_cast<bool>(chain12->vulkanMemoryModelDeviceScope), static_cast<bool>(chain12->separateDepthStencilLayouts),
											  static_cast<bool>(chain12->drawIndirectCount)) :
				                          fmt::format("every supported core feature, null descriptors {}; BasicRHI's chain has no Vulkan 1.2 struct, so its own 1.2 features", nullDescriptor);
				return true;
			}
		};

		/**
		 * @brief Initializes Streamline for the native backend before the device exists, so the device can come up through it.
		 * False when Streamline cannot run, and the upscalers fall back to TAA.
		 */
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
			if (DXGI_ADAPTER_DESC described{}; a_adapter && SUCCEEDED(a_adapter->GetDesc(&described)))
				g_adapterLuid = (static_cast<uint64_t>(static_cast<uint32_t>(described.AdapterLuid.HighPart)) << 32) | described.AdapterLuid.LowPart;
			// D3D12 too: Streamline's hardware check makes a Vulkan instance.
			Util::VulkanLayers::SkipBlockedRtssLayer();
			// After the adapter's LUID: DLSS-G loads only when this adapter has the hardware.
			const bool streamline = NativeStreamline(streamlineHost, g_adapterLuid);
			// D3D12 backend on the same adapter. Code after this is shared except where it checks OnD3D12().
			if (::RenderGraph::Backend::Requested() == rhi::Backend::D3D12) {
				D3D12DeviceOptions options{};
				// SARP_D3D12_GPU_VALIDATION=1 adds GPU-based validation.
				options.debug = Switches::On("CS_ORG_NATIVE_VALIDATION");
				// Crash markers (DRED) follow DXVK's hang mode.
				options.crashMarkers = Switches::Equals("DXVK_DEBUG", "hang");
				// Pass names for RGP through AMD's driver extension. The AMD GPU capture's profile mode sets the switch.
				options.debugLabels = Switches::On("CS_ORG_NATIVE_DEBUG_LABELS");
				options.framesInFlight = RenderGraphRuntime::kGameFramesInFlight;
				DXGI_ADAPTER_DESC adapter{};
				if (a_adapter && SUCCEEDED(a_adapter->GetDesc(&adapter)))
					options.adapterLuid = (static_cast<uint64_t>(static_cast<uint32_t>(adapter.AdapterLuid.HighPart)) << 32) | adapter.AdapterLuid.LowPart;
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
			// Pass names for profilers without the validation layer. The AMD GPU capture's profile mode sets the switch.
			ci.enableDebugLabels = Switches::On("CS_ORG_NATIVE_DEBUG_LABELS");
			// Crash markers and detailed checkpoints follow DXVK's hang mode.
			ci.enableCrashMarkers = Switches::Equals("DXVK_DEBUG", "hang");
			// With crash markers on, every debug label sets an Aftermath checkpoint, so dumps name the pass.
			if (Aftermath::IsEnabled()) {
				ci.vulkanRegisterCheckpoint = &Aftermath::RegisterOrgCheckpoint;
				ci.vulkanDetailedCheckpoints = ci.enableCrashMarkers;
			}
			// The graph binds through descriptor buffers, as on DXVK's device, or update-after-bind descriptor sets on devices without
			// mutable descriptors (Pascal).
			ci.vulkanBindingModels = rhi::vulkan::BindingModel_DescriptorBuffer | rhi::vulkan::BindingModel_DescriptorSets;
			// CS_ORG_VK_QUEUES=<n> plays a driver that offers n queues of each family (1 on Intel).
			if (const auto cap = Switches::Number("CS_ORG_VK_QUEUES"); cap > 0)
				ci.vulkanQueuesPerFamily = static_cast<uint32_t>(cap);
			// CS_ORG_VK_RESOURCE_HEAP=<n> caps the resource heap at n descriptors, down to BasicRHI's minimum. It plays a device whose set
			// layouts hold fewer descriptors than its limits say (65535 on Intel Arc under Mesa).
			if (const auto cap = Switches::Number("CS_ORG_VK_RESOURCE_HEAP"); cap != 0)
				ci.descriptorHeapCapacities.preferredResources = static_cast<uint32_t>(
					std::clamp<std::uint64_t>(cap, ci.descriptorHeapCapacities.minResources, ci.descriptorHeapCapacities.preferredResources));
			// A transfer family with one queue (the RX 9070 XT's) goes to ORG's uploader, and the graph's copies fold into the graphics
			// queue, as on DXVK's device without a spare queue. Without a transfer-only family (RADV's default) the uploader gets a
			// spare compute queue, or the only one, and the graph's compute passes then run on the graphics queue. DCLF's payload, view batches and frame values need the uploader's
			// own queue; on the primary copy queue they wait for it forever and DCLF never draws.
			ci.vulkanSpareSingleCopyQueue = true;
			ci.vulkanCreateHooks = &hooks;
			const auto pipelineCache = PipelineCache::PathFor(rhi::Backend::Vulkan);
			ci.pipelineCachePath = pipelineCache.empty() ? nullptr : pipelineCache.c_str();
			// Use the adapter the game's INI picked, at RendererData +0x00.
			DXGI_ADAPTER_DESC adapter{};
			if (a_adapter && SUCCEEDED(a_adapter->GetDesc(&adapter))) {
				ci.adapterLuid = (static_cast<uint64_t>(static_cast<uint32_t>(adapter.AdapterLuid.HighPart)) << 32) | adapter.AdapterLuid.LowPart;
				ci.requireAdapterLuid = true;
			}
			InstallOrgSwitches();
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

		// ---- Queue access and commands outside the graph ---------------------------------------------------------------------

		/** @brief Guards every access to the device's queues. BasicRHI takes it through its sharing hooks. */
		std::mutex g_queueLock;

		void LockQueue(void*, VkQueue) { g_queueLock.lock(); }
		void UnlockQueue(void*, VkQueue) { g_queueLock.unlock(); }

		/** @brief The back buffer format whose bits a swap chain image of a_format holds: DXGI_FORMAT_UNKNOWN for formats no swap chain takes. */
		DXGI_FORMAT BackBufferFormatOf(rhi::Format a_format)
		{
			switch (a_format) {
			case rhi::Format::R10G10B10A2_UNorm:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case rhi::Format::B8G8R8A8_UNorm:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case rhi::Format::R8G8B8A8_UNorm:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		rhi::Format SwapchainFormat(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return rhi::Format::R10G10B10A2_UNorm;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return rhi::Format::B8G8R8A8_UNorm;
			default:
				return rhi::Format::R8G8B8A8_UNorm;
			}
		}

		// ---- IDXGIDevice1 ----------------------------------------------------------------------------------------------------

		/**
		 * @brief The device handle's IDXGIDevice1. The engine sets frame latency through it, and GetAdapter lets CreateSwapChain find its
		 * factory. Methods the engine does not use fail.
		 */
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
				if (a_riid == __uuidof(ID3D11Device) && g_device && g_device->deviceHandle)
					return g_device->deviceHandle->QueryInterface(a_riid, a_out);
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
				if (!g_device)
					return E_FAIL;
				// A presentation replacement on the submission thread swaps the swap chain under presentLock.
				std::lock_guard guard(g_device->presentLock);
				g_device->frameLatency = a_frames ? a_frames : 3;
				(void)g_device->SetSwapchainLatency();
				logger::info("[ORG native] the engine set the frame latency to {}", g_device->frameLatency);
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* a_frames) override
			{
				if (!a_frames)
					return E_POINTER;
				*a_frames = g_device ? g_device->frameLatency : 3;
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

		GivenHandles g_given;

		HRESULT QueryDxgiDevice(REFIID a_riid, void** a_out)
		{
			return g_device->dxgiDevice->QueryInterface(a_riid, a_out);
		}
	}

	bool Active()
	{
		return g_device != nullptr;
	}

	GivenHandles Given()
	{
		return g_given;
	}

	std::shared_ptr<rhi::DevicePtr> Device()
	{
		return g_device ? g_device->device : nullptr;
	}

	bool OwnedResources()
	{
		return g_device != nullptr;
	}

	std::shared_ptr<org::Runtime> TakeOrgRuntime()
	{
		return g_device ? std::move(g_device->orgRuntime) : nullptr;
	}

	HRESULT CreateDeviceAndSwapChain(IDXGIAdapter* a_adapter, DXGI_SWAP_CHAIN_DESC* a_desc, IDXGISwapChain** a_swapChain, ID3D11Device** a_device,
		D3D_FEATURE_LEVEL* a_featureLevel, ID3D11DeviceContext** a_context)
	{
		if (g_device)
			Fail("a second device", "the game asked for a second D3D11 device; native mode makes one");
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
		// Before anything is made on it: a device without a required feature stops the game here with a message.
		::RenderGraph::RequireDeviceFeatures(state->Rhi());
		state->validation = Switches::On("CS_ORG_NATIVE_VALIDATION");
		if (state->validation)
			logger::info("[ORG native] validation: VK_LAYER_KHRONOS_validation requested (BasicRHI warns above when the layer is missing); its warnings and "
						 "errors are logged as \"Vulkan validation: ...\" lines, drained at every present");
		state->graphics = state->Rhi().GetQueue(rhi::QueueKind::Graphics);
		if (!OnD3D12()) {
			// BasicRHI's queue accesses take one lock.
			if (rhi::vulkan::ShareVulkanDevice(state->Rhi(), rhi::vulkan::QueueSubmissionHooks{ nullptr, &LockQueue, &UnlockQueue, nullptr }) != rhi::Result::Ok)
				Fail("the native device", "BasicRHI could not take the queue lock hooks");
		}
		// ORG's runtime and its external client, the one way to submit work outside the graphs, before the first context call.
		try {
			state->orgRuntime = RenderGraphRuntime::CreateOrgRuntime(*state->device);
		} catch (const std::exception& e) {
			Fail("the native device", fmt::format("ORG's runtime could not be made on it: {}", e.what()));
		}
		if (!state->orgRuntime)
			Fail("the native device", "ORG's runtime could not be made on it");
		::RenderGraph::ExternalWork::Start(state->orgRuntime, state->Rhi());
		if (!state->immediate.Init(state->Rhi()))
			Fail("the native device", "the context's timeline or descriptor heaps could not be made");

		// Native mode never takes exclusive fullscreen.
		state->window = a_desc->OutputWindow;
		state->format = BackBufferFormat(a_desc->BufferDesc.Format);
		state->swapchainFormat = SwapchainFormat(a_desc->BufferDesc.Format);
		state->bufferCount = (std::max)(a_desc->BufferCount, 2u);
		state->width = a_desc->BufferDesc.Width;
		state->height = a_desc->BufferDesc.Height;
		if (!state->width || !state->height) {
			RECT client{};
			::GetClientRect(state->window, &client);
			state->width = (std::max)(static_cast<uint32_t>(client.right - client.left), 1u);
			state->height = (std::max)(static_cast<uint32_t>(client.bottom - client.top), 1u);
		}
		rhi::SwapchainDesc swapchainDesc{};
		swapchainDesc.hwnd = state->window;
		swapchainDesc.width = state->width;
		swapchainDesc.height = state->height;
		swapchainDesc.format = state->swapchainFormat;
		swapchainDesc.bufferCount = state->bufferCount;
		swapchainDesc.allowTearing = true;
		// DLSS-G attaches to every swap chain made while it is loaded, and this one has no presentation layer.
		Streamline::GetSingleton()->UnloadDLSSGBeforeFirstSwapchain();
		rhi::SwapchainPtr swapchain;
		if (state->Rhi().CreateSwapchain(swapchainDesc, swapchain) != rhi::Result::Ok || !swapchain)
			Fail("the native swap chain", "BasicRHI could not create a swap chain on the game's window");
		// A surface without the format asked for gets another (NVIDIA's X11 has no 10-bit format at 24-bit depth). kFRAMEBUFFER takes
		// the images' format, since the present copies it bit for bit: a 10-bit frame copied into 8-bit images shows as noise.
		if (const rhi::Format images = swapchain->ImageFormat(); images != rhi::Format::Unknown && images != state->swapchainFormat) {
			const DXGI_FORMAT substitute = BackBufferFormatOf(images);
			if (substitute == DXGI_FORMAT_UNKNOWN)
				Fail("the native swap chain", fmt::format("its images have BasicRHI format {}, which no back buffer format matches", static_cast<int>(images)));
			logger::warn("[ORG native] the surface has no DXGI format {} entry; the swap chain and kFRAMEBUFFER take DXGI format {}",
				static_cast<int>(state->format), static_cast<int>(substitute));
			state->substitutedFormat = state->format;
			state->format = substitute;
			state->swapchainFormat = images;
		}
		// HDR Display switches the colour space later.
		// The presenter owns the swap chain from here.
		if (!state->MakePresenter(std::move(swapchain), state->width, state->height, state->bufferCount))
			Fail("the native swap chain", "the present's timeline could not be made");
		(void)ConfigureSwapchain(state->presenter->Swapchain().Get(), { .hdr = false, .maximumFrameLatency = state->frameLatency });
		state->PublishPresentation(0, false);
		state->framePresentation = state->adoptedPresentation;
		g_device = state;
		if (!state->MakeBackBuffer())
			Fail("the native back buffer", "BasicRHI could not make it (see the [ORG native] line above)");
		auto& presentSwapchain = state->presenter->Swapchain();
		const auto caps = presentSwapchain->Caps();
		Stage("swap chain", fmt::format("{} {}x{} DXGI format {}, {} images, tearing {}, HDR10 {}; the game asked for {} ({})", ::RenderGraph::Backend::Name(::RenderGraph::Backend::Active()), state->width, state->height,
								static_cast<int>(state->format), presentSwapchain->ImageCount(), caps.tearing,
								presentSwapchain->IsColorSpaceSupported(rhi::SwapchainColorSpace::Hdr10St2084), a_desc->Windowed ? "windowed" : "fullscreen",
								static_cast<int>(a_desc->BufferDesc.Format)));

		// Every call on these handles is a native service or a tripwire.
		Tripwire::NativeServices services{};
		services.createTexture1D = &CreateTexture1D;
		services.createTexture2D = &CreateTexture2D;
		services.createTexture3D = &CreateTexture3D;
		services.createBuffer = &CreateBuffer;
		services.nameResource = &NameResource;
		services.queryDxgiDevice = &QueryDxgiDevice;
		services.present = &SwapChainPresent;
		services.getBuffer = &SwapChainGetBuffer;
		services.resizeBuffers = &SwapChainResizeBuffers;
		services.getDesc = &SwapChainGetDesc;
		services.getContainingOutput = &SwapChainGetContainingOutput;
		services.checkFeatureSupport = &CheckFeatureSupport;
		services.checkFormatSupport = &CheckFormatSupport;
		services.map = &ContextMap;
		services.unmap = &ContextUnmap;
		services.updateSubresource = &ContextUpdateSubresource;
		services.copyResource = &ContextCopyResource;
		services.copySubresourceRegion = &ContextCopySubresourceRegion;
		services.generateMips = &ContextGenerateMips;
		services.clearRenderTargetView = &ContextClearRenderTargetView;
		services.clearUnorderedAccessViewUint = &ContextClearUnorderedAccessViewUint;
		services.clearUnorderedAccessViewFloat = &ContextClearUnorderedAccessViewFloat;
		services.clearDepthStencilView = &ContextClearDepthStencilView;
		services.queryContext = &ContextQueryInterface;
		services.end = &ContextEnd;
		services.getData = &ContextGetData;
		Tripwire::SetNativeServices(services);
		state->dxgiDevice.attach(new DxgiDevice());

		auto device = Tripwire::CreateDevice({ .name = "Engine::Device (native)" });
		auto context = Tripwire::CreateDeviceContext({ .name = "Engine::ImmediateContext (native)" });
		Tripwire::PairDeviceAndContext(device.get(), context.get());
		DXGI_SWAP_CHAIN_DESC handleDesc{};
		state->FillDesc(handleDesc);
		auto swapChain = Tripwire::CreateSwapChain(handleDesc, { .name = "Engine::SwapChain (native)" });
		state->deviceHandle = device.get();
		Tripwire::InstallNativeDevice(device.get(), context.get());
		Tripwire::KeepEngineObject(swapChain.get());
		PluginPresents::NoteMade(swapChain.get());

		g_given = { device.get(), context.get(), swapChain.get() };
		*a_device = device.detach();
		*a_context = context.detach();
		*a_swapChain = swapChain.detach();
		if (a_featureLevel)
			*a_featureLevel = D3D_FEATURE_LEVEL_11_1;
		Stage("handles", fmt::format("the engine gets native handles: device {}, context {}, swap chain {}", fmt::ptr(g_given.device), fmt::ptr(g_given.context),
							 fmt::ptr(g_given.swapChain)));
		return S_OK;
	}

	rhi::QueueProgress GraphicsProgress()
	{
		return g_device && g_device->graphics ? g_device->graphics.Progress() : rhi::QueueProgress{};
	}

	std::string DescribePresentation()
	{
		auto* device = g_device;
		if (!device || !device->presenter || !device->presenter->Swapchain() || !OnD3D12())
			return {};
		std::string text = fmt::format("presents {} queued, {} done", device->queuedPresents.load(std::memory_order_relaxed),
			device->donePresents.load(std::memory_order_relaxed));
		rhi::D3D12SwapchainInfo info{};
		if (!rhi::QueryNativeSwapchain(device->presenter->Swapchain().Get(), rhi::RHI_IID_D3D12_SWAPCHAIN, &info, sizeof(info)))
			return text;
		auto* chain = static_cast<IDXGISwapChain3*>(info.swapchain);
		if (!chain)
			return text;
		UINT last = 0;
		if (SUCCEEDED(chain->GetLastPresentCount(&last)))
			text += fmt::format("; DXGI last present count {}", last);
		// The presents the display has taken: frozen counts with presents queued mean the flip queue holds the frames.
		DXGI_FRAME_STATISTICS stats{};
		if (const HRESULT hr = chain->GetFrameStatistics(&stats); SUCCEEDED(hr))
			text += fmt::format(", frame statistics: present {} refresh {} sync refresh {}", stats.PresentCount, stats.PresentRefreshCount,
				stats.SyncRefreshCount);
		else
			text += fmt::format(", frame statistics unavailable (0x{:08X})", static_cast<std::uint32_t>(hr));
		// A test present shows nothing and returns DXGI_STATUS_OCCLUDED when the window cannot be seen.
		const HRESULT test = chain->Present(0, DXGI_PRESENT_TEST);
		text += fmt::format(", test present 0x{:08X}", static_cast<std::uint32_t>(test));
		if (device->window)
			text += fmt::format(", window {}{}", IsIconic(device->window) ? "minimized" : "shown",
				GetForegroundWindow() == device->window ? " in the foreground" : " in the background");
		return text;
	}

	uint64_t AdapterLuid()
	{
		return g_adapterLuid;
	}

	bool DescribeVulkanDevice(DxvkOrgInteropDeviceInfo& a_info)
	{
		if (!g_device || OnD3D12())
			return false;
		const auto device = g_device->Rhi();
		a_info = {};
		a_info.version = DXVK_ORG_INTEROP_VERSION;
		a_info.getInstanceProcAddr = LoaderProc();
		a_info.instance = rhi::vulkan::get_instance(device);
		a_info.instanceApiVersion = rhi::vulkan::get_api_version(device);
		a_info.physicalDevice = rhi::vulkan::get_physical_device(device);
		a_info.device = rhi::vulkan::get_device(device);
		a_info.graphicsQueue = rhi::vulkan::get_queue(g_device->graphics);
		a_info.graphicsQueueFamily = rhi::vulkan::get_queue_family_index(g_device->graphics);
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
		// DXVK takes the lock BasicRHI takes around every queue access.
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
		if (!g_device)
			return;
		RenderGraphRuntime::Get().DrainSubmissions("the window closing", true);
		std::lock_guard guard(g_device->presentLock);
		g_device->WaitPresents();
		g_device->presenter->MarkLost();  // nothing more is presented
		logger::info("[ORG native] the window closes: presents stopped after {} frames", g_device->presenter->Presents());
	}
}
