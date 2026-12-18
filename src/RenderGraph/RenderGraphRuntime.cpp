// RenderGraphRuntime's setup and teardown: the device features DXVK is asked for, Initialize and its steps (the device,
// the graph host, its epochs and build manager, the shader compiler), Shutdown, and the runtime's state accessors.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include <rhi_memcheck.h>
#include <OpenRenderGraph/Host/EpochBuilds.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostFramePlacement.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/RenderGraph/LateRecording.h>
#include <Render/RenderGraph/RenderGraphTypes.h>

#include "RenderGraphRuntimeInternal.h"
#include "RenderGraph/DeviceFeatures.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/PassSizes.h"
#include "RenderGraph/Relocation/MoveLoad.h"

namespace
{
	// The loader BasicRHI's volk loaded. CS does not use volk's globals.
	PFN_vkGetInstanceProcAddr LoaderProcAddr()
	{
		static const auto s_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(::GetProcAddress(::LoadLibraryW(L"vulkan-1.dll"), "vkGetInstanceProcAddr"));
		return s_proc;
	}
}

namespace
{
	// Features BasicRHI needs beyond DXVK's own. The graph uses descriptor buffers, since VK_EXT_descriptor_heap rendered DLSS black on NVIDIA,
	// or update-after-bind descriptor sets on devices without mutable descriptors (Pascal). A device grants what it supports, and BasicRHI
	// adopts the model whose features it finds enabled.
	// vulkanMemoryModelDeviceScope is needed because DXVK enables vulkanMemoryModel, which makes DXC's device-scope atomics invalid without it.
	constexpr DxvkOrgInteropFeature kRequestedFeatures[] = {
		{ VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, "descriptorBuffer" },
		{ VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME, "mutableDescriptorType" },
		// The descriptor-buffer model's heap sets are variable-count bindings (a bound heap need only cover its own capacity).
		{ nullptr, "descriptorBindingVariableDescriptorCount" },
		// The descriptor-sets model: one update-after-bind binding per descriptor kind, indexed non-uniformly.
		{ nullptr, "descriptorBindingStorageImageUpdateAfterBind" },
		{ nullptr, "descriptorBindingStorageBufferUpdateAfterBind" },
		{ nullptr, "descriptorBindingUniformTexelBufferUpdateAfterBind" },
		{ nullptr, "descriptorBindingStorageTexelBufferUpdateAfterBind" },
		{ nullptr, "shaderSampledImageArrayNonUniformIndexing" },
		{ nullptr, "shaderStorageImageArrayNonUniformIndexing" },
		{ nullptr, "shaderStorageBufferArrayNonUniformIndexing" },
		{ nullptr, "shaderUniformTexelBufferArrayNonUniformIndexing" },
		{ nullptr, "shaderStorageTexelBufferArrayNonUniformIndexing" },
		{ nullptr, "vulkanMemoryModelDeviceScope" },
		// FidelityFX's Vulkan backend barriers a depth-stencil image with the depth aspect alone. That is valid only with
		// separateDepthStencilLayouts, and AMD backs the game's D24S8 depth with D32_SFLOAT_S8_UINT (VUID-VkImageMemoryBarrier-image-03320).
		{ nullptr, "separateDepthStencilLayouts" },
		{ VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, "deviceGeneratedCommands" },
		// Per-pipeline robustness. BasicRHI drops DXVK's robustness2 bounds checks on the graph's pipelines
		// (BASICRHI_VK_PIPELINE_ROBUSTNESS). Optional: without it the graph keeps the device's robustness.
		{ VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME, "pipelineRobustness" },
	};

	// What DXVK takes from the device's descriptor budgets, for BasicRHI's limit checks.
	// DXVK keeps up to DxvkSamplerPool::MaxSamplerCount samplers alive, with a descriptor each.
	constexpr uint32_t kDxvkSamplerPoolSize = 2048;
	// DxvkResourceDescriptorHeap::addRanges uses 8 MiB per resource descriptor buffer on 64-bit. One buffer is the steady state.
	constexpr VkDeviceSize kDxvkResourceDescriptorBufferBytes = 8ull << 20;

	// DXVK's sampler descriptor buffer size. Estimated from samplerDescriptorSize, since the exact size needs a device.
	// 0 when the device lacks VK_EXT_descriptor_buffer.
	VkDeviceSize DxvkSamplerDescriptorBufferBytes(PFN_vkGetInstanceProcAddr a_getInstanceProcAddr, VkInstance a_instance,
		VkPhysicalDevice a_physicalDevice)
	{
		const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
			a_getInstanceProcAddr(a_instance, "vkEnumerateDeviceExtensionProperties"));
		const auto getProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
			a_getInstanceProcAddr(a_instance, "vkGetPhysicalDeviceProperties2"));
		if (!enumerate || !getProperties2)
			return 0;
		uint32_t count = 0;
		if (enumerate(a_physicalDevice, nullptr, &count, nullptr) != VK_SUCCESS)
			return 0;
		std::vector<VkExtensionProperties> extensions(count);
		if (enumerate(a_physicalDevice, nullptr, &count, extensions.data()) != VK_SUCCESS)
			return 0;
		// A structure of an extension the device lacks must not be chained into the query.
		const bool supported = std::any_of(extensions.begin(), extensions.begin() + count, [](const VkExtensionProperties& a_ext) {
			return std::strcmp(a_ext.extensionName, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) == 0;
		});
		if (!supported)
			return 0;
		VkPhysicalDeviceDescriptorBufferPropertiesEXT descriptorBuffer{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT };
		VkPhysicalDeviceProperties2 properties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
		properties.pNext = &descriptorBuffer;
		getProperties2(a_physicalDevice, &properties);
		const VkDeviceSize bytes = VkDeviceSize(kDxvkSamplerPoolSize) * descriptorBuffer.samplerDescriptorSize;
		const VkDeviceSize alignment = std::max<VkDeviceSize>(descriptorBuffer.descriptorBufferOffsetAlignment, 1);
		return Util::AlignUp(bytes, alignment);
	}

	// The binding requirements BasicRHI checks the device with. Negotiation and adoption must use the same ones.
	rhi::vulkan::BindingRequirements GraphBindingRequirements(PFN_vkGetInstanceProcAddr a_getInstanceProcAddr, VkInstance a_instance,
		VkPhysicalDevice a_physicalDevice)
	{
		rhi::vulkan::BindingRequirements requirements{};
		requirements.heapCapacities = rhi::DescriptorHeapCapacities{};
		// DXVK's sampler pool shares maxSamplerAllocationCount with the samplers BasicRHI creates on the descriptor-buffer model.
		requirements.hostSamplerObjects = kDxvkSamplerPoolSize;
		requirements.hostResourceDescriptorBufferBytes = kDxvkResourceDescriptorBufferBytes;
		requirements.hostSamplerDescriptorBufferBytes = DxvkSamplerDescriptorBufferBytes(a_getInstanceProcAddr, a_instance, a_physicalDevice);
		return requirements;
	}

	// Called inside DXVK's device creation, before the VkDevice exists. Must not call into D3D11 or DXVK, nor throw.
	uint32_t NegotiateBindingModel(void*, VkInstance a_instance, VkPhysicalDevice a_physicalDevice,
		PFN_vkGetInstanceProcAddr a_getInstanceProcAddr, uint32_t a_dxvkPreferredModel) noexcept
	{
		try {
			const rhi::vulkan::BindingRequirements requirements = GraphBindingRequirements(a_getInstanceProcAddr, a_instance, a_physicalDevice);
			const auto report = rhi::vulkan::EvaluateBindingModels(a_getInstanceProcAddr, a_instance, a_physicalDevice, requirements);
			const auto modelNames = [](uint32_t a_mask) {
				std::string names;
				if (a_mask & rhi::vulkan::BindingModel_DescriptorHeap)
					names += "descriptor heap";
				if (a_mask & rhi::vulkan::BindingModel_DescriptorBuffer)
					names += names.empty() ? "descriptor buffer" : ", descriptor buffer";
				if (a_mask & rhi::vulkan::BindingModel_DescriptorSets)
					names += names.empty() ? "descriptor sets" : ", descriptor sets";
				return names.empty() ? std::string("none") : names;
			};
			logger::info("[ORG] Binding model negotiation: DXVK prefers {}, BasicRHI supports {}",
				a_dxvkPreferredModel ? modelNames(a_dxvkPreferredModel) : std::string("legacy descriptor sets"), modelNames(report.supportedModels));
			for (const auto& check : report.checks)
				logger::info("[ORG]   {}", check);
			logger::info("[ORG] Shader-visible heap capacities: descriptor heap {} / {}, descriptor buffer {} / {}, descriptor sets {} / {} (CBV/SRV/UAV / "
						 "sampler; 0: unsupported)",
				report.heapModelResources, report.heapModelSamplers, report.bufferModelResources, report.bufferModelSamplers, report.setsModelResources,
				report.setsModelSamplers);
			// Descriptor buffers, or sets of the graph's own beside DXVK's legacy sets (kRequestedFeatures).
			return report.supportedModels & (rhi::vulkan::BindingModel_DescriptorBuffer | rhi::vulkan::BindingModel_DescriptorSets);
		} catch (...) {
			return 0;
		}
	}

	// A feature struct in the chain the device was created with (DxvkOrgInteropDeviceInfo::enabledFeatures), or null.
	template <class T>
	const T* FindFeatures(const VkPhysicalDeviceFeatures2* a_chain, VkStructureType a_type)
	{
		for (auto* s = a_chain ? static_cast<const VkBaseInStructure*>(a_chain->pNext) : nullptr; s; s = s->pNext)
			if (s->sType == a_type)
				return reinterpret_cast<const T*>(s);
		return nullptr;
	}

	// ConfigureFrame's segments (their values) as the epochs they run as.
	std::vector<std::uint32_t> EpochsOf(const std::vector<std::uint32_t>& a_segments)
	{
		std::vector<std::uint32_t> epochs;
		epochs.reserve(a_segments.size());
		for (const auto segment : a_segments)
			epochs.push_back(RenderGraphRuntime::EpochOf(static_cast<RenderGraphRuntime::Segment>(segment)));
		return epochs;
	}


	bool HasExtension(const DxvkOrgInteropDeviceInfo& a_info, const char* a_name)
	{
		for (uint32_t i = 0; i < a_info.enabledExtensionCount; ++i)
			if (a_info.enabledExtensions[i] && std::strcmp(a_info.enabledExtensions[i], a_name) == 0)
				return true;
		return false;
	}
}

namespace
{
	// Written once the device is described. Shader compiles read it on any thread.
	std::atomic<std::uint32_t> adoptedVendorId{ 0 };

	// The device's description for reports (Describe).
	std::mutex describedDeviceMutex;
	RenderGraphRuntime::DeviceDescription describedDevice;

	void SetDescribedDevice(RenderGraphRuntime::DeviceDescription a_description)
	{
		std::lock_guard lock(describedDeviceMutex);
		describedDevice = std::move(a_description);
	}

	/** @brief A Vulkan driver version as its vendor packs it: NVIDIA 10.8.8.6, the others Vulkan's packing. */
	std::string VulkanDriverText(std::uint32_t a_vendor, std::uint32_t a_driver)
	{
		return a_vendor == 0x10DE ? fmt::format("{}.{:02}", a_driver >> 22, (a_driver >> 14) & 0xFF) :
		                            fmt::format("{}.{}.{}", VK_API_VERSION_MAJOR(a_driver), VK_API_VERSION_MINOR(a_driver), VK_API_VERSION_PATCH(a_driver));
	}

	void DescribeVulkanDevice(const VkPhysicalDeviceProperties& a_properties, const char* a_backend)
	{
		RenderGraphRuntime::DeviceDescription description;
		description.backend = a_backend;
		description.name = a_properties.deviceName;
		description.vendorId = a_properties.vendorID;
		description.deviceId = a_properties.deviceID;
		description.driverVersion = a_properties.driverVersion;
		description.driver = VulkanDriverText(a_properties.vendorID, a_properties.driverVersion);
		description.apiVersion = a_properties.apiVersion;
		description.timestampPeriodNs = a_properties.limits.timestampPeriod;
		SetDescribedDevice(std::move(description));
	}
}

std::uint32_t RenderGraphRuntime::VendorId()
{
	return adoptedVendorId.load(std::memory_order_relaxed);
}

RenderGraphRuntime::DeviceDescription RenderGraphRuntime::Describe()
{
	std::lock_guard lock(describedDeviceMutex);
	return describedDevice;
}

bool RenderGraph::AnchorPassesRecordOnWorker()
{
	static const bool onWorker = !Switches::Off("CS_ORG_LATE_RECORD_ANCHORS");
	return onWorker;
}

namespace RenderGraph::RuntimeDetail
{
	void FaultIsFatal(std::string_view a_what)
	{
		RenderGraph::Fatal(fmt::format("the render graph in {}", RenderGraph::Engine::Native::Requested() ? "native mode" : "guest mode"),
			fmt::format("{}. Graph mode has no D3D11 path, so the game stops. Send CommunityShaders.log to the developers, or set CS_ORG=0 to play "
						"without the render graph.",
				a_what));
	}
}

RenderGraphRuntime& RenderGraphRuntime::Get()
{
	static RenderGraphRuntime s_runtime;
	return s_runtime;
}

void RenderGraphRuntime::RequestDeviceFeatures(HMODULE a_dxvkD3D11)
{
	// CS_ORG=features requests the interop device features without the graph, to separate their side effects.
	if (!RenderGraph::Mode::Graph() && !RenderGraph::Mode::OrgFeaturesOnly())
		return;
	// The shared table resolves the same module.
	static_cast<void>(a_dxvkD3D11);
	const auto& dxvk = DxvkExports::Get();
	// Graph mode has both: DxvkLoader stops it without them. CS_ORG=features and VR may run on a DXVK without them.
	if (!dxvk.requestDeviceFeatures || !dxvk.setBindingModelCallback)
		return;
	const DxvkOrgInteropFeatureRequest desc{ DXVK_ORG_INTEROP_VERSION, static_cast<uint32_t>(std::size(kRequestedFeatures)), kRequestedFeatures };
	if (FAILED(dxvk.requestDeviceFeatures(&desc)))
		logger::warn("[ORG] DXVK rejected the render graph device feature request");
	// Push descriptors: on the descriptor-sets model BasicRHI binds constant buffers as uniform buffers in a push descriptor set
	// (bound uniform buffers). Without them those are heap storage buffers, which nearly doubled DCLF's main pass on Maxwell.
	// DXVK has no table entry for the extension, so it is asked for by name.
	if (dxvk.requestDeviceExtensions) {
		const char* const extensions[] = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
		if (FAILED(dxvk.requestDeviceExtensions(static_cast<uint32_t>(std::size(extensions)), extensions)))
			logger::warn("[ORG] DXVK rejected the request for {}", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
	}
	const DxvkOrgInteropBindingModelNegotiation negotiation{ DXVK_ORG_BINDING_MODEL_NEGOTIATION_VERSION, &NegotiateBindingModel, nullptr };
	if (FAILED(dxvk.setBindingModelCallback(&negotiation)))
		logger::warn("[ORG] DXVK rejected the render graph's binding model callback");
}

std::shared_ptr<org::Runtime> RenderGraphRuntime::CreateOrgRuntime(const rhi::DevicePtr& a_device)
{
	// Diagnostic: CS_ORG_ALIAS_LOG=1 logs every alias plan's placements, ranks and exclusions.
	if (Switches::Equals("CS_ORG_ALIAS_LOG", "1")) {
		auto settings = org::runtime::GetOpenRenderGraphSettings();
		settings.autoAliasEnableLogging = true;
		org::runtime::SetOpenRenderGraphSettings(settings);
	}
	// Diagnostic: CS_ORG_AUTO_ALIAS=0 places every transient in its own memory (AutoAliasMode::Off); manual pools still alias.
	if (Switches::Off("CS_ORG_AUTO_ALIAS")) {
		auto settings = org::runtime::GetOpenRenderGraphSettings();
		settings.autoAliasMode = 0;
		org::runtime::SetOpenRenderGraphSettings(settings);
		logger::info("[ORG] automatic transient aliasing off (CS_ORG_AUTO_ALIAS=0)");
	}
	// CS_ORG_PASS_STATISTICS=0: no pass timestamps and no readback of them. The statistics take this when the runtime below creates them.
	// On in every build: while the profiler is idle the kept recordings write no timestamps (FollowProfilerTimestamps), and the
	// performance overlay's pass graph needs them.
	const bool passStatistics = !Switches::Off("CS_ORG_PASS_STATISTICS");
	if (!passStatistics) {
		auto settings = org::runtime::GetOpenRenderGraphSettings();
		settings.collectPassStatistics = false;
		settings.collectPipelineStatistics = false;
		org::runtime::SetOpenRenderGraphSettings(settings);
		logger::info("[ORG] no pass timestamps (CS_ORG_PASS_STATISTICS=0)");
	}
	if (globals::profiler)
		globals::profiler->SetGraphGpuTimes(passStatistics);
	// The runtime's first run capacity. Its per-lease lists grow past it. ORG's tasks run on CS's executor.
	// A failure deep in ORG's services (an unmapped staging page, the uploader's thread stopping) is fatal.
	return org::Runtime::Create({ .device = a_device.Get(),
		.backend = RenderGraph::Backend::Active(),
		.slots = kRunCapacity,
		.tasks = RenderGraph::Frame::OrgTaskService(),
		.onError = RenderGraph::FatalHandler("ORG runtime") });
}

bool RenderGraphRuntime::Initialize()
{
	if (impl)
		return true;
	if (attempted)
		return false;
	attempted = true;
	// OMS's programs read CS's shader folder, backend, compiler and defines through it, before any program loads.
	RenderGraph::Programs::InstallEnvironment();
	// A kept recording tells its sizes only while it is made.
	RenderGraph::PassSizes::Install();

	auto disable = [&](std::string a_reason) {
		disabledReason = std::move(a_reason);
		logger::info("[ORG] Render graph disabled: {}", disabledReason);
		impl.reset();
		if (RenderGraph::Mode::Graph())
			FaultIsFatal(fmt::format("it could not start ({})", disabledReason));
		return false;
	};

	if (!RenderGraph::Mode::Graph())
		return disable(fmt::format("the graphics mode is {}", RenderGraph::Mode::Name(RenderGraph::Mode::Current())));
	// The frame's epochs come from Drawcall Limit Fix's schedule. The runtime has no orders of its own.
	if (!frameConfigured)
		return disable("Drawcall Limit Fix did not configure the frame's epochs (it did not install: CS_DCLF=0 or an unsupported game)");
	// CS_ORG_NATIVE=1 uses native mode's device and no DXVK. Epochs submit straight to its queues, with no stream or queue boundaries.
	const bool native = RenderGraph::Engine::Native::Active();
	if (!native && !DxvkLoader::IsLoaded())
		return disable("DXVK is not loaded (native D3D11)");

	HMODULE d3d11 = native ? nullptr : ::GetModuleHandleW(L"dxvk_d3d11.dll");
	// Native mode resolves nothing from DXVK.
	static const DxvkExports noDxvk{};
	const auto& dxvk = native ? noDxvk : DxvkExports::Get();
	auto state = std::make_unique<Impl>();
	DxvkOrgInteropDeviceInfo info{};
	info.version = DXVK_ORG_INTEROP_VERSION;
	if (native) {
		if (!DescribeNativeDevice(state, disable))
			return false;
	} else {
		if (!ResolveGuestDevice(dxvk, state, info, disable))
			return false;
		if (!AdoptGuestDevice(state, info, disable))
			return false;
		// Native mode checked its device when it made it.
		RenderGraph::RequireDeviceFeatures(state->device->Get());
	}
	// CS_SUBMIT_TRACE=<file> turns on BasicRHI's submission trace before any list is recorded, so every kept list is named.
	if (Switches::IsSet("CS_SUBMIT_TRACE"))
		rhi::submittrace::Enable(true);
	if ((*state->device)->CreateTimeline(state->nativeTimelines, 0, "CS native timeline lookup") != rhi::Result::Ok || !state->nativeTimelines)
		return disable("BasicRHI could not create a timeline on DXVK's Vulkan device");

	if (!MakeGraphHost(state, disable))
		return false;
	InstallHostCallbacks(state);
	if (!ConfigureAsyncEpochs(state, disable))
		return false;
	MakeBuildManager(state);
	Activate(state, info, d3d11);
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	StartShaderCompiler(d3d11);
#endif
	if (impl->native)
		RenderGraph::Engine::Native::OnShaderCompilerReady();
	IndirectCommandsFeatureInfo indirect{};
	if ((*impl->device)->QueryFeatureInfo(&indirect.header) == rhi::Result::Ok) {
		logger::info("[ORG] Indirect commands: generated commands {}, index buffer arguments {}, pipeline sets {} (up to {} pipelines); game resource imports {}",
			indirect.constantArguments, indirect.indexBufferArguments, indirect.pipelineSets, indirect.maxPipelineSetCount,
			impl->native ? "native" : "pinless (relocations followed)");
	}
	return true;
}

bool RenderGraphRuntime::DescribeNativeDevice(std::unique_ptr<Impl>& state, const std::function<bool(std::string)>& disable)
{
	state->native = true;
	state->device = RenderGraph::Engine::Native::Device();
	if (!state->device || !*state->device)
		return disable("native mode (CS_ORG_NATIVE=1) has no BasicRHI device");
	if (RenderGraph::Backend::IsD3D12()) {
		// The vendor, for the shaders' workarounds (CS_GPU_AMD) and the reports, from BasicRHI's adapter description.
		AdapterFeatureInfo adapter{};
		if ((*state->device)->QueryFeatureInfo(&adapter.header) == rhi::Result::Ok) {
			adoptedVendorId.store(adapter.vendorId, std::memory_order_relaxed);
			DeviceDescription description;
			description.backend = "d3d12 (native)";
			description.name = adapter.name;
			description.vendorId = adapter.vendorId;
			description.deviceId = adapter.deviceId;
			description.dedicatedVideoMemory = adapter.dedicatedVideoMemory;
			SetDescribedDevice(std::move(description));
			logger::info("[RenderGraph] D3D12 device (native mode): {} (vendor {:#06x}, device {:#06x})", adapter.name, adapter.vendorId, adapter.deviceId);
		}
	} else if (const auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
				   LoaderProcAddr()(rhi::vulkan::get_instance(state->device->Get()), "vkGetPhysicalDeviceProperties"))) {
		VkPhysicalDeviceProperties properties{};
		getProperties(rhi::vulkan::get_physical_device(state->device->Get()), &properties);
		adoptedVendorId.store(properties.vendorID, std::memory_order_relaxed);
		DescribeVulkanDevice(properties, "vulkan (native)");
		logger::info("[RenderGraph] Vulkan device (native mode): {} (vendor {:#06x}, device {:#06x}), Vulkan {}.{}.{}", properties.deviceName, properties.vendorID,
			properties.deviceID, VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion), VK_API_VERSION_PATCH(properties.apiVersion));
	}
	RenderGraph::Engine::Native::Stage("render graph", "the graph host runs natively on BasicRHI's device (epochs submit directly)");
	return true;
}

bool RenderGraphRuntime::ResolveGuestDevice(const DxvkExports& dxvk, std::unique_ptr<Impl>& state, DxvkOrgInteropDeviceInfo& info, const std::function<bool(std::string)>& disable)
{
	// DxvkLoader stops graph mode on a DXVK without every export. This covers VR, where the graph may start outside graph mode.
	if (const auto missing = dxvk.Missing(); !missing.empty())
		return disable(fmt::format("the DXVK build lacks exports the render graph needs ({})", missing));
	auto getInfo = dxvk.getInteropDeviceInfo;
	state->createBufferFromVkBuffer = dxvk.createBufferFromVkBuffer;
	state->setTeardownCallback = dxvk.setDeviceTeardownCallback;
	// Graph textures that D3D11 still reads (GraphResources' exports), and engine textures made on graph images (Engine/Textures).
	state->createTextureFromVkImage = dxvk.createTextureFromVkImage;
	state->createTextureFromVkImageWithData = dxvk.createTextureFromVkImageWithData;
	// Game resources for the graph (Drawcall Limit Fix).
	state->getResourceInfo = dxvk.getInteropResourceInfo;
	state->getResourceInfos = dxvk.getInteropResourceInfos;
	state->trackResources = dxvk.trackInteropResources;
	state->untrackResources = dxvk.untrackInteropResources;
	// Recordings into DXVK's own command buffer (EmitCommands, the in-stream epochs).
	state->emitExternalCommands = dxvk.emitExternalCommands;
	// In-stream epochs, recorded on DXVK's CS thread once the submission thread finished them.
	state->emitDeferredExternalCommands = dxvk.emitDeferredExternalCommands;
	state->lockQueueSubmissions = dxvk.lockQueueSubmissions;
	// Graph submissions in DXVK's command stream.
	state->enqueueSubmission = dxvk.enqueueInteropSubmission;
	state->enqueueSubmissions = dxvk.enqueueInteropSubmissions;

	auto d3dDevice = globals::d3d::device;
	if (!d3dDevice || FAILED(d3dDevice->QueryInterface(__uuidof(IDXGIVkInteropDevice), state->interop.put_void())))
		return disable("IDXGIVkInteropDevice is unavailable");

	// Resting layouts keep imported images in DXVK's own layouts instead of GENERAL, which keeps compression on AMD's Windows driver.
	// They need external home states too.
	{
		if (FAILED(dxvk.setInteropOptions(d3dDevice, DXVK_ORG_INTEROP_RESTING_LAYOUTS)))
			return disable("DXVK rejected resting layouts for imported images (dxvkSetInteropOptions)");
		logger::info("[ORG] imported images rest in DXVK's layouts");
	}

	if (FAILED(getInfo(d3dDevice, &info)))
		return disable("DXVK could not describe its Vulkan device");
	// The device, once, ahead of any reason the graph is disabled: a report from another machine is read against it.
	if (const auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(info.getInstanceProcAddr(info.instance, "vkGetPhysicalDeviceProperties"))) {
		VkPhysicalDeviceProperties properties{};
		getProperties(info.physicalDevice, &properties);
		adoptedVendorId.store(properties.vendorID, std::memory_order_relaxed);
		DescribeVulkanDevice(properties, "vulkan (DXVK's device)");
		const auto driverText = VulkanDriverText(properties.vendorID, properties.driverVersion);
		logger::info("[RenderGraph] Vulkan device: {} (vendor {:#06x}, device {:#06x}), driver {}, Vulkan {}.{}.{}, {} extensions enabled", properties.deviceName,
			properties.vendorID, properties.deviceID, driverText, VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
			VK_API_VERSION_PATCH(properties.apiVersion), info.enabledExtensionCount);
	}
	// BasicRHI runs on DXVK's negotiated model, descriptor buffers with mutable descriptors, or, while DXVK runs on legacy sets, on
	// update-after-bind sets of its own (the features below, which BasicRHI's adoption checks in full).
	const auto* bufferFeatures = FindFeatures<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(info.enabledFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT);
	const auto* mutableFeatures = FindFeatures<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>(info.enabledFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT);
	const bool onBuffers = HasExtension(info, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) && HasExtension(info, VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME) &&
	                       bufferFeatures && bufferFeatures->descriptorBuffer && mutableFeatures && mutableFeatures->mutableDescriptorType;
	const auto* vk12 = FindFeatures<VkPhysicalDeviceVulkan12Features>(info.enabledFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
	const bool onSets = !onBuffers && vk12 && vk12->descriptorBindingStorageImageUpdateAfterBind && vk12->descriptorBindingStorageBufferUpdateAfterBind &&
	                    vk12->descriptorBindingUniformTexelBufferUpdateAfterBind && vk12->descriptorBindingStorageTexelBufferUpdateAfterBind &&
	                    vk12->shaderStorageBufferArrayNonUniformIndexing && vk12->shaderStorageTexelBufferArrayNonUniformIndexing;
	// Without either, the required features check after adoption names what is missing. The one cause seen in practice is named
	// here, since that check cannot see it.
	if (!onBuffers && !onSets && ::GetModuleHandleW(L"renderdoc.dll"))
		return disable("DXVK runs on legacy descriptor sets: RenderDoc is loaded, and its DXVK capture config turns off descriptor buffers, which the "
					   "render graph needs. Turn off RenderDoc capture to use the render graph.");
	if (onBuffers || onSets)
		logger::info("[ORG] Binding model: {}", onBuffers ? "descriptor buffer (VK_EXT_descriptor_buffer + VK_EXT_mutable_descriptor_type)" :
		                                                    "update-after-bind descriptor sets beside DXVK's legacy sets");
	return true;
}

bool RenderGraphRuntime::AdoptGuestDevice(std::unique_ptr<Impl>& state, DxvkOrgInteropDeviceInfo& info, const std::function<bool(std::string)>& disable)
{
	rhi::vulkan::AdoptedVulkanDeviceInfo adopt{};
	adopt.getInstanceProcAddr = info.getInstanceProcAddr;
	adopt.instance = info.instance;
	adopt.instanceApiVersion = info.instanceApiVersion;
	adopt.physicalDevice = info.physicalDevice;
	adopt.device = info.device;
	adopt.enabledDeviceExtensions = info.enabledExtensions;
	adopt.enabledDeviceExtensionCount = info.enabledExtensionCount;
	{
		bool budget = false;
		for (std::uint32_t i = 0; i < info.enabledExtensionCount; ++i)
			budget = budget || std::string_view(info.enabledExtensions[i]) == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
		logger::info("[ORG] adopted device: {} extensions, VK_EXT_memory_budget {}", info.enabledExtensionCount, budget ? "on" : "off");
	}
	adopt.diagnostics.registerMarker = &Aftermath::RegisterOrgCheckpoint;
	// DXVK's hang mode turns on BasicRHI's own crash markers and the detailed checkpoints.
	adopt.diagnostics.crashMarkers = Switches::Equals("DXVK_DEBUG", "hang");
	adopt.diagnostics.detailedCommands = adopt.diagnostics.crashMarkers;
	// Whether VK_EXT_debug_utils is on, so that BasicRHI names objects and labels passes only then.
	adopt.enabledInstanceExtensions = info.enabledInstanceExtensions;
	adopt.enabledInstanceExtensionCount = info.enabledInstanceExtensionCount;
	adopt.enabledFeatureChain = info.enabledFeatures;
	// Exactly what the negotiation evaluated (GraphBindingRequirements).
	adopt.bindingRequirements = GraphBindingRequirements(info.getInstanceProcAddr, info.instance, info.physicalDevice);
	adopt.queues[0] = { info.graphicsQueue, info.graphicsQueueFamily, info.graphicsQueueIndex };
	adopt.submissionHooks = { state.get(), &Impl::LockQueue, &Impl::UnlockQueue, nullptr };
	{
		// Graph submissions go through DXVK's stream (Impl::Submit), and the off-stream queues submit with vkQueueSubmit2.
		auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(info.getInstanceProcAddr(info.instance, "vkGetDeviceProcAddr"));
		state->queueSubmit2 = getDeviceProcAddr ? reinterpret_cast<PFN_vkQueueSubmit2>(getDeviceProcAddr(info.device, "vkQueueSubmit2")) : nullptr;
		if (!state->queueSubmit2)
			return disable("DXVK's Vulkan device has no vkQueueSubmit2");
		state->deviceProcAddr = getDeviceProcAddr;
		state->adoptedDevice = info.device;
		adopt.submissionHooks.submit = &Impl::Submit;
		state->streamThread = ::GetCurrentThreadId();
		// The frame-pace timeline (SignalFramePace): signalled from DXVK's stream, so it needs the stream.
		{
			if (Switches::IsSet("CS_FRAME_LATENCY"))
				state->frameLatency = static_cast<uint32_t>(std::clamp<std::uint64_t>(Switches::Number("CS_FRAME_LATENCY", 0), 0, kGameFramesInFlight));
			const auto createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(getDeviceProcAddr(info.device, "vkCreateSemaphore"));
			state->destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(getDeviceProcAddr(info.device, "vkDestroySemaphore"));
			state->waitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(getDeviceProcAddr(info.device, "vkWaitSemaphores"));
			VkSemaphoreTypeCreateInfo type{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
			type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
			VkSemaphoreCreateInfo create{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
			create.pNext = &type;
			if (state->frameLatency && createSemaphore && state->destroySemaphore && state->waitSemaphores &&
				createSemaphore(info.device, &create, nullptr, &state->framePace) == VK_SUCCESS)
				state->vkDevice = info.device;
			logger::info("[ORG] frame pacing: {}", state->framePace ? std::format("the GPU at most {} frames behind the render thread (CS_FRAME_LATENCY)", state->frameLatency - 1) : std::string("off"));
		}
		// The off-stream queues, ordered against the stream at each epoch's place in it (RecordDeferredEpoch), which needs the
		// stream. DXVK exports a compute queue only where nothing else submits to it: with one queue in the compute family
		// taken by DXVK's own transfer queue, or no compute-only family, it exports none. Without one the compute kind aliases
		// the graphics queue, and ORG folds its passes into the graphics slot (QueueRegistry::PhysicalSlot).
		// The compute queue's work may wait for stream points DXVK has not submitted yet, so nothing may wait for the whole
		// device while holding DXVK's submissions back.
		const bool takeCompute = info.computeQueue != VK_NULL_HANDLE;
		// Graph copies move off DXVK's stream to DXVK's spare transfer-only queue. Never the compute queue, where a copy waits
		// behind a running dispatch, and never the uploader's: a batch waiting there on the GPU would hold back the uploader's
		// batches behind it, which the stream may wait for (a cycle). Without a spare queue the copy kind aliases the graphics
		// queue, and ORG folds copy passes into DXVK's stream.
		const bool takeCopy = info.copyQueue != VK_NULL_HANDLE;
		if ((takeCompute || takeCopy) && getDeviceProcAddr) {
			const auto createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(getDeviceProcAddr(info.device, "vkCreateSemaphore"));
			state->destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(getDeviceProcAddr(info.device, "vkDestroySemaphore"));
			state->waitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(getDeviceProcAddr(info.device, "vkWaitSemaphores"));
			VkSemaphoreTypeCreateInfo type{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
			type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
			VkSemaphoreCreateInfo create{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
			create.pNext = &type;
			if (createSemaphore && state->destroySemaphore && state->waitSemaphores &&
				createSemaphore(info.device, &create, nullptr, &state->streamPoint) == VK_SUCCESS) {
				state->vkDevice = info.device;
				if (takeCompute && createSemaphore(info.device, &create, nullptr, &state->computeExit) == VK_SUCCESS) {
					state->computeQueue = info.computeQueue;
					state->computeSubmitter.Start(*state, L"CS ORG compute submit");
					adopt.queues[1] = { info.computeQueue, info.computeQueueFamily, info.computeQueueIndex };
				}
				if (takeCopy && createSemaphore(info.device, &create, nullptr, &state->copyExit) == VK_SUCCESS) {
					state->copyQueue = info.copyQueue;
					adopt.queues[2] = { info.copyQueue, info.copyQueueFamily, info.copyQueueIndex };
					state->copySubmitter.Start(*state, L"CS ORG copy submit");
				}
			}
		}
	}
	// The upload queue, offered to ORG's copy-queue uploader. Its submissions are direct (SubmitOwnQueue).
	rhi::vulkan::AdoptedQueue uploadSpare{};
	if (adopt.submissionHooks.submit && info.uploadQueue) {
		state->uploadQueue = info.uploadQueue;
		uploadSpare = { info.uploadQueue, info.uploadQueueFamily, info.uploadQueueIndex };
		adopt.spareQueues = &uploadSpare;
		adopt.spareQueueCount = 1;
	}
	logger::info("[ORG] Queues: graphics {}:{}, compute {}, upload {}, copy {}", info.graphicsQueueFamily, info.graphicsQueueIndex,
		state->computeQueue ? fmt::format("{}:{}", info.computeQueueFamily, info.computeQueueIndex) : std::string("shared with graphics"),
		state->uploadQueue ? fmt::format("{}:{}", info.uploadQueueFamily, info.uploadQueueIndex) : std::string("none"),
		!state->copyQueue ? std::string("shared with graphics") : fmt::format("{}:{}", info.copyQueueFamily, info.copyQueueIndex));
	if (rhi::vulkan::AdoptVulkanDevice(adopt, *state->device) != rhi::Result::Ok || !*state->device)
		return disable("BasicRHI could not adopt DXVK's Vulkan device");
	// Before any of the graph's pipelines. The native devices open theirs at creation.
	if (const auto path = RenderGraph::PipelineCache::PathFor(rhi::Backend::Vulkan); !path.empty())
		(void)(*state->device)->OpenPipelineCache(path.c_str());
	return true;
}

namespace
{
	/**
	* @brief The pool of the engine's static vertex and index buffers.
	* - Native modes: objects lie in pages, and the pool's worker empties pages with many holes.
	* - Guest mode: a buffer for each object, so nothing is moved. A D3D11 buffer over a graph buffer starts at its first byte, and DXVK
	*   can't take new memory for one.
	*/
	std::shared_ptr<org::RangePool> MakeGeometryPool(bool a_native)
	{
		org::RangePool::Desc desc;
		desc.name = "Engine::Geometry";
		if (!a_native)
			desc.largestInPage = 0;
		desc.always = Switches::On("CS_ORG_GEOMETRY_MOVES");
		if (Switches::IsSet("ORG_RELOCATION_OVERLAP_CHECK"))
			desc.check = Switches::On("ORG_RELOCATION_OVERLAP_CHECK");
		if (Switches::IsSet("ORG_RELOCATION_POISON"))
			desc.poison = Switches::On("ORG_RELOCATION_POISON");
		return org::RangePool::Create(std::move(desc));
	}
}

bool RenderGraphRuntime::MakeGraphHost(std::unique_ptr<Impl>& state, const std::function<bool(std::string)>& disable)
{
	try {
		// The compute queue's few passes overlap the depth passes, but on AMD the extra submissions and waits cost more than that gains.
		{
			const bool asyncCompute = Switches::On("CS_ORG_ASYNC_COMPUTE") || (VendorId() != 0x1002 && !Switches::Off("CS_ORG_ASYNC_COMPUTE"));
			auto settings = org::runtime::GetOpenRenderGraphSettings();
			settings.useAsyncCompute = asyncCompute;
			settings.passShuffleSeed = std::strtoull(Switches::Value("CS_ORG_SHUFFLE_PASSES").c_str(), nullptr, 10);
			settings.passOrder = Switches::Off("CS_ORG_LEVEL_ORDER") ? org::runtime::PassOrder::Authored : org::runtime::PassOrder::ByLevel;
			// Memcheck's content checks look between passes: one pass per batch, and the compute queue's passes on the graphics queue.
			if (const auto* memcheck = rhi::memcheck::Active(); memcheck && memcheck->serial) {
				settings.useAsyncCompute = false;
				settings.onePassPerBatch = true;
				logger::info("[ORG] memcheck: one pass per batch, no async compute");
			}
			org::runtime::SetOpenRenderGraphSettings(settings);
			logger::info("[ORG] passes for the compute queue run on the {} queue", settings.useAsyncCompute ? "compute" : "graphics");
			logger::info("[ORG] passes run {}", settings.passOrder == org::runtime::PassOrder::ByLevel ? "by level" : "in authored order");
			if (settings.passShuffleSeed)
				logger::info("[ORG] passes that nothing orders are shuffled by seed {}", settings.passShuffleSeed);
		}
		org::HostDesc desc{};
		// Barriers order the graph against DXVK's work before and after each epoch on the shared queue.
		desc.queueBoundary = { .entry = !state->native, .exit = !state->native };
		// Game frames in flight, for frame pacing and published copies. Every run takes its own run lease.
		desc.framesInFlight = kGameFramesInFlight;
		// Guest mode returns DXVK's imported images to their home layouts on the graphics queue after each epoch.
		// Native mode has no home states. The ledgers carry each image's layout between executions.
		desc.externalHomeStates = !state->native;
		if (state->native)
			logger::info("[ORG] native: no home states; the graph imports native images exclusively and its ledgers carry their layouts");
		// Tickets record replayable recordings, which the revision-driven epochs need (their published copies are submitted again).
		// A live run also reuses its copy's kept recording while every pass revision holds.
		desc.reuseRecordings = true;
		// The commit runs on the render thread and the rest of the submission on a host thread. Guest mode puts each epoch in DXVK's
		// stream at once, and DXVK's CS thread records it there once that thread finished it.
		desc.submissionThread = true;
		logger::info("[ORG] epochs are finished on a submission thread");
		// Tickets queued together share queue submissions where they can.
		desc.mergeTicketSubmissions = state->native;
		// The group stays open while the GPU has enough queued anyway: fewer, longer submissions.
		desc.holdTicketSubmissions = state->native && !Switches::Off("CS_ORG_HOLD_SUBMITS");
		// The seal queues on the submission thread after the frame's epochs. Native mode queues the present there too, and the
		// render thread waits only when the previous present is still queued.
		desc.queuedSeals = true;
		// The first half of the relocation batch's queue fence (the batch waits for every queue), native only. In guest mode the
		// compute queue's work and the uploader's may wait for stream points DXVK has not submitted yet, so a batch in the stream
		// that waited for them could wait on itself; there the ledgers' exclusive waits order the batch. The second half (every
		// graph queue waits for the batch before the moves are adopted) is on in both modes.
		desc.relocationFence = state->native;
		// In guest mode graphics work goes into DXVK's stream, from this thread only, so the commit submits its copies itself.
		desc.queuedRelocations = state->native;
		// Uploads are recorded on the compute queue when that queue uses them first. A pass must declare every upload it reads.
		// An undeclared read once hung the RX 6600.
		desc.queueScopedUploads = true;
		// Only the frame values' scatter waits for their CPU signal (FrameValues::FrameWaitBuffer). Their readers follow the scatter
		// through the buffers they declare.
		desc.scopedFrameWait = true;
		// Stale alias placements are rebuilt off the render thread by the build manager, like other rebuilds.
		desc.reportStaleAliasPlacements = true;
		// The segments in frame order, from DCLF's schedule.
		desc.epochOrder = EpochsOf(frameConfig.epochOrder);
		// The CS stages' epochs, where the frame reaches them (FrameAnchors.h).
		FrameAnchors::AddToFrame(desc.epochOrder);
		if (!desc.epochOrder.empty())
			logger::info("[ORG] epoch order: {}", fmt::format("{}", fmt::join(desc.epochOrder, ",")));
		// Native mode made the runtime with its device, for its external client.
		state->orgRuntime = state->native ? RenderGraph::Engine::Native::TakeOrgRuntime() : CreateOrgRuntime(*state->device);
		if (!state->orgRuntime)
			return disable("native mode made no ORG runtime with its device");
		desc.runtime = state->orgRuntime;
		state->host = std::make_unique<org::GraphHost>(std::move(desc));
		state->finishingHost.store(state->host.get(), std::memory_order_release);
		// The build manager makes every rebuild off the render thread and attaches it at a frame boundary.
		// An epoch with no graph is still built at its first submission.
		state->host->SetExplicitBuilds(true);
		// Whole-frame placement of graph transients (ORG_FRAME_PLACEMENT, 0 turns it off).
		// The host packs every epoch's transients over the frame instead of each graph packing its own.
		{
			org::FramePlacementSettings placement{};
			placement.enabled = !Switches::Off("ORG_FRAME_PLACEMENT");
			placement.logLifetimes = Switches::On("ORG_FRAME_PLACEMENT_LOG");
			placement.checkUses = placement.logLifetimes;
			// Fragment epochs (DCLF's) can run more than once a frame.
			// A resource that crosses their runs must span the whole epoch.
			for (const auto& entry : RenderGraph::Frame::Recipes::PositionedEpochs())
				if (entry.owner != RenderGraph::Frame::Recipes::Owner::Cs)
					placement.repeatedEpochs.push_back(entry.epoch);
			state->host->SetFramePlacement(std::move(placement));
		}
		// The relocation stress switch (ORG_RELOCATION_STRESS). ORG reads it from the environment when its relocation service
		// is first used, which may be before CommunityShaders.env or the test configuration was applied. Set it from the switch.
		// The same for the stress seed and the relocation checks.
		if (Switches::IsSet("ORG_RELOCATION_STRESS_SEED"))
			org::relocation::Service::Get().SetStressSeed(Switches::Number("ORG_RELOCATION_STRESS_SEED"));
		if (Switches::IsSet("ORG_RELOCATION_STRESS"))
			org::relocation::Service::Get().SetStress(static_cast<std::uint32_t>((std::min<std::uint64_t>)(Switches::Number("ORG_RELOCATION_STRESS"), 4096)));
		if (Switches::IsSet("ORG_RELOCATION_OVERLAP_CHECK"))
			org::relocation::Service::Get().SetOverlapCheck(Switches::On("ORG_RELOCATION_OVERLAP_CHECK"));
		if (Switches::IsSet("ORG_RELOCATION_POISON"))
			org::relocation::Service::Get().SetPoison(Switches::On("ORG_RELOCATION_POISON"));
		state->geometry = MakeGeometryPool(state->native);
		// The sealed-write check: a write to a sealed (Static) resource stops development builds, as a mismatch does.
		org::relocation::SetSealedWriteHandler([](std::string_view a_message) {
			logger::error("[ORG] {}", a_message);
			if (RenderGraph::Frame::Driver::MismatchFatal())
				RenderGraph::Fatal("sealed write", fmt::format("{}. Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_message));
		});
		// The frame-wait timeline, made before any build because packets bind it. It needs an uploader queue to signal from.
		// DCLF's frame values need it.
		if (state->uploadQueue || state->native) {
			auto timeline = std::make_shared<rhi::TimelinePtr>();
			if ((*state->device)->CreateTimeline(*timeline, 0, "CS frame values") == rhi::Result::Ok && *timeline) {
				state->frameWaitTimeline = timeline;
				state->host->SetFrameWaitTimeline(std::move(timeline));
			} else {
				logger::warn("[ORG] The frame-wait timeline could not be created: per-frame values have no GPU wait");
			}
		}
	} catch (const std::exception& e) {
		return disable(std::string("graph host creation failed: ") + e.what());
	}
	return true;
}

void RenderGraphRuntime::InstallHostCallbacks(std::unique_ptr<Impl>& state)
{
	if (!state->native)
		state->setTeardownCallback(&Impl::OnDxvkTeardown, nullptr);
	// CS_ORG_RECORDING_TIMESTAMPS also times the recordings kept across frames. Native stages are all kept recordings,
	// so without it they report nothing while GPU timings are collected.
	if (Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "1") || Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "passes"))
		state->startupTimestampMode = org::RecordingTimestampMode::Passes;
	else if (Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "lists") ||
			 (!Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "0") && GpuTimingSource::Collecting()))
		state->startupTimestampMode = org::RecordingTimestampMode::Lists;
	state->timestampModeForced = Switches::IsSet("CS_ORG_RECORDING_TIMESTAMPS");
	state->host->SetRecordingTimestampMode(state->startupTimestampMode);
	state->host->SetCompletedFrameCallback([self = state.get()](std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats) {
		self->OnCompletedFrame(a_frameNumber, a_stats);
	});
	// Every submission up to a_submissions is done on the GPU, so pooled versions can go.
	// Runs on the host's thread with async epochs.
	state->host->SetRetiredCallback([self = state.get()](std::uint64_t a_submissions) {
		self->retiredSubmissions.store(a_submissions, std::memory_order_release);
		// With CPU pipeline frames, a point retires only once its frames' signals did too.
		RenderGraph::Frame::Retirement::NoteGraphSubmissionsRetired(a_submissions);
	});
	// One epoch failed to build or prepare.
	state->host->SetEpochFailedCallback([this](const org::EpochFailure& a_failure) {
		OnEpochFailed(a_failure.epoch, a_failure.error);
	});
	// Every graph build pins the pipeline versions its recordings bind, so a shader reload never changes what a graph or a kept
	// recording binds. The revision that carries a reload's ShaderGeneration adopts the rebuilt graphs.
	RenderGraph::PipelineVersions::Attach(*state->host);
	RenderGraph::PipelineVersions::Install();
	// The frame anchors' passes, before any graph is built (so adding the extension rebuilds nothing).
	FrameAnchors::Attach(*state->host);
}

bool RenderGraphRuntime::ConfigureAsyncEpochs(std::unique_ptr<Impl>& state, const std::function<bool(std::string)>& disable)
{
	try {
		// The async epochs run in DCLF's frame order. Its revision-driven epochs need no live ticket: each submission carries
		// its revision's recording.
		std::vector<std::uint32_t> epochs = EpochsOf(frameConfig.epochOrder);
		std::vector<std::uint32_t> revisionEpochs = EpochsOf(frameConfig.revisionEpochs);
		// The frame anchors' epochs are live async epochs, in DXVK's stream with the others.
		FrameAnchors::AddToFrame(epochs);
		// The CS stages are revision-driven and recorded per description. Their entry barriers come from the ledgers at each submission.
		if (const auto segments = FrameAnchors::SegmentEpochs(); !segments.empty()) {
			revisionEpochs.insert(revisionEpochs.end(), segments.begin(), segments.end());
			// Each stage submission copies its staging run over the whole run (FrameAnchors' commit), so the host skips its clear.
			state->host->SetStagedEpochs(segments);
			// Stage transients go in the frame arena, each stage in its own reserved range, so alias plans repeat every frame.
			// In a shared arena another epoch took their memory between frames, and every admission replanned at about twice the cost.
			if (!RenderGraph::Frame::Transients::Install(*state->host))
				state->host->SetPrivateAliasEpochs(segments);
			logger::info("[ORG] frame segments: epochs {} are revision-driven and open", fmt::format("{}", fmt::join(segments, ",")));
		}
		logger::info("[ORG] async epochs: {}; revision-driven: {}", fmt::format("{}", fmt::join(epochs, ",")), fmt::format("{}", fmt::join(revisionEpochs, ",")));
		// Guest mode runs the async epochs in DXVK's stream. Native mode has no external epochs,
		// and passes recorded at execution go inline into the epoch's own list.
		if (state->native) {
			state->host->SetInlineAtExecution(true);
			logger::info(
				"[ORG] native: no external epochs; every epoch submits directly, and passes recorded at execution are recorded "
				"inline into their epoch's command list");
			// CS_ORG_LATE_RECORD: where the late batches whose passes opt in are recorded (DCLF's CPU-pipeline sites).
			using LateRecording = org::GraphHost::LateRecording;
			auto lateRecording = LateRecording::Worker;
			if (Switches::EqualsNoCase("CS_ORG_LATE_RECORD", "inline"))
				lateRecording = LateRecording::Inline;
			else if (Switches::EqualsNoCase("CS_ORG_LATE_RECORD", "worker-join"))
				lateRecording = LateRecording::WorkerJoin;
			else if (Switches::IsSet("CS_ORG_LATE_RECORD") && !Switches::EqualsNoCase("CS_ORG_LATE_RECORD", "worker"))
				logger::warn("[ORG] CS_ORG_LATE_RECORD={} is not inline, worker-join or worker; late batches are recorded on a worker", Switches::Value("CS_ORG_LATE_RECORD"));
			if (lateRecording != LateRecording::Inline) {
				// The runners share the frame-critical lanes with DCLF's culls and sorts, so they leave at least one of them free. Two
				// where there is room, so a frame's jobs rarely queue behind one another and the submission seldom records one itself
				// (ORG.LateRecord.ByWaiter).
				const std::uint32_t frameLanes = RenderGraph::Frame::SharedExecutor().FrameJobs();
				const std::uint64_t defaultWorkers = std::clamp<std::uint32_t>(frameLanes > 1 ? frameLanes - 1 : 1u, 1u, 2u);
				const auto workers = static_cast<std::uint32_t>((std::max<std::uint64_t>)(Switches::Number("CS_ORG_LATE_RECORD_WORKERS", defaultWorkers), 1));
				state->host->SetLateRecordingConcurrency(workers);
				state->host->SetLateRecording(lateRecording);
				// Every late pass opts in to workers, so a batch recorded on the render thread or at its submission is a defect. It stops
				// the game where a frame mismatch does (every build but the Release profile), unless CS_ORG_LATE_RECORD_STRICT=0 or the
				// anchor passes stay on the render thread (CS_ORG_LATE_RECORD_ANCHORS=0).
				const bool strict = RenderGraph::Frame::Driver::MismatchFatal() && RenderGraph::AnchorPassesRecordOnWorker() && !Switches::Off("CS_ORG_LATE_RECORD_STRICT");
				org::SetLateRecordingStrict(strict ? +[](std::string_view a_what) { RenderGraph::Fatal("late recording", a_what); } : nullptr);
				logger::info("[ORG] late batches whose passes opt in are recorded on {} late recording worker(s){}{}", workers,
					lateRecording == LateRecording::WorkerJoin ? ", the render thread waiting for each (worker-join)" : "",
					strict ? "; a batch recorded elsewhere is fatal (CS_ORG_LATE_RECORD_STRICT)" : "");
			}
		}
		if (!state->native) {
			state->inStreamEpochs = epochs;
			std::ranges::sort(state->inStreamEpochs);
			logger::info("[ORG] in-stream epochs: {} (their graphics work in DXVK's command list, split only where a wait needs it)",
				fmt::format("{}", fmt::join(state->inStreamEpochs, ",")));
		}
		state->host->SetExternalEpochs(state->inStreamEpochs);
		state->host->SetAsyncEpochs(std::move(epochs), std::move(revisionEpochs));
		logger::info("[ORG] Async epochs: each epoch is prepared and recorded ahead on the graph host's thread; the render thread submits (the fragment sources' from their fragments)");
	} catch (const std::exception& e) {
		return disable(std::string("async epochs unavailable: ") + e.what());
	}
	return true;
}

void RenderGraphRuntime::MakeBuildManager(std::unique_ptr<Impl>& state)
{
	// Fragment sources' epochs build on the build manager's lane like the others, their first builds too. They are staged, and
	// attach with the fragment recorded on them at a Begin (Frame::Revision::RegisterFragmentSource).
	RenderGraph::BuildManager::Desc builds{};
	builds.host = state->host.get();
	for (const auto fragmentSegment : RenderGraph::Frame::Revision::FragmentSegments())
		if (fragmentSegment < static_cast<std::uint32_t>(Segment::Count)) {
			const auto epoch = EpochOf(static_cast<Segment>(fragmentSegment));
			if (std::ranges::find(builds.laneOnly, epoch) == builds.laneOnly.end())
				builds.laneOnly.push_back(epoch);
		}
	// A finished stage build is staged and recorded on the host's thread, then switched in whole at a frame boundary, so it never blanks a stage.
	builds.staged = FrameAnchors::SegmentEpochs();
	for (const auto epoch : builds.laneOnly)
		if (std::ranges::find(builds.staged, epoch) == builds.staged.end())
			builds.staged.push_back(epoch);
	builds.label = [](std::uint32_t a_epoch) -> std::string {
		return a_epoch < static_cast<std::uint32_t>(Segment::Count) ? std::string(Impl::SegmentLabel(static_cast<Segment>(a_epoch))) :
		                                                              fmt::format("epoch {}", a_epoch);
	};
	// The frame anchors report their own failed builds, with the clients in them.
	builds.onFailed = [this](std::uint32_t a_epoch, bool, const std::string& a_error) {
		if (!FrameAnchors::NamesOf(a_epoch))
			OnEpochFailed(a_epoch, a_error);
	};
	state->builds = RenderGraph::MakeBuildManager(std::move(builds));
}

void RenderGraphRuntime::Activate(std::unique_ptr<Impl>& state, DxvkOrgInteropDeviceInfo& info, HMODULE d3d11)
{
	impl = std::move(state);
	disabledReason.clear();
	// Guest mode: DXVK's moves of the pinless imports reach ORG's relocation service through this source.
	if (!impl->native)
		RenderGraph::Relocation::DxvkSource::Install();
	if (impl->native) {
		logger::info("[ORG] Render graph runs natively on BasicRHI's {} device; submissions go to its queues directly",
			RenderGraph::Backend::Name(RenderGraph::Backend::Active()));
		// Nsight Perf's Vulkan backend on the native device: frame boundaries under the native queue lock, the graph's passes as ranges.
		if (DxvkOrgInteropDeviceInfo nativeDevice{}; RenderGraph::Engine::Native::DescribeVulkanDevice(nativeDevice))
			GpuCounters::RegisterVulkanDevice(nativeDevice, nullptr, *impl->host);
		else
			logger::info("[GpuCounters] native mode on D3D12: no hardware counters (the Vulkan backend records into Vulkan command buffers)");
	} else {
		// Nsight Perf's Vulkan backend: its captures run on DXVK's graphics queue, with the graph's passes as ranges.
		GpuCounters::RegisterVulkanDevice(info, d3d11, *impl->host);
		logger::info("[ORG] Render graph adopted DXVK's Vulkan device (queue family {}, index {}); submissions go through DXVK's command stream",
			info.graphicsQueueFamily, info.graphicsQueueIndex);
	}
}

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
void RenderGraphRuntime::StartShaderCompiler(HMODULE d3d11)
{
	// Load DXC from beside the DXVK DLLs, not by name. Another dxcompiler.dll without SPIR-V may already be loaded.
	wchar_t dxvkPath[MAX_PATH]{};
	std::filesystem::path compilerDirectory;
	// Native mode: the same directory, CS's runtime DLLs, without DXVK in it.
	if (impl->native)
		compilerDirectory = RenderGraph::Engine::Native::RuntimeDirectory();
	else if (::GetModuleFileNameW(d3d11, dxvkPath, MAX_PATH))
		compilerDirectory = std::filesystem::path(dxvkPath).parent_path();
	impl->shaderCompiler = std::make_unique<org::services::ShaderCompiler>(std::filesystem::path{}, compilerDirectory, Util::SharedShaderStore());
	// Compiles are long CPU work: the background arena. DCLF points it at its build pump once it compiles stages.
	impl->shaderCompiler->Configure([](org::services::ServiceTask a_task) {
		return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "ORG shader compile", std::move(a_task));
	});
	// A reload means files may have changed, so the store must read them again. This listener also runs after a publish, which changes no files.
	PipelineRegistry()->AddListener([sourcesGeneration = PipelineRegistry()->SourcesGeneration()]() mutable {
		const auto current = PipelineRegistry()->SourcesGeneration();
		if (current == sourcesGeneration)
			return;
		sourcesGeneration = current;
		Util::BeginShaderStoreGeneration();
	});
	logger::info("[ORG] Runtime SPIR-V compilation {}", impl->shaderCompiler->Available() ? "available" : "unavailable (no dxcompiler.dll beside the DXVK DLLs)");
	if (!impl->shaderCompiler->Available())
		impl->shaderCompiler.reset();
}
#endif

void RenderGraphRuntime::Shutdown()
{
	// No program build may create a pipeline on a device being torn down (ProgramService).
	RenderGraph::Programs::Stop();
	if (!impl)
		return;
	// No more polls of DXVK's moves. Registrations still alive keep the source until they go.
	RenderGraph::Relocation::DxvkSource::Uninstall();
	RenderGraph::Relocation::StopMoveLoad();
	// Let the build thread finish and drop unattached graphs before anything of the host goes.
	if (impl->builds)
		impl->builds->Shutdown();
	// CS's external client waits for its submissions while the runtime it shares with the host is whole.
	RenderGraph::ExternalWork::Shutdown();
	auto state = std::move(impl);
	if (!state->native)
		state->setTeardownCallback(nullptr, nullptr);
	// Graph work in DXVK's stream must reach the queue before the host waits on its timelines.
	// If DXVK dropped it the wait would never end, so leak the graph as at process exit.
	if (!state->native && !state->WaitForStreamSubmissions(std::chrono::seconds(5))) {
		logger::warn("[ORG] Queued render graph submissions never reached the queue; leaking the graph");
		if (state->device && *state->device)
			rhi::vulkan::abandon_device(state->device->Get());
		(void)state->host.release();
		(void)state.release();
		disabledReason = "shut down";
		return;
	}
	// The compute and copy queues' last submissions, before the host waits on their timelines.
	state->computeSubmitter.Stop();
	state->copySubmitter.Stop();
	// DXVK's device is going, so wait for the GPU once and free exported resources while their graph objects still have a device.
	if (!state->d3d11Releases.empty()) {
		if (state->device && *state->device)
			(void)state->device->Get().WaitIdle();
		state->d3d11Releases.clear();
	}
	try {
		// Waits only for the graph's own timelines, then releases every graph object.
		state->host.reset();
		state->finishingHost.store(nullptr, std::memory_order_release);
	} catch (const std::exception& e) {
		logger::error("[ORG] Render graph shutdown failed: {}", e.what());
	}
	if (state->geometry)
		state->geometry->Close();
	state->geometry.reset();
	// The pipeline versions no graph pins any more, while the device is still there (its work is done).
	PipelineRegistry()->DrainRetired();
	if (state->streamPoint) {
		// Every emitted epoch signals its point in DXVK's stream.
		VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
		wait.semaphoreCount = 1;
		wait.pSemaphores = &state->streamPoint;
		wait.pValues = &state->emittedEntry;
		(void)state->waitSemaphores(state->vkDevice, &wait, UINT64_MAX);
		state->destroySemaphore(state->vkDevice, state->streamPoint, nullptr);
	}
	if (state->computeExit) {
		// Its last value is the last compute submission's; the stream's waits on it reached the queue above.
		VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
		wait.semaphoreCount = 1;
		wait.pSemaphores = &state->computeExit;
		wait.pValues = &state->computeExitValue;
		(void)state->waitSemaphores(state->vkDevice, &wait, UINT64_MAX);
		state->destroySemaphore(state->vkDevice, state->computeExit, nullptr);
	}
	if (state->copyExit) {
		// The same for the copy queue.
		VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
		wait.semaphoreCount = 1;
		wait.pSemaphores = &state->copyExit;
		wait.pValues = &state->copyExitValue;
		(void)state->waitSemaphores(state->vkDevice, &wait, UINT64_MAX);
		state->destroySemaphore(state->vkDevice, state->copyExit, nullptr);
	}
	if (state->framePace) {
		// Its last signal reaches the queue with DXVK's next flush; bounded, since a teardown may never flush again.
		VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
		wait.semaphoreCount = 1;
		wait.pSemaphores = &state->framePace;
		wait.pValues = &state->framePaceValue;
		if (state->waitSemaphores(state->vkDevice, &wait, 1'000'000'000ull) == VK_SUCCESS)
			state->destroySemaphore(state->vkDevice, state->framePace, nullptr);
	}
	try {
		state->orgRuntime.reset();
	} catch (const std::exception& e) {
		logger::error("[ORG] Runtime shutdown failed: {}", e.what());
	}
	state->nativeTimelines.Reset();
	RenderGraph::PipelineCache::WaitForSave();
	// Non-owning: BasicRHI never destroys the adopted VkDevice.
	state->device.reset();
	disabledReason = "shut down";
}

RenderGraphRuntime::~RenderGraphRuntime()
{
	// Static destruction at process exit: DXVK may already be gone, so no Vulkan
	// call is safe. Leak the graph state instead of tearing it down.
	if (impl) {
		if (impl->device && *impl->device)
			rhi::vulkan::abandon_device(impl->device->Get());
		(void)impl->host.release();
		(void)impl.release();
	}
}

bool RenderGraphRuntime::IsActive() const
{
	return impl && impl->host;
}

const std::string& RenderGraphRuntime::GetDisabledReason() const
{
	return disabledReason;
}

org::GraphHost* RenderGraphRuntime::Host()
{
	return IsActive() ? impl->host.get() : nullptr;
}

void RenderGraphRuntime::JoinLateRecording()
{
	if (auto* host = Host())
		host->JoinLateRecording();
}

org::RangePool* RenderGraphRuntime::GeometryPool()
{
	return IsActive() ? impl->geometry.get() : nullptr;
}

RenderGraph::BuildManager* RenderGraphRuntime::Builds()
{
	return impl ? impl->builds.get() : nullptr;
}

void RenderGraphRuntime::ConfigureFrame(FrameConfig a_config)
{
	auto& runtime = Get();
	runtime.frameConfig = std::move(a_config);
	runtime.frameConfigured = true;
}

void RenderGraphRuntime::Impl::OnDxvkTeardown(void*, VkDevice)
{
	logger::info("[ORG] DXVK is destroying its device; retiring the render graph first");
	RenderGraphRuntime::Get().Shutdown();
}
