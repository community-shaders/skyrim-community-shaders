// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntime.h"

#include "Aftermath.h"
#include "RenderGraph/PipelineCache.h"
#include "DxvkExports.h"
#include "DxvkLoader.h"
#include "Features/Upscaling/DXVKInteropInterfaces.h"
#include "Globals.h"
#include "Profiler.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Targets/EngineTargets.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/Relocation/DxvkSource.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "RenderGraph/Switches.h"
#include "Features/RemoteControl/GpuTimestamps.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "State.h"
#include "Utils/SharedShaderStore.h"

#include <OpenRenderGraph/GraphHost.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/OpenRenderGraphSettings.h>
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/PipelineVersions.h"
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/PipelineRegistry.h>
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#include <ORGModuleServices/ShaderCompiler.h>
#endif
#include <Render/RenderGraph/RhiExecution.h>
#include <Resources/Defragmenter.h>
#include <Resources/Relocation.h>
#include <Resources/Resource.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <semaphore>
#include <unordered_map>

#include <ORGModuleServices/Async/InboxQueue.h>

namespace
{
	// The loader BasicRHI's volk loaded. CS does not use volk's globals.
	PFN_vkGetInstanceProcAddr LoaderProcAddr()
	{
		static const auto s_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(::GetProcAddress(::LoadLibraryW(L"vulkan-1.dll"), "vkGetInstanceProcAddr"));
		return s_proc;
	}
}
#include <map>
#include <mutex>
#include <chrono>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

namespace
{
	// RequestTimestampDump's: the completed epochs still to dump.
	std::atomic<int> timestampDumps{ 0 };
}
#include <fmt/ranges.h>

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
		return (bytes + alignment - 1) / alignment * alignment;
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

	bool EnvDisabled()
	{
		return Switches::Off("CS_ORG");
	}

	// CS_ORG=features enables the interop device features without the graph, to separate their side effects.
	bool EnvFeaturesOnly()
	{
		return Switches::Equals("CS_ORG", "features");
	}

	/**
	* @brief A graph fault in graph mode ends the game. The engine's draws are withheld there and nothing else draws the frame.
	* Outside graph mode (CS_ORG=0 or features, native D3D11, VR) the graph stays off and the game runs on D3D11.
	*/
	void FaultIsFatal(std::string_view a_what)
	{
		if (!RenderGraph::Engine::GraphMode())
			return;
		RenderGraph::Fatal(fmt::format("the render graph in {}", RenderGraph::Engine::Native::Requested() ? "native mode" : "guest mode"),
			fmt::format("{}. Graph mode has no D3D11 path, so the game stops. Send CommunityShaders.log to the developers, or set CS_ORG=0 to play "
						"without the render graph.",
				a_what));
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
}

std::uint32_t RenderGraphRuntime::VendorId()
{
	return adoptedVendorId.load(std::memory_order_relaxed);
}

namespace
{
	/** @brief A client's recording in DXVK's stream: its callback, and the wrapper its commands record through. */
	struct AdoptedCommands
	{
		void (*record)(void*, rhi::CommandList&) = nullptr;
		void* user = nullptr;
		rhi::Device device;
		// Kept until D3D11 work issued after the call completes, since the wrapper owns GPU scratch its recording may allocate.
		std::shared_ptr<rhi::CommandListPtr> wrapper;
	};

	/** @brief DXVK's CS thread, once: DXVK's command buffer adopted as a BasicRHI list for the client's callback. */
	void RecordAdoptedCommands(void* a_user, VkCommandBuffer a_commandBuffer)
	{
		const std::unique_ptr<AdoptedCommands> commands(static_cast<AdoptedCommands*>(a_user));
		*commands->wrapper = rhi::vulkan::AdoptCommandBuffer(commands->device, a_commandBuffer, rhi::QueueKind::Graphics);
		if (!*commands->wrapper) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG] DXVK's command buffer could not be adopted; a client's commands are left out (logged once)");
			return;
		}
		auto list = commands->wrapper->Get();
		commands->record(commands->user, list);
	}
}

struct RenderGraphRuntime::Impl
{
	winrt::com_ptr<IDXGIVkInteropDevice> interop;
	PFN_dxvkCreateBufferFromVkBuffer createBufferFromVkBuffer = nullptr;
	// Guest mode has every DXVK export: DxvkLoader stops graph mode without one. Native mode has none of them.
	PFN_dxvkCreateTextureFromVkImage createTextureFromVkImage = nullptr;
	PFN_dxvkCreateTextureFromVkImageWithData createTextureFromVkImageWithData = nullptr;
	// ReleaseAfterD3D11: owners held until an event query issued after their release completes, oldest first.
	struct D3D11Release
	{
		winrt::com_ptr<ID3D11Query> query;
		std::shared_ptr<const void> owner;
	};
	std::deque<D3D11Release> d3d11Releases;
	// Guest mode EmitCommands wrappers, released at frame end behind the frame's work.
	// A release query issued at the call would land inside a stage's window in DXVK's stream.
	std::mutex frameEndLock;
	std::vector<std::shared_ptr<const void>> frameEndReleases;
	// Native mode has no DXVK. An owner is freed once every graph submission made before its release completes.
	bool native = false;
	// Work on the graphics queue that the host does not number must also finish before the owner goes.
	struct NativeRelease
	{
		std::uint64_t submissions = 0;
		rhi::QueueProgress queue{};
		std::shared_ptr<const void> owner;
	};
	std::deque<NativeRelease> nativeReleases;
	// Services the queue's head has waited for, to log a head that never goes.
	std::uint64_t nativeHeadWaits = 0;
	std::atomic<std::uint64_t> retiredSubmissions{ 0 };
	PFN_dxvkSetDeviceTeardownCallback setTeardownCallback = nullptr;
	PFN_dxvkEnqueueInteropSubmission enqueueSubmission = nullptr;
	// An epoch's submissions go to DXVK as one enqueue.
	PFN_dxvkEnqueueInteropSubmissions enqueueSubmissions = nullptr;
	PFN_dxvkGetInteropResourceInfo getResourceInfo = nullptr;
	PFN_dxvkGetInteropResourceInfos getResourceInfos = nullptr;
	// Pinless imports.
	PFN_dxvkTrackInteropResources trackResources = nullptr;
	PFN_dxvkUntrackInteropResources untrackResources = nullptr;
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	std::unique_ptr<org::services::ShaderCompiler> shaderCompiler;
#endif
	PFN_vkQueueSubmit2 queueSubmit2 = nullptr;
	PFN_dxvkEmitExternalCommands emitExternalCommands = nullptr;
	PFN_dxvkEmitDeferredExternalCommands emitDeferredExternalCommands = nullptr;
	PFN_vkGetDeviceProcAddr deviceProcAddr = nullptr;
	VkDevice adoptedDevice = VK_NULL_HANDLE;
	// DXVK's compute-only queue, the graph's alone (DXVK and Streamline's interposer never use it). Only the compute
	// submitter submits to it. Submissions to ORG's own queues (compute, copy, upload) go through SubmitOwnQueue.
	VkQueue computeQueue = VK_NULL_HANDLE;
	// DXVK's lock around its own vkQueueSubmit calls, never held across a present. A submission beside one of DXVK's lost
	// the device (a page fault at 0), but DXVK's submission lock (LockSubmissionQueue) is held through
	// its presents, and frame generation's present waits there for the frame's GPU work, which may wait for a compute batch
	// or an upload still to be submitted (render-graph.md, "Frame generation").
	PFN_dxvkLockQueueSubmissions lockQueueSubmissions = nullptr;
	// BasicRHI's copy queue: DXVK's spare transfer queue, the graph's alone, or null (the copy kind aliases the graphics queue).
	// Never shared with the uploader, where a batch waiting on the GPU would hold back the uploads behind it. DXVK's own
	// transfer queue cannot be shared at all.
	VkQueue copyQueue = VK_NULL_HANDLE;
	// DXVK's upload queue, offered to BasicRHI for ORG's upload service. It needs no order against DXVK's stream,
	// because it only writes resources that become current after its copies complete. Only the uploader submits to it
	// (SubmitOwnQueue).
	VkQueue uploadQueue = VK_NULL_HANDLE;

	// A submission to one of ORG's own queues: under DXVK's lock around its submissions, which also orders ORG's own threads.
	VkResult SubmitOwnQueue(VkQueue a_queue, const VkSubmitInfo2& a_submit)
	{
		lockQueueSubmissions(globals::d3d::device, TRUE);
		const VkResult result = queueSubmit2(a_queue, 1, &a_submit, VK_NULL_HANDLE);
		lockQueueSubmissions(globals::d3d::device, FALSE);
		return result;
	}
	// DXVK's stream signals streamPoint at each epoch's place in it. Each of the compute and copy queues' first submission of the
	// epoch waits for it, and the stream waits for both queues after the epoch. That wait uses computeExit or copyExit, never graph
	// timelines, because a rebuild destroys those while DXVK may still hold the wait.
	VkDevice vkDevice = VK_NULL_HANDLE;
	VkSemaphore streamPoint = VK_NULL_HANDLE;
	uint64_t streamPointValue = 0;  // render thread: the last value an epoch took
	uint64_t emittedEntry = 0;      // render thread: the last emitted epoch's
	uint64_t flushedEntry = 0;      // render thread: emittedEntry at the last FlushPendingStreamWork
	uint64_t signalledEntry = 0;    // DXVK's CS thread: the last value it signalled
	VkSemaphore computeExit = VK_NULL_HANDLE;
	uint64_t computeExitValue = 0;  // the submission thread's
	VkSemaphore copyExit = VK_NULL_HANDLE;
	uint64_t copyExitValue = 0;

	struct EpochStream;  // below ComputeSubmitter
	// Render thread: the open epoch's, from its start until it is emitted.
	std::shared_ptr<EpochStream> epochStream;
	// The host, for the queue hook while the host's submission thread finishes tickets, its last ones at the host's destruction too.
	std::atomic<org::GraphHost*> finishingHost = nullptr;

	// Open from ExecuteExternalEpoch until EmitExternalEpoch or CloseExternalEpoch emits it. Render thread.
	bool externalOpen = false;
	std::shared_ptr<org::ExternalEpochExecution> externalExecution;
	std::shared_ptr<EpochStream> externalOuter;  // the stream it replaced (OpenEpochStream)
	// Open while an epoch's BeforeGpuWork commits the stages due before it (TryExecuteEpoch). Their tickets are submitted as
	// before, and their execution is emitted with the epoch's.
	bool joinOpen = false;
	// AfterEmission's work for the joined epochs, run once the outer epoch is emitted (or failed).
	std::vector<std::function<void()>> afterEmission;
	const char* externalLabel = "";

	// The stream-order guard. DXVK waits at the start of a submission and signals at its end, so waiting on off-stream work that
	// waits for the current list's signal would hang the GPU. The guard flushes first. Readers on other threads take streamOrderMutex.
	struct StreamPoint
	{
		VkSemaphore semaphore = VK_NULL_HANDLE;
		std::uint64_t value = 0;
	};
	// A semaphore DXVK's stream signals. open is the highest value signalled in DXVK's current command list. closed is the
	// highest value signalled in a list that has ended.
	struct StreamSignal
	{
		VkSemaphore semaphore = VK_NULL_HANDLE;
		std::uint64_t open = 0;
		std::uint64_t closed = 0;
	};
	// A compute or copy queue submission. dependencies holds, per semaphore, the highest value this submission or an earlier one
	// on its queue waits for. The queue runs its submissions in order, so a wait for this one is a wait for those too.
	struct OffStreamSubmission
	{
		std::uint64_t serial = 0;
		bool copy = false;
		std::vector<StreamPoint> signals;
		std::vector<StreamPoint> dependencies;
	};
	struct StreamEvent
	{
		std::uint64_t serial = 0;
		const char* kind = "";
		const char* label = "";
		std::uint64_t detail = 0;  // the off-stream submission's serial, or the segment's index
		std::uint8_t waits = 0;
		std::uint8_t signals = 0;
		bool truncated = false;
		std::array<StreamPoint, 10> points{};  // the waits first, then the signals
	};
	static constexpr std::size_t kOffStreamKept = 128;
	static constexpr std::size_t kStreamEvents = 512;
	mutable std::mutex streamOrderMutex;
	std::vector<StreamSignal> streamSignals;
	std::vector<VkSemaphore> offStreamSemaphores;          // every semaphore a compute or copy submission signalled
	std::deque<OffStreamSubmission> offStreamSubmissions;  // the latest kOffStreamKept of both queues, oldest first
	std::array<std::vector<StreamPoint>, 2> queueDependencies;  // the running maximum of each queue's waits: compute, copy
	std::uint64_t offStreamSerial = 0;
	std::unique_ptr<std::array<StreamEvent, kStreamEvents>> streamEvents = std::make_unique<std::array<StreamEvent, kStreamEvents>>();
	std::uint64_t streamEventCount = 0;
	std::uint64_t guardFlushes = 0;
	std::uint64_t guardUnordered = 0;
	std::uint32_t guardLogged = 0;

	static void RaiseTo(std::vector<StreamPoint>& a_points, VkSemaphore a_semaphore, std::uint64_t a_value)
	{
		const auto found = std::ranges::find(a_points, a_semaphore, &StreamPoint::semaphore);
		if (found == a_points.end())
			a_points.push_back({ a_semaphore, a_value });
		else
			found->value = (std::max)(found->value, a_value);
	}

	// The caller holds streamOrderMutex.
	template <class Wait, class Signal>
	void RecordStreamEventLocked(const char* a_kind, const char* a_label, std::uint64_t a_detail, std::span<const Wait> a_waits, std::span<const Signal> a_signals)
	{
		auto& event = (*streamEvents)[streamEventCount % kStreamEvents];
		event = {};
		event.serial = streamEventCount++;
		event.kind = a_kind;
		event.label = a_label ? a_label : "";
		event.detail = a_detail;
		std::size_t used = 0;
		for (const auto& wait : a_waits) {
			if (used == event.points.size()) {
				event.truncated = true;
				break;
			}
			event.points[used++] = { wait.semaphore, wait.value };
			++event.waits;
		}
		for (const auto& signal : a_signals) {
			if (used == event.points.size()) {
				event.truncated = true;
				break;
			}
			event.points[used++] = { signal.semaphore, signal.value };
			++event.signals;
		}
	}

	void RecordStreamEvent(const char* a_kind, const char* a_label, std::uint64_t a_detail = 0)
	{
		std::scoped_lock lock(streamOrderMutex);
		RecordStreamEventLocked<StreamPoint, StreamPoint>(a_kind, a_label, a_detail, {}, {});
	}

	// The caller holds streamOrderMutex.
	StreamSignal& StreamSignalLocked(VkSemaphore a_semaphore)
	{
		const auto found = std::ranges::find(streamSignals, a_semaphore, &StreamSignal::semaphore);
		if (found != streamSignals.end())
			return *found;
		return streamSignals.emplace_back(StreamSignal{ a_semaphore, 0, 0 });
	}

	// DXVK's current command list ended (a flush): every value signalled in it is closed.
	void NoteStreamClosed(const char* a_kind, const char* a_label)
	{
		std::scoped_lock lock(streamOrderMutex);
		for (auto& signal : streamSignals)
			signal.closed = (std::max)(signal.closed, signal.open);
		RecordStreamEventLocked<StreamPoint, StreamPoint>(a_kind, a_label, 0, {}, {});
	}

	// A submission enqueued in DXVK's stream. DXVK ended its command list first, and the submission is one of its own.
	void NoteEnqueued(const char* a_kind, const char* a_label, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals)
	{
		std::scoped_lock lock(streamOrderMutex);
		for (auto& signal : streamSignals)
			signal.closed = (std::max)(signal.closed, signal.open);
		for (const auto& signal : a_signals) {
			auto& state = StreamSignalLocked(signal.semaphore);
			state.closed = (std::max)(state.closed, signal.value);
		}
		RecordStreamEventLocked(a_kind, a_label, 0, a_waits, a_signals);
	}

	// External commands joined DXVK's current command list. Their signals stay open until the list ends.
	void NoteExternalCommands(const char* a_label, std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits,
		std::span<const RenderGraphRuntime::ExternalCommandsWait> a_signals)
	{
		std::scoped_lock lock(streamOrderMutex);
		for (const auto& signal : a_signals) {
			auto& state = StreamSignalLocked(signal.semaphore);
			state.open = (std::max)(state.open, signal.value);
		}
		RecordStreamEventLocked(a_signals.empty() ? "wait-only commands" : "commands", a_label, 0, a_waits, a_signals);
	}

	// A compute or copy queue submission, as the hook hands it to its submitter.
	void NoteOffStream(bool a_copy, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals)
	{
		std::scoped_lock lock(streamOrderMutex);
		auto& running = queueDependencies[a_copy ? 1 : 0];
		for (const auto& wait : a_waits)
			RaiseTo(running, wait.semaphore, wait.value);
		OffStreamSubmission submission;
		submission.serial = ++offStreamSerial;
		submission.copy = a_copy;
		for (const auto& signal : a_signals) {
			submission.signals.push_back({ signal.semaphore, signal.value });
			if (std::ranges::find(offStreamSemaphores, signal.semaphore) == offStreamSemaphores.end())
				offStreamSemaphores.push_back(signal.semaphore);
		}
		submission.dependencies = running;
		if (offStreamSubmissions.size() == kOffStreamKept)
			offStreamSubmissions.pop_front();
		offStreamSubmissions.push_back(std::move(submission));
		RecordStreamEventLocked(a_copy ? "copy submission" : "compute submission", "", offStreamSerial, a_waits, a_signals);
	}

	/** Render thread. Ends DXVK's command list when a wait would otherwise wait on its own list. Logs waits that can never be met. */
	void GuardStreamWaits(std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits, const char* a_label)
	{
		if (a_waits.empty())
			return;
		bool flush = false;
		std::uint64_t flushFor = 0;
		StreamPoint unordered{};
		std::uint64_t unorderedFor = 0;
		{
			std::scoped_lock lock(streamOrderMutex);
			if (offStreamSemaphores.empty())
				return;
			for (const auto& wait : a_waits) {
				if (std::ranges::find(offStreamSemaphores, wait.semaphore) == offStreamSemaphores.end())
					continue;
				// The wait ends with the first submission whose signal reaches its value.
				const OffStreamSubmission* awaited = nullptr;
				for (const auto& submission : offStreamSubmissions)
					if (std::ranges::any_of(submission.signals, [&](const StreamPoint& a_signal) { return a_signal.semaphore == wait.semaphore && a_signal.value >= wait.value; })) {
						awaited = &submission;
						break;
					}
				if (!awaited)
					continue;
				for (const auto& dependency : awaited->dependencies) {
					const auto signal = std::ranges::find(streamSignals, dependency.semaphore, &StreamSignal::semaphore);
					if (signal == streamSignals.end() || dependency.value <= signal->closed)
						continue;
					if (dependency.value <= signal->open) {
						flush = true;
						flushFor = awaited->serial;
					} else if (!unorderedFor) {
						unordered = dependency;
						unorderedFor = awaited->serial;
					}
				}
			}
		}
		if (flush) {
			globals::d3d::context->Flush();
			NoteStreamClosed("guard flush", a_label);
			std::uint32_t logged = 0;
			{
				std::scoped_lock lock(streamOrderMutex);
				++guardFlushes;
				if (guardLogged < 8)
					logged = ++guardLogged;
			}
			if (logged)
				logger::warn("[ORG] stream order: flushed DXVK's command list before {}'s wait. Off-stream submission #{} waits for a value that list "
							 "signals, so the list would have waited for itself. {}",
					a_label, flushFor, DescribeStreamOrder(32));
		}
		if (unorderedFor) {
			static const auto counterValue = deviceProcAddr ? reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(deviceProcAddr(adoptedDevice, "vkGetSemaphoreCounterValue")) : nullptr;
			std::uint64_t reached = 0;
			if (counterValue)
				(void)counterValue(vkDevice, unordered.semaphore, &reached);
			if (reached < unordered.value) {
				std::uint32_t logged = 0;
				{
					std::scoped_lock lock(streamOrderMutex);
					++guardUnordered;
					const StreamPoint point = unordered;
					RecordStreamEventLocked<StreamPoint, StreamPoint>("unordered wait", a_label, unorderedFor, { &point, 1 }, {});
					if (guardLogged < 8)
						logged = ++guardLogged;
				}
				if (logged)
					logger::error("[ORG] stream order: {} waits for off-stream submission #{}, which waits for {} {} (at {}). DXVK's stream has not "
								  "signalled that value, and this wait holds back what would: the GPU waits for itself. {}",
						a_label, unorderedFor, SemaphoreName(unordered.semaphore), unordered.value, reached, DescribeStreamOrder(48));
			}
		}
	}

	// A semaphore's name for the telemetry: the stream's own, the frame-wait timeline, a host timeline (t<index>), else its handle.
	std::string SemaphoreName(VkSemaphore a_semaphore) const
	{
		if (a_semaphore == streamPoint)
			return "streamPoint";
		if (a_semaphore == computeExit)
			return "computeExit";
		if (a_semaphore == copyExit)
			return "copyExit";
		if (a_semaphore == framePace)
			return "framePace";
		rhi::VulkanTimelineInfo info{};
		if (frameWaitTimeline && *frameWaitTimeline && rhi::QueryNativeTimeline(frameWaitTimeline->Get(), rhi::RHI_IID_VK_TIMELINE, &info, sizeof(info)) &&
			static_cast<VkSemaphore>(info.timeline) == a_semaphore)
			return "frameWait";
		if (host)
			for (const auto& [timeline, value] : host->PassedSealedPoint().points) {
				rhi::VulkanTimelineInfo hostInfo{};
				if (timeline && *timeline && rhi::QueryNativeTimeline(timeline->Get(), rhi::RHI_IID_VK_TIMELINE, &hostInfo, sizeof(hostInfo)) &&
					static_cast<VkSemaphore>(hostInfo.timeline) == a_semaphore)
					return fmt::format("t{}", (*timeline)->GetHandle().index);
			}
		return fmt::format("{}", static_cast<const void*>(a_semaphore));
	}

	std::string DescribeStreamOrder(std::size_t a_events) const
	{
		static const auto counterValue = deviceProcAddr ? reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(deviceProcAddr(adoptedDevice, "vkGetSemaphoreCounterValue")) : nullptr;
		std::vector<StreamEvent> events;
		std::vector<StreamSignal> signals;
		std::vector<OffStreamSubmission> submissions;
		std::uint64_t flushes = 0, unorderedWaits = 0;
		{
			std::scoped_lock lock(streamOrderMutex);
			const std::size_t count = (std::min)({ a_events, kStreamEvents, static_cast<std::size_t>(streamEventCount) });
			for (std::size_t i = count; i > 0; --i)
				events.push_back((*streamEvents)[(streamEventCount - i) % kStreamEvents]);
			signals = streamSignals;
			submissions.assign(offStreamSubmissions.begin(), offStreamSubmissions.end());
			flushes = guardFlushes;
			unorderedWaits = guardUnordered;
		}
		// Each semaphore's name and the value it has reached, looked up once.
		struct Named
		{
			VkSemaphore semaphore;
			std::string name;
			std::uint64_t reached;
		};
		std::deque<Named> names;
		const auto lookup = [&](VkSemaphore a_semaphore) -> const Named& {
			for (const auto& entry : names)
				if (entry.semaphore == a_semaphore)
					return entry;
			std::uint64_t reached = 0;
			if (counterValue && a_semaphore)
				(void)counterValue(vkDevice, a_semaphore, &reached);
			return names.emplace_back(Named{ a_semaphore, SemaphoreName(a_semaphore), reached });
		};
		std::string out = fmt::format("guard flushes {}, unordered waits {}; stream signals (open/closed/reached):", flushes, unorderedWaits);
		for (const auto& signal : signals) {
			const auto& entry = lookup(signal.semaphore);
			out += fmt::format(" {} {}/{}/{}", entry.name, signal.open, signal.closed, entry.reached);
		}
		// Only the off-stream submissions not done yet: their waits are the other side of a cycle.
		out += "; off-stream submissions not done:";
		for (const auto& submission : submissions) {
			bool done = !submission.signals.empty();
			for (const auto& signal : submission.signals)
				done = done && lookup(signal.semaphore).reached >= signal.value;
			if (done)
				continue;
			out += fmt::format("\n    #{} {} signals", submission.serial, submission.copy ? "copy" : "compute");
			for (const auto& signal : submission.signals)
				out += fmt::format(" {}={}", lookup(signal.semaphore).name, signal.value);
			out += "; waits (its own and the earlier ones' on its queue):";
			for (const auto& dependency : submission.dependencies) {
				const auto& entry = lookup(dependency.semaphore);
				out += fmt::format(" {}>={}", entry.name, dependency.value);
				if (entry.reached < dependency.value)
					out += fmt::format(" (at {}, PENDING)", entry.reached);
			}
		}
		out += fmt::format("; the last {} events, oldest first:", events.size());
		for (const auto& event : events) {
			out += fmt::format("\n    [{}] {}", event.serial, event.kind);
			if (event.label[0])
				out += fmt::format(" '{}'", event.label);
			if (event.detail)
				out += fmt::format(" #{}", event.detail);
			const std::size_t points = std::size_t{ event.waits } + event.signals;
			for (std::size_t i = 0; i < points; ++i) {
				const auto& point = event.points[i];
				const auto& entry = lookup(point.semaphore);
				if (i == 0 && event.waits)
					out += "; waits:";
				if (i == event.waits)
					out += "; signals:";
				out += fmt::format(" {}{}{}", entry.name, i < event.waits ? ">=" : "=", point.value);
				if (entry.reached < point.value)
					out += " (PENDING)";
			}
			if (event.truncated)
				out += " ...";
		}
		return out;
	}

	/**
	* Submits a queue's batches on a thread of its own, since vkQueueSubmit2 costs the render thread microseconds per call.
	* A failure disables the graph at the next epoch.
	*/
	struct ComputeSubmitter
	{
		struct Batch
		{
			VkQueue queue = VK_NULL_HANDLE;
			std::vector<VkSemaphoreSubmitInfo> waits, signals;
			std::vector<VkCommandBufferSubmitInfo> commandBuffers;
			bool stop = false;
		};
		org::async::InboxQueue<Batch> batches;
		std::counting_semaphore<> available{ 0 };
		std::atomic<std::uint64_t> pushed{ 0 }, submitted{ 0 };
		std::atomic<VkResult> failure{ VK_SUCCESS };
		std::thread thread;

		// Each batch carries its waits: the GPU waits, never this thread. The queue is the graph's alone.
		void Start(Impl& a_impl, const wchar_t* a_name)
		{
			thread = std::thread([this, &a_impl, a_name] {
				SetThreadDescription(GetCurrentThread(), a_name);
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
				for (;;) {
					available.acquire();
					Batch batch;
					if (!batches.TryPop(batch))
						continue;
					if (batch.stop)
						return;
					VkSubmitInfo2 submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
					submit.waitSemaphoreInfoCount = static_cast<uint32_t>(batch.waits.size());
					submit.pWaitSemaphoreInfos = batch.waits.data();
					submit.commandBufferInfoCount = static_cast<uint32_t>(batch.commandBuffers.size());
					submit.pCommandBufferInfos = batch.commandBuffers.data();
					submit.signalSemaphoreInfoCount = static_cast<uint32_t>(batch.signals.size());
					submit.pSignalSemaphoreInfos = batch.signals.data();
					VkResult result;
					{
						ZoneScopedN("CS.ORG.ComputeSubmit");
						result = a_impl.SubmitOwnQueue(batch.queue, submit);
					}
					if (result != VK_SUCCESS) {
						auto expected = VK_SUCCESS;
						failure.compare_exchange_strong(expected, result);
					}
					submitted.fetch_add(1, std::memory_order_release);
					submitted.notify_all();
				}
			});
		}
		void Push(Batch&& a_batch)
		{
			pushed.fetch_add(1, std::memory_order_relaxed);
			batches.Push(std::move(a_batch));
			available.release();
		}
		/** @brief Waits until every batch pushed so far is submitted (teardown). */
		void Flush()
		{
			const auto target = pushed.load(std::memory_order_relaxed);
			for (auto done = submitted.load(std::memory_order_acquire); done < target; done = submitted.load(std::memory_order_acquire))
				submitted.wait(done, std::memory_order_acquire);
		}
		~ComputeSubmitter() { Stop(); }
		void Stop()
		{
			if (!thread.joinable())
				return;
			Flush();
			Batch stop;
			stop.stop = true;
			batches.Push(std::move(stop));
			available.release();
			thread.join();
		}
	};
	ComputeSubmitter computeSubmitter;
	ComputeSubmitter copySubmitter;

	// One epoch's way through DXVK's stream (guest mode). The render thread makes it when the epoch starts, and the epoch's tickets
	// carry it (GraphHost::SetSubmissionContext). The queue hook fills it in on the submission thread while that thread finishes
	// them. DXVK's CS thread reads it once the epoch's execution is finished (EmitEpoch).
	struct EpochStream
	{
		uint64_t entry = 0;  // the streamPoint value signalled at the epoch's place
		bool computeEntered = false;
		bool copyEntered = false;
		std::vector<VkSemaphoreSubmitInfo> tail;   // the compute and copy queues' last exit values
		std::vector<VkSemaphoreSubmitInfo> waits;  // scratch for an entry submission's waits
	};
	PFN_vkDestroySemaphore destroySemaphore = nullptr;
	PFN_vkWaitSemaphores waitSemaphores = nullptr;
	// A timeline DXVK's stream signals with each paced frame's number. Lives as long as the device, since its last signal may still be queued.
	VkSemaphore framePace = VK_NULL_HANDLE;
	uint64_t framePaceValue = 0;  // the last value enqueued
	uint64_t framePaceWaits = 0, framePaceWaited = 0;  // waits that blocked, and their total time (us)
	uint32_t frameLatency = 2;    // CS_FRAME_LATENCY
	bool framePaceSignalled = false;  // this frame enqueued one
	std::vector<std::function<void()>> presentWaits;  // WaitBeforePresent: the next present's, render owner only
	std::shared_ptr<rhi::DevicePtr> device = std::make_shared<rhi::DevicePtr>();
	// The kept recordings' timestamp mode chosen at startup, and whether the profiler's consumers have it per pass now
	// (FollowProfilerTimestamps). profilerIdleFrames counts frames since the profiler was last active.
	org::RenderGraph::RecordingTimestampMode startupTimestampMode = org::RenderGraph::RecordingTimestampMode::Off;
	bool timestampModeForced = false;  // CS_ORG_RECORDING_TIMESTAMPS was set: the profiler leaves the mode alone
	bool profilerTimestamps = false;
	std::uint32_t profilerIdleFrames = 0;
	// ORG's runtime on the adopted device: outlives the host, goes before the device.
	std::shared_ptr<org::Runtime> orgRuntime;
	std::unique_ptr<org::GraphHost> host;
	// The host's structural builds, off the render thread. Destroyed before the host, so its thread stops and its graphs drop first.
	std::unique_ptr<RenderGraph::BuildManager> builds;
	std::shared_ptr<rhi::TimelinePtr> frameWaitTimeline;  // FrameWaitTimeline
	// Any device timeline, for NativeTimelinePoint. The frame-wait timeline cannot serve, since devices without a transfer family lack it.
	rhi::TimelinePtr nativeTimelines;
	std::atomic<bool> faulted = false;
	// Segments whose failed epoch was logged, a bit each. Cleared when the segment submits again. Render thread.
	std::uint64_t failedEpochsLogged = 0;
	std::uint64_t copiesBusyLogged = 0; // segments whose published copies were all busy, logged once each

	// The thread that drives the D3D11 immediate context (the one running epochs).
	// Its submissions go into DXVK's command stream; other threads submit directly.
	std::atomic<DWORD> streamThread = 0;
	// Submissions handed to DXVK's stream, and how many of those reached the queue.
	std::atomic<uint64_t> streamEnqueued = 0;
	std::atomic<uint64_t> streamSubmitted = 0;

	// RenderGraphRuntime::InStreamEpochs: the async epochs executed in DXVK's own command stream.
	std::vector<std::uint32_t> inStreamEpochs;
	std::uint64_t submittedSegments = 0;  // since TakeSubmittedSegments

	// With enqueueSubmissions, the hook's submissions are copied here and sent to DXVK together at the epoch's end.
	// The submit info is only valid during the call. Nothing waits on them on the CPU before then.
	struct PendingSubmit
	{
		std::vector<VkSemaphoreSubmitInfo> waits;
		std::vector<VkCommandBufferSubmitInfo> commandBuffers;
		std::vector<VkSemaphoreSubmitInfo> signals;
	};
	bool batching = false;
	std::atomic<uint64_t> offThreadSubmits = 0;
	std::vector<PendingSubmit> pendingSubmits;  // [0, pendingCount) in use; capacity kept across epochs
	std::size_t pendingCount = 0;
	std::vector<VkSubmitInfo2> pendingInfos;

	// Hands the epoch's collected submissions to DXVK as one enqueue. False when DXVK rejected them.
	bool FlushPendingSubmits(const char* a_label)
	{
		batching = false;
		if (!pendingCount)
			return true;
		pendingInfos.assign(pendingCount, VkSubmitInfo2{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 });
		for (std::size_t i = 0; i < pendingCount; ++i) {
			const auto& pending = pendingSubmits[i];
			auto& info = pendingInfos[i];
			info.waitSemaphoreInfoCount = static_cast<uint32_t>(pending.waits.size());
			info.pWaitSemaphoreInfos = pending.waits.data();
			info.commandBufferInfoCount = static_cast<uint32_t>(pending.commandBuffers.size());
			info.pCommandBufferInfos = pending.commandBuffers.data();
			info.signalSemaphoreInfoCount = static_cast<uint32_t>(pending.signals.size());
			info.pSignalSemaphoreInfos = pending.signals.data();
		}
		DxvkOrgInteropSubmissionBatch batch{};
		batch.version = DXVK_ORG_INTEROP_VERSION;
		batch.submitCount = static_cast<uint32_t>(pendingCount);
		batch.submits = pendingInfos.data();
		batch.onSubmitted = &Impl::OnStreamSubmitted;
		batch.user = this;
		batch.label = a_label;
		const std::size_t enqueued = pendingCount;
		pendingCount = 0;
		streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
		if (FAILED(enqueueSubmissions(globals::d3d::device, &batch))) {
			streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
			return false;
		}
		for (std::size_t i = 0; i < enqueued; ++i)
			NoteEnqueued("graph submission", a_label, pendingSubmits[i].waits, pendingSubmits[i].signals);
		return true;
	}

	// ORG's pass timestamps per segment. Each run's segment is kept by frame number until its timestamps return.
	static constexpr std::size_t kSegments = static_cast<std::size_t>(Segment::Count);
	// Indexed by host frame number. The ring holds far more runs than are ever in flight.
	static constexpr std::size_t kSegmentRing = 2048;
	static_assert(kSegmentRing >= 4 * (RenderGraphRuntime::kRunCapacity + kSegments));
	struct PassTime
	{
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;
	};
	struct SegmentTime
	{
		std::map<std::string, PassTime> passes;
		double spanMs = 0.0;
		std::uint32_t epochs = 0;
	};
	// Written by the render thread, read when timestamps return, on the host's thread with async epochs.
	std::array<std::atomic<Segment>, kSegmentRing> frameSegments{};
	// The frame each host frame's epoch ran in while a timestamp trace collects. 0 when not collected.
	std::array<std::atomic<std::uint64_t>, kSegmentRing> frameTimestampFrames{};
	// Pacing measurement. Each host frame's begin frame (RenderGraph::FrameClock), and how far Begin ran ahead.
	std::array<std::atomic<std::uint64_t>, kSegmentRing> frameGameFrames{};
	std::array<std::uint64_t, 10> aheadCounts{};
	std::uint64_t aheadPeak = 0, aheadPeakSession = 0, aheadFrames = 0;
	std::array<SegmentTime, kSegments> segmentTimes{};
	// Per segment, each profiler name its timed epochs reported and how many of them since left it out. A segment can run
	// several epochs a frame with different passes (Interface, ImageSpace, EngineDraws), so a pass counts as stopped only
	// after kStoppedEpochs of them. It is then marked skipped, so its row reads 0 rather than its last time until it retires.
	static constexpr std::uint32_t kStoppedEpochs = 16;
	static constexpr std::uint32_t kForgottenEpochs = 256;
	std::array<std::unordered_map<std::string, std::uint32_t>, kSegments> profiledPasses{};
	std::uint32_t timedEpochs = 0;
	std::uint32_t completedFrames = 0;  // callbacks, timed or not: tells "no readback" from "no timestamps"

	// One epoch's pass timings. With async epochs the host's thread reads them and hands batches to the render thread
	// through completedInbox, publishing only once the previous batch was taken.
	struct CompletedPass
	{
		std::string name;
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;
	};
	struct CompletedEpoch
	{
		std::size_t segment = kSegments;
		double spanMs = 0.0;
		bool timed = false;
		std::vector<CompletedPass> passes;
		// Passes on the compute queue: their ticks are that queue's, so they stay out of the graphics queue's exclusive times.
		std::vector<CompletedPass> otherQueuePasses;
		// While a timestamp trace collects: the frame the epoch ran in, and every range it timed (passes and barrier batches).
		std::uint64_t timestampFrame = 0;
		std::vector<GpuCounters::Timestamps::Range> ranges;
	};
	std::vector<CompletedEpoch> hostPending;  // the host's thread only
	std::atomic<std::shared_ptr<std::vector<CompletedEpoch>>> completedInbox;

	void Aggregate(CompletedEpoch& a_epoch)
	{
		++completedFrames;
		if (a_epoch.timestampFrame)
			GpuCounters::Timestamps::Completed(a_epoch.timestampFrame, std::move(a_epoch.ranges));
		if (a_epoch.segment >= kSegments)
			return;
		const auto epochSegment = static_cast<Segment>(a_epoch.segment);
		std::vector<std::string> reported;
		// Leave out passes with nothing to do, which cost a few microseconds of empty timestamps.
		const auto report = [&](const std::string& a_pass, double a_ms) {
			if (!globals::profiler || a_ms < kProfilerMinPassMs)
				return;
			auto name = ProfilerName(epochSegment, a_pass);
			globals::profiler->AddExternalSample(name, static_cast<float>(a_ms));
			reported.push_back(std::move(name));
		};
		for (const auto& completed : a_epoch.otherQueuePasses)
			report(completed.name + " [compute]", completed.inclusiveMs);
		if (!a_epoch.timed)
			return;
		auto& segmentTime = segmentTimes[a_epoch.segment];
		for (const auto& completed : a_epoch.passes) {
			auto& pass = segmentTime.passes[completed.name];
			pass.inclusiveMs += completed.inclusiveMs;
			pass.exclusiveMs += completed.exclusiveMs;
			report(completed.name, completed.exclusiveMs);
		}
		segmentTime.spanMs += a_epoch.spanMs;
		++segmentTime.epochs;
		++timedEpochs;
		if (globals::profiler) {
			auto& absent = profiledPasses[a_epoch.segment];
			for (auto& [name, epochs] : absent)
				if (++epochs > kStoppedEpochs)
					globals::profiler->MarkPassSkipped(name);
			std::erase_if(absent, [](const auto& a_entry) { return a_entry.second > kForgottenEpochs; });
			for (auto& name : reported)
				absent.insert_or_assign(std::move(name), 0u);
		}
	}

	// Render thread: the timings the host's thread has read back since the last call.
	void TakeCompletedEpochs()
	{
		if (auto batch = completedInbox.exchange(nullptr, std::memory_order_acq_rel))
			for (auto& epoch : *batch)
				Aggregate(epoch);
	}

	void OnCompletedFrame(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats)
	{
		GpuTimingSource::OnCompletedFrame(a_frameNumber, a_stats);
		// The frame clock's gpuCompleted: the begin frame of the epoch that completed.
		RenderGraphRuntime::NoteGpuCompleted(frameGameFrames[a_frameNumber % kSegmentRing].load(std::memory_order_acquire));
		CompletedEpoch epoch;
		ReadCompletedEpoch(a_frameNumber, a_stats, epoch);
		hostPending.push_back(std::move(epoch));
		std::shared_ptr<std::vector<CompletedEpoch>> expected;
		auto batch = std::make_shared<std::vector<CompletedEpoch>>(std::move(hostPending));
		if (!completedInbox.compare_exchange_strong(expected, batch, std::memory_order_acq_rel))
			hostPending = std::move(*batch);  // not taken yet: publish with the next one
		else
			hostPending.clear();
	}

	void ReadCompletedEpoch(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats, CompletedEpoch& a_out)
	{
		const auto segmentIndex = static_cast<std::size_t>(frameSegments[a_frameNumber % kSegmentRing].load(std::memory_order_acquire));
		a_out.segment = segmentIndex;
		a_out.timestampFrame = frameTimestampFrames[a_frameNumber % kSegmentRing].exchange(0, std::memory_order_acq_rel);
		// Every timestamp pair the run's completion read: the graph's per-frame passes (the shared pool, graphics queue)
		// and the recordings kept across frames (their own queries, every queue, and their barrier batches).
		const auto& timestamps = a_stats.GetCompletedTimestamps();
		const double toMs = a_stats.GetGpuTicksToMilliseconds();
		// The first three host frames, three more while a timestamp trace collects, and one in every 8192 for the steady state.
		static std::uint32_t described = 0;
		if (described < 3 || (a_out.timestampFrame && described < 6) || a_frameNumber % 8192 == 0) {
			++described;
			std::size_t replayed = 0, otherQueue = 0, barriers = 0;
			for (const auto& timestamp : timestamps) {
				replayed += timestamp.replayed;
				otherQueue += timestamp.queueKind != rhi::QueueKind::Graphics;
				barriers += timestamp.kind == org::runtime::TimestampRangeKind::Barrier;
			}
			logger::info("[ORG] completed frame {}: {} timestamp pairs read back ({} from kept recordings, {} on other queues, {} barrier batches), {:.6f} ms per tick",
				a_frameNumber, timestamps.size(), replayed, otherQueue, barriers, toMs);
		}
		// RequestTimestampDump logs each graphics range of every epoch in GPU order.
		if (timestampDumps.load(std::memory_order_relaxed) > 0 && timestampDumps.fetch_sub(1, std::memory_order_relaxed) > 0) {
			std::vector<const org::runtime::CompletedTimestamp*> sorted;
			for (const auto& timestamp : timestamps)
				if (timestamp.queueKind == rhi::QueueKind::Graphics && timestamp.beginTick)
					sorted.push_back(&timestamp);
			std::ranges::sort(sorted, [](auto* a, auto* b) { return a->beginTick < b->beginTick || (a->beginTick == b->beginTick && a->endTick < b->endTick); });
			const std::uint64_t origin = sorted.empty() ? 0 : sorted.front()->beginTick;
			logger::info("[TSDUMP] frame {} ({}): {} graphics ranges of {} timestamp pairs", a_frameNumber,
				segmentIndex < kSegments ? SegmentLabel(static_cast<Segment>(segmentIndex)) : "no fragment source's", sorted.size(), timestamps.size());
			for (const auto* t : sorted)
				logger::info("[TSDUMP] {:10.2f} {:10.2f} {:8.2f} k{} r{} o{} {}", double(t->beginTick - origin) * toMs * 1000.0,
					double(t->endTick - origin) * toMs * 1000.0, double(t->endTick - t->beginTick) * toMs * 1000.0, static_cast<int>(t->kind),
					t->replayed ? 1 : 0, t->occurrence, t->name);
		}
		if (segmentIndex >= kSegments)
			return;
		if (a_out.timestampFrame) {
			a_out.ranges.reserve(timestamps.size());
			for (const auto& timestamp : timestamps) {
				GpuCounters::Timestamps::Range range;
				range.name = std::string(timestamp.name);
				range.queue = timestamp.queueKind == rhi::QueueKind::Graphics ? GpuCounters::Timestamps::Queue::Graphics :
				              timestamp.queueKind == rhi::QueueKind::Compute  ? GpuCounters::Timestamps::Queue::Compute :
				                                                                GpuCounters::Timestamps::Queue::Copy;
				range.barrier = timestamp.kind == org::runtime::TimestampRangeKind::Barrier;
				range.nested = timestamp.kind == org::runtime::TimestampRangeKind::Sub;
				range.replayed = timestamp.replayed;
				range.us = timestamp.milliseconds * 1000.0;
				range.beginTick = timestamp.beginTick;
				range.endTick = timestamp.endTick;
				range.usPerTick = toMs * 1000.0;
				a_out.ranges.push_back(std::move(range));
			}
		}
		struct Sample
		{
			std::string_view name;
			std::uint64_t begin;
			std::uint64_t end;
		};
		std::vector<Sample> samples;
		for (const auto& timestamp : timestamps) {
			if (timestamp.kind != org::runtime::TimestampRangeKind::Pass || !timestamp.beginTick || timestamp.endTick < timestamp.beginTick)
				continue;
			if (timestamp.queueKind == rhi::QueueKind::Graphics)
				samples.push_back({ timestamp.name, timestamp.beginTick, timestamp.endTick });
			else
				a_out.otherQueuePasses.push_back({ std::string(timestamp.name), timestamp.milliseconds, timestamp.milliseconds });
		}
		if (samples.empty() || toMs <= 0.0)
			return;
		std::sort(samples.begin(), samples.end(), [](const Sample& a, const Sample& b) { return a.begin < b.begin; });
		std::uint64_t previousEnd = samples.front().begin;
		for (const auto& sample : samples) {
			CompletedPass pass{ std::string(sample.name) };
			pass.inclusiveMs = double(sample.end - sample.begin) * toMs;
			const std::uint64_t from = (std::max)(previousEnd, sample.begin);
			pass.exclusiveMs = sample.end > from ? double(sample.end - from) * toMs : 0.0;
			previousEnd = (std::max)(previousEnd, sample.end);
			a_out.passes.push_back(std::move(pass));
		}
		a_out.spanMs = double(previousEnd - samples.front().begin) * toMs;
		a_out.timed = true;
	}

	static constexpr double kProfilerMinPassMs = 0.003;

	/** @brief The feature whose client made a pass, from the client id the pass name starts with. Null for the engine's and CS's own. */
	static const char* PassFeature(std::string_view a_pass)
	{
		static constexpr std::pair<std::string_view, const char*> kClients[] = {
			{ "cs.pp", "PostProcessing" },
			{ "cs.upscaling", "Upscaling" },
			{ "cs.screenshot", "Screenshot" },
			{ "cs.hdr", "HDRDisplay" },
			{ "cs.effects11", "Effects11" },
			{ "cs.e11-rays", "Effects11" },
			{ "cs.volumetric-lighting", "VolumetricLighting" },
			{ "cs.volumetric-shadows", "VolumetricShadows" },
			{ "cs.llf", "LightLimitFix" },
			{ "cs.dyncubemaps", "DynamicCubemaps" },
			{ "cs.subsurface", "SubsurfaceScattering" },
			{ "cs.skylighting", "Skylighting" },
			{ "cs.exp-height-fog", "ExponentialHeightFog" },
			{ "cs.view-atmosphere", "ViewAtmosphere" },
			{ "cs.ssgi", "ScreenSpaceGI" },
			{ "cs.screen-space-shadows", "ScreenSpaceShadows" },
			{ "cs.cloud-shadows", "CloudShadows" },
			{ "cs.terrain-blending", "TerrainBlending" },
			{ "cs.terrain-shadows", "TerrainShadows" },
			{ "cs.ibl", "ImageBasedLighting" },
			{ "cs.physical-sky", "PhysicalSky" },
			{ "cs.grass-collision", "GrassCollision" },
			{ "cs.texstream", "TextureStreaming" },
			{ "cs.dclf", "DrawcallLimitFix" },
			{ "cs.water", "DrawcallLimitFix" },
			{ "cs.precipitation", "DrawcallLimitFix" },
			{ "cs.decals", "DrawcallLimitFix" },
			{ "cs.blood-splatter", "DrawcallLimitFix" },
			{ "cs.shadow-mask", "DrawcallLimitFix" },
			{ "cs.sky", "DrawcallLimitFix" },
			{ "cs.menu-scenes", "DrawcallLimitFix" },
		};
		for (const auto& [client, feature] : kClients)
			if (a_pass.starts_with(client) && (a_pass.size() == client.size() || a_pass[client.size()] == '.'))
				return feature;
		return nullptr;
	}

	// "<Feature>::<segment> / <pass>" so the profiler groups passes by feature, and the menu's feature cost chip finds them. An
	// anchor's or stage's pass goes under the feature its client belongs to. These are an epoch's only timings, since a D3D11
	// timer around ExecuteEpoch would also count queue idle time.
	static std::string ProfilerName(Segment a_segment, const std::string& a_pass)
	{
		switch (a_segment) {
		case Segment::ZPrepass:
			return "DrawcallLimitFix::Z-prepass / " + a_pass;
		case Segment::MainOpaque:
			return "DrawcallLimitFix::Main opaque / " + a_pass;
		case Segment::ShadowView:
			return "DrawcallLimitFix::Shadow views / " + a_pass;
		case Segment::SkyOcclusion:
			return "DrawcallLimitFix::Skylighting occlusion / " + a_pass;
		case Segment::Reflection:
			return "DrawcallLimitFix::Reflection faces / " + a_pass;
		case Segment::Forward:
			return "DrawcallLimitFix::Forward / " + a_pass;
		case Segment::FirstPersonDepth:
			return "DrawcallLimitFix::First-person depth / " + a_pass;
		case Segment::FirstPerson:
			return "DrawcallLimitFix::First person / " + a_pass;
		case Segment::WaterMask:
			return "DrawcallLimitFix::Water mask / " + a_pass;
		case Segment::WaterSurface:
			return "DrawcallLimitFix::Water surface / " + a_pass;
		default:
			if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment))) {
				// "FrameAnchors::Tonemap / " becomes "PostProcessing::Tonemap / " for a Post Processing pass.
				const std::string_view profiler = anchor->profiler;
				const auto separator = profiler.find("::");
				if (const char* feature = PassFeature(a_pass); feature && separator != std::string_view::npos)
					return std::format("{}::{}{}", feature, profiler.substr(separator + 2), a_pass);
				return anchor->profiler + a_pass;
			}
			break;
		}
		return "RenderGraph::" + a_pass;
	}

	// Render thread, for the epoch a host frame runs: its segment, and while a timestamp trace collects, the frame it runs in.
	void MarkEpoch(std::uint64_t a_hostFrame, Segment a_segment)
	{
		const std::uint64_t timestampFrame = GpuCounters::Timestamps::Collecting() ? GpuCounters::Timestamps::CurrentFrame() + 1 : 0;
		frameTimestampFrames[a_hostFrame % kSegmentRing].store(timestampFrame, std::memory_order_release);
		frameSegments[a_hostFrame % kSegmentRing].store(a_segment, std::memory_order_release);
		frameGameFrames[a_hostFrame % kSegmentRing].store(RenderGraph::FrameClock::BeginFrame(), std::memory_order_release);
		if (timestampFrame)
			GpuCounters::Timestamps::Submitted(timestampFrame);
		GpuTimingSource::OnEpochSubmitted(a_hostFrame, SegmentLabel(a_segment));
	}

	static void NoCommands(void*, VkCommandBuffer) {}

	// One segment of an in-stream epoch's execution, for its callback on DXVK's CS thread (which frees it).
	struct StreamSegment
	{
		std::shared_ptr<org::ExternalEpochExecution> execution;
		std::size_t index = 0;
		rhi::Device device;
	};
	static void StreamSegmentCallback(void* a_user, VkCommandBuffer a_commandBuffer)
	{
		std::unique_ptr<StreamSegment> segment(static_cast<StreamSegment*>(a_user));
		ZoneScopedN("CS.ORG.StreamSegment");
		// Later segments run only after a failed one, so they are left undone too.
		if (segment->execution->ExecutedSegments() != segment->index) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG] an in-stream epoch's segment ran out of order: it and the ones after it draw nothing");
			return;
		}
		auto adopted = rhi::vulkan::AdoptCommandBuffer(segment->device, a_commandBuffer, rhi::QueueKind::Graphics);
		if (!adopted) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG] DXVK's command buffer could not be adopted: an in-stream epoch's segment draws nothing");
			return;
		}
		try {
			segment->execution->Execute(segment->index, adopted.Get());
		} catch (const std::exception& e) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG] an in-stream epoch's segment failed: {}", e.what());
		}
	}
	// Render thread: opens an epoch's stream state, which the epoch's tickets carry. Returns the one it replaces.
	std::shared_ptr<EpochStream> OpenEpochStream()
	{
		auto outer = std::move(epochStream);
		epochStream = std::make_shared<EpochStream>();
		epochStream->entry = ++streamPointValue;
		host->SetSubmissionContext(epochStream);
		return outer;
	}

	// Render thread: closes the open epoch's stream state and puts a_outer back. Returns the epoch's.
	std::shared_ptr<EpochStream> CloseEpochStream(std::shared_ptr<EpochStream> a_outer)
	{
		auto stream = std::exchange(epochStream, std::move(a_outer));
		host->SetSubmissionContext(epochStream);
		return stream;
	}

	// What DXVK's CS thread records in an epoch's place in the stream (EmitEpoch).
	struct DeferredEpoch
	{
		Impl* impl = nullptr;
		std::shared_ptr<org::ExternalEpochExecution> execution;  // null: none
		std::shared_ptr<EpochStream> stream;                       // null: no entry and no exit
		const char* label = "";
		bool execute = true;  // false: the segments are signalled unexecuted
		bool recorded = false;  // the caller records each segment itself (recorder)
		RenderGraphRuntime::SegmentRecorder recorder{};
		rhi::Device device;
	};

	// DXVK's CS thread, in the epoch's place. Waits until the submission thread finished the epoch's tickets, then records:
	// - the entry: everything before it signals streamPoint. When the compute or copy queue waits for that point, DXVK's list ends
	//   here, so that work waits only for what came before the epoch.
	// - each segment, as one external command with its waits and signals; a split segment starts a new list.
	// - the exit: the stream waits for the epoch's compute and copy work, in a new list when the execution's exitSplit says so.
	static void RecordDeferredEpoch(void* a_user, const DxvkOrgInteropStreamRecorder* a_recorder)
	{
		std::unique_ptr<DeferredEpoch> epoch(static_cast<DeferredEpoch*>(a_user));
		ZoneScopedN("CS.ORG.DeferredEpoch");
		auto& self = *epoch->impl;
		const auto* execution = epoch->execution.get();
		bool finished = true;
		if (execution) {
			ZoneScopedN("CS.ORG.DeferredEpoch.WaitFinished");
			finished = execution->WaitFinished();
		}
		if (!finished) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG] {}: the submission thread failed this epoch's tickets; its segments are signalled unexecuted", epoch->label);
		}
		const bool execute = epoch->execute && finished;
		// DXVK's CS thread is one thread: the scratch is reused across epochs.
		thread_local std::vector<VkSemaphoreSubmitInfo> waits, signals;
		const auto point = [](VkSemaphore a_semaphore, std::uint64_t a_value) {
			return VkSemaphoreSubmitInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, a_semaphore, a_value, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
		};
		const auto record = [&](PFN_dxvkOrgInteropCommandBufferCallback a_callback, void* a_callbackUser, bool a_commands, bool a_split, const char* a_kind) {
			DxvkOrgInteropExternalCommands commands{};
			commands.version = DXVK_ORG_EXTERNAL_COMMANDS_VERSION;
			commands.flags = a_commands ? (DXVK_ORG_EXTERNAL_COMMANDS_BINDS_STATE | DXVK_ORG_EXTERNAL_COMMANDS_FULL_BARRIER) : 0u;
			commands.callback = a_callback;
			commands.user = a_callbackUser;
			commands.waitCount = static_cast<std::uint32_t>(waits.size());
			commands.waits = waits.data();
			commands.signalCount = static_cast<std::uint32_t>(signals.size());
			commands.signals = signals.data();
			commands.label = epoch->label;
			const bool recorded = SUCCEEDED(a_recorder->record(a_recorder->context, &commands, a_split ? VK_TRUE : VK_FALSE));
			std::scoped_lock lock(self.streamOrderMutex);
			if (a_split)
				self.RecordStreamEventLocked<StreamPoint, StreamPoint>("segment split", epoch->label, 0, {}, {});
			self.RecordStreamEventLocked<VkSemaphoreSubmitInfo, VkSemaphoreSubmitInfo>(recorded ? a_kind : "rejected by DXVK", epoch->label, 0, waits, signals);
			return recorded;
		};
		bool split = false;
		if (const auto* stream = epoch->stream.get()) {
			waits.clear();
			signals.clear();
			// Values only grow. An epoch emitted after a later-started one (nested) is entered by that one's point already.
			// Without off-stream queues (no streamPoint) nothing waits for an entry.
			if (self.streamPoint && stream->entry > self.signalledEntry) {
				signals.push_back(point(self.streamPoint, stream->entry));
				self.signalledEntry = stream->entry;
				(void)record(&NoCommands, nullptr, false, false, "entry");
			}
			split = stream->computeEntered || stream->copyEntered;
		}
		const std::size_t segments = execution ? execution->segments.size() : 0;
		// A caller's own recording runs once even without segments (it draws, and drains its queues).
		const std::size_t parts = epoch->recorded ? (std::max<std::size_t>)(segments, 1) : segments;
		for (std::size_t index = 0; index < parts; ++index) {
			waits.clear();
			signals.clear();
			if (index == 0 && epoch->recorded && epoch->recorder.firstWait.semaphore)
				waits.push_back(point(epoch->recorder.firstWait.semaphore, epoch->recorder.firstWait.value));
			bool resolved = true;
			if (index < segments) {
				const auto& segment = execution->segments[index];
				split = split || (segment.split && index);
				for (const auto& wait : segment.waits)
					if (const auto converted = NativeTimelinePoint(wait); converted.semaphore)
						waits.push_back(point(converted.semaphore, converted.value));
				for (const auto& signal : segment.signals) {
					const auto converted = NativeTimelinePoint(signal);
					resolved = resolved && converted.semaphore;
					if (converted.semaphore)
						signals.push_back(point(converted.semaphore, converted.value));
				}
			}
			if (!resolved) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::error("[ORG] {}: a segment's signal is not on one of the host's timelines; it is left out", epoch->label);
			}
			if (!execute || !resolved) {
				(void)record(&NoCommands, nullptr, false, split, "segment signalled unexecuted");
			} else if (epoch->recorded) {
				auto wrapper = std::make_shared<rhi::CommandListPtr>();
				auto* commands = new AdoptedCommands{ epoch->recorder.record, epoch->recorder.user, epoch->device, wrapper };
				if (record(&RecordAdoptedCommands, commands, true, split, "commands")) {
					// Released at a frame's end behind that frame's work, which covers these commands.
					const std::lock_guard lock(self.frameEndLock);
					self.frameEndReleases.push_back(std::move(wrapper));
				} else {
					delete commands;
				}
			} else {
				auto* user = new StreamSegment{ epoch->execution, index, epoch->device };
				if (!record(&StreamSegmentCallback, user, true, split, "commands"))
					delete user;
			}
			split = false;
		}
		if (const auto* stream = epoch->stream.get(); stream && !stream->tail.empty()) {
			waits.assign(stream->tail.begin(), stream->tail.end());
			signals.clear();
			for (auto& wait : waits)
				wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			(void)record(&NoCommands, nullptr, false, split || (execution && execution->exitSplit), "exit wait");
		}
	}

	// Render thread, guest mode. Puts an epoch in its place in DXVK's stream. DXVK's CS thread records it there once the
	// submission thread finished the epoch's tickets (RecordDeferredEpoch). a_execute false signals the segments unexecuted.
	// a_recorder records each segment in place of its execution. False when DXVK took nothing.
	bool EmitEpoch(std::shared_ptr<org::ExternalEpochExecution> a_execution, std::shared_ptr<EpochStream> a_stream, bool a_execute,
		const char* a_label, const RenderGraphRuntime::SegmentRecorder* a_recorder = nullptr)
	{
		if (native || (!a_execution && !a_stream && !a_recorder))
			return true;
		ZoneScopedN("CS.ORG.EmitEpoch");
		// Stages whose commit point this is commit first.
		FrameAnchors::BeforeGpuWork("external commands");
		const std::uint64_t entry = a_stream ? a_stream->entry : 0;
		auto epoch = std::make_unique<DeferredEpoch>(DeferredEpoch{ this, std::move(a_execution), std::move(a_stream), a_label, a_execute,
			a_recorder != nullptr, a_recorder ? *a_recorder : RenderGraphRuntime::SegmentRecorder{}, host->Device() });
		if (FAILED(emitDeferredExternalCommands(globals::d3d::device, &RecordDeferredEpoch, epoch.get())))
			return false;
		(void)epoch.release();  // the callback's
		if (entry)
			emittedEntry = entry;
		return true;
	}

	// Render thread: emits the open external epoch and closes it (EmitExternalEpoch, CloseExternalEpoch).
	bool CloseExternal(bool a_execute, const RenderGraphRuntime::SegmentRecorder* a_recorder)
	{
		externalOpen = false;
		RecordStreamEvent(a_execute ? "external epoch emitted" : "external epoch closed, not emitted", externalLabel);
		auto stream = CloseEpochStream(std::move(externalOuter));
		return EmitEpoch(std::move(externalExecution), std::move(stream), a_execute, externalLabel, a_recorder);
	}

	// Render thread. Emits an external epoch nobody emitted, its segments unexecuted, before the next epoch.
	void CloseLeftOpenExternal()
	{
		if (!externalOpen)
			return;
		static std::atomic_flag logged;
		if (!logged.test_and_set())
			logger::error("[ORG] {}: an external epoch was not emitted; its segments are signalled unexecuted at the next epoch", externalLabel);
		RecordStreamEvent("external left open", externalLabel);
		if (!CloseExternal(false, nullptr))
			logger::error("[ORG] {}: DXVK rejected the epoch's commands", externalLabel);
	}

	// Queue-level calls on DXVK's device go under DXVK's submission lock. BasicRHI submits through Submit, and the compute queue
	// is only submitted to there (see computeQueue).
	static void LockQueue(void* a_user, VkQueue)
	{
		static_cast<Impl*>(a_user)->interop->LockSubmissionQueue();
	}

	static void UnlockQueue(void* a_user, VkQueue)
	{
		static_cast<Impl*>(a_user)->interop->ReleaseSubmissionQueue();
	}

	static void OnStreamSubmitted(void* a_user, VkResult a_result)
	{
		auto* self = static_cast<Impl*>(a_user);
		if (a_result != VK_SUCCESS && !self->faulted.exchange(true)) {
			logger::error("[ORG] DXVK failed to submit render graph work ({}); disabling the graph", static_cast<int>(a_result));
			FaultIsFatal(fmt::format("DXVK failed to submit render graph work (VkResult {})", static_cast<int>(a_result)));
		}
		self->streamSubmitted.fetch_add(1, std::memory_order_release);
	}

	// Blocks until everything handed to DXVK's stream has reached the queue, or the timeout expires.
	bool WaitForStreamSubmissions(std::chrono::milliseconds a_timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + a_timeout;
		const uint64_t target = streamEnqueued.load(std::memory_order_acquire);
		for (uint64_t done = streamSubmitted.load(std::memory_order_acquire); done < target; done = streamSubmitted.load(std::memory_order_acquire)) {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			// Only other threads reach this, and the graph does not submit from them per frame, so polling is cheap.
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		return true;
	}

	static const char* SegmentLabel(Segment a_segment)
	{
		// A fragment source's segment is named by its source.
		if (const char* label = RenderGraph::Frame::Revision::FragmentSegmentLabel(static_cast<std::uint32_t>(a_segment), false))
			return label;
		if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment)))
			return anchor->label;
		return "CS render graph";
	}

	// Named after the segment's feature so the GPU idle trace sums it under that feature.
	static const char* InputsLabel(Segment a_segment)
	{
		if (const char* label = RenderGraph::Frame::Revision::FragmentSegmentLabel(static_cast<std::uint32_t>(a_segment), true))
			return label;
		if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment)))
			return anchor->inputs;
		return "CS render graph: feature inputs";
	}

	static VkResult Submit(void* a_user, VkQueue a_queue, const VkSubmitInfo2& a_submit)
	{
		auto* self = static_cast<Impl*>(a_user);
		// The compute and copy queues are the graph's alone. Timeline waits on values still in DXVK's stream are legal.
		// The host's submission thread finishes the epochs' tickets.
		auto* host = self->finishingHost.load(std::memory_order_acquire);
		const bool finishing = host && host->OnSubmissionThread();
		const bool copy = a_queue == self->copyQueue;
		if (copy || a_queue == self->computeQueue) {
			ZoneScopedN("CS.ORG.OffStreamSubmit");
			// The ticket's epoch: its place in DXVK's stream is the entry point this queue's first submission of it waits for.
			auto* stream = finishing ? static_cast<EpochStream*>(host->SubmissionContext()) : nullptr;
			if (!stream) {
				logger::error("[ORG] A {}-queue submission came from outside an epoch's ticket on the submission thread", copy ? "copy" : "compute");
				return VK_ERROR_UNKNOWN;
			}
			VkSubmitInfo2 submit = a_submit;
			bool& entered = copy ? stream->copyEntered : stream->computeEntered;
			if (!entered) {
				entered = true;
				stream->waits.assign(a_submit.pWaitSemaphoreInfos, a_submit.pWaitSemaphoreInfos + a_submit.waitSemaphoreInfoCount);
				stream->waits.push_back({ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, self->streamPoint, stream->entry,
					VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 });
				submit.waitSemaphoreInfoCount = static_cast<uint32_t>(stream->waits.size());
				submit.pWaitSemaphoreInfos = stream->waits.data();
			}
			// Also signal the queue's exit timeline, which the stream's exit wait uses.
			auto& submitter = copy ? self->copySubmitter : self->computeSubmitter;
			if (const VkResult failed = submitter.failure.load(std::memory_order_acquire); failed != VK_SUCCESS)
				return failed;
			const VkSemaphoreSubmitInfo exit{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, copy ? self->copyExit : self->computeExit,
				copy ? ++self->copyExitValue : ++self->computeExitValue, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
			ComputeSubmitter::Batch batch;
			batch.queue = a_queue;
			batch.waits.assign(submit.pWaitSemaphoreInfos, submit.pWaitSemaphoreInfos + submit.waitSemaphoreInfoCount);
			batch.commandBuffers.assign(submit.pCommandBufferInfos, submit.pCommandBufferInfos + submit.commandBufferInfoCount);
			batch.signals.assign(submit.pSignalSemaphoreInfos, submit.pSignalSemaphoreInfos + submit.signalSemaphoreInfoCount);
			batch.signals.push_back(exit);
			self->NoteOffStream(copy, batch.waits, batch.signals);
			submitter.Push(std::move(batch));
			const auto tail = std::ranges::find(stream->tail, exit.semaphore, &VkSemaphoreSubmitInfo::semaphore);
			if (tail != stream->tail.end())
				*tail = exit;
			else
				stream->tail.push_back(exit);
			return VK_SUCCESS;
		}
		if (finishing) {
			// The in-stream epochs' graphics work is DXVK's stream, which waits for this thread: a graphics submission from it would
			// wait for that stream in turn.
			logger::error("[ORG] A graphics-queue submission came from the submission thread");
			return VK_ERROR_UNKNOWN;
		}
		if (a_queue == self->uploadQueue) {
			return self->SubmitOwnQueue(a_queue, a_submit);
		}
		if (::GetCurrentThreadId() == self->streamThread.load(std::memory_order_relaxed)) {
			if (self->batching) {
				if (self->pendingCount == self->pendingSubmits.size())
					self->pendingSubmits.emplace_back();
				auto& pending = self->pendingSubmits[self->pendingCount++];
				pending.waits.assign(a_submit.pWaitSemaphoreInfos, a_submit.pWaitSemaphoreInfos + a_submit.waitSemaphoreInfoCount);
				pending.commandBuffers.assign(a_submit.pCommandBufferInfos, a_submit.pCommandBufferInfos + a_submit.commandBufferInfoCount);
				pending.signals.assign(a_submit.pSignalSemaphoreInfos, a_submit.pSignalSemaphoreInfos + a_submit.signalSemaphoreInfoCount);
				return VK_SUCCESS;
			}
			// In D3D11 stream order, after every D3D11 command so far. Nothing is waited for here.
			DxvkOrgInteropSubmission submission{};
			submission.version = DXVK_ORG_INTEROP_VERSION;
			submission.waitCount = a_submit.waitSemaphoreInfoCount;
			submission.waits = a_submit.pWaitSemaphoreInfos;
			submission.commandBufferCount = a_submit.commandBufferInfoCount;
			submission.commandBuffers = a_submit.pCommandBufferInfos;
			submission.signalCount = a_submit.signalSemaphoreInfoCount;
			submission.signals = a_submit.pSignalSemaphoreInfos;
			submission.onSubmitted = &Impl::OnStreamSubmitted;
			submission.user = self;
			// Nsight and RenderDoc group the epoch's command buffers under this label. DXVK adds it only under a capture tool.
			submission.label = SegmentLabel(RenderGraphRuntime::Get().CurrentSegment());
			self->streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
			if (FAILED(self->enqueueSubmission(globals::d3d::device, &submission))) {
				self->streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
				return VK_ERROR_UNKNOWN;
			}
			self->NoteEnqueued("graph submission", submission.label, { a_submit.pWaitSemaphoreInfos, a_submit.waitSemaphoreInfoCount },
				{ a_submit.pSignalSemaphoreInfos, a_submit.signalSemaphoreInfoCount });
			return VK_SUCCESS;
		}

		// Another thread. Let DXVK's stream reach the queue first to keep order, then submit under DXVK's queue lock.
		// With async epochs only the render thread should submit, so this is counted.
		if (self->offThreadSubmits.fetch_add(1, std::memory_order_relaxed) == 0)
			logger::warn("[ORG] A graph submission came from a thread other than the render thread while epochs are async");
		if (!self->WaitForStreamSubmissions(std::chrono::seconds(10))) {
			logger::error("[ORG] Timed out waiting for queued render graph submissions");
			return VK_TIMEOUT;
		}
		self->interop->LockSubmissionQueue();
		const VkResult result = self->queueSubmit2(a_queue, 1, &a_submit, VK_NULL_HANDLE);
		self->interop->ReleaseSubmissionQueue();
		return result;
	}

	static void OnDxvkTeardown(void*, VkDevice)
	{
		logger::info("[ORG] DXVK is destroying its device; retiring the render graph first");
		RenderGraphRuntime::Get().Shutdown();
	}
};

RenderGraphRuntime& RenderGraphRuntime::Get()
{
	static RenderGraphRuntime s_runtime;
	return s_runtime;
}

void RenderGraphRuntime::RequestDeviceFeatures(HMODULE a_dxvkD3D11)
{
	if (EnvDisabled())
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

	auto disable = [&](std::string a_reason) {
		disabledReason = std::move(a_reason);
		logger::info("[ORG] Render graph disabled: {}", disabledReason);
		impl.reset();
		FaultIsFatal(fmt::format("it could not start ({})", disabledReason));
		return false;
	};

	if (EnvDisabled())
		return disable("CS_ORG=0");
	if (EnvFeaturesOnly())
		return disable("CS_ORG=features (device features requested, graph not created)");
	// The frame's epochs come from Drawcall Limit Fix's schedule. The runtime has no orders of its own.
	if (!frameConfigured)
		return disable("Drawcall Limit Fix did not configure the frame's epochs (it did not install: CS_DCLF=0 or an unsupported game)");
	// CS_ORG_NATIVE_BACKEND=d3d12 without native mode or a D3D12 build is an error, never a silent Vulkan fallback.
	if (auto backendError = RenderGraph::Backend::RequestError(); !backendError.empty()) {
		logger::critical("[ORG] {}", backendError);
		return disable(std::move(backendError));
	}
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
		state->native = true;
		state->device = RenderGraph::Engine::Native::Device();
		if (!state->device || !*state->device)
			return disable("native mode (CS_ORG_NATIVE=1) has no BasicRHI device");
		if (RenderGraph::Backend::IsD3D12()) {
			// The vendor, for the shaders' workarounds (CS_GPU_AMD) and the reports, from BasicRHI's adapter description.
			AdapterFeatureInfo adapter{};
			if ((*state->device)->QueryFeatureInfo(&adapter.header) == rhi::Result::Ok) {
				adoptedVendorId.store(adapter.vendorId, std::memory_order_relaxed);
				logger::info("[RenderGraph] D3D12 device (native mode): {} (vendor {:#06x}, device {:#06x})", adapter.name, adapter.vendorId, adapter.deviceId);
			}
		} else if (const auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
					   LoaderProcAddr()(rhi::vulkan::get_instance(state->device->Get()), "vkGetPhysicalDeviceProperties"))) {
			VkPhysicalDeviceProperties properties{};
			getProperties(rhi::vulkan::get_physical_device(state->device->Get()), &properties);
			adoptedVendorId.store(properties.vendorID, std::memory_order_relaxed);
			logger::info("[RenderGraph] Vulkan device (native mode): {} (vendor {:#06x}, device {:#06x}), Vulkan {}.{}.{}", properties.deviceName, properties.vendorID,
				properties.deviceID, VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion), VK_API_VERSION_PATCH(properties.apiVersion));
		}
		RenderGraph::Engine::Native::Stage("render graph", "the graph host runs natively on BasicRHI's device (epochs submit directly)");
	} else {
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
			const auto driver = properties.driverVersion;
			// NVIDIA packs its driver version 10.8.8.6; the others use Vulkan's packing.
			const auto driverText = properties.vendorID == 0x10DE ? fmt::format("{}.{:02}", driver >> 22, (driver >> 14) & 0xFF) :
			                                                        std::format("{}.{}.{}", VK_API_VERSION_MAJOR(driver), VK_API_VERSION_MINOR(driver), VK_API_VERSION_PATCH(driver));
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
		if (!onBuffers && !onSets) {
			// The one cause seen in practice, named so the menu does not leave it to be guessed.
			if (::GetModuleHandleW(L"renderdoc.dll"))
				return disable("DXVK runs on legacy descriptor sets: RenderDoc is loaded, and its DXVK capture config turns off descriptor buffers, which the "
							   "render graph needs. Turn off RenderDoc capture to use the render graph.");
			return disable("DXVK granted neither descriptor buffers with mutable descriptors nor update-after-bind descriptor sets: it runs on a model "
						   "BasicRHI cannot use on this device (see the binding model negotiation above and DXVK's 'Binding model' and 'Interop feature "
						   "denied' log lines)");
		}
		logger::info("[ORG] Binding model: {}", onBuffers ? "descriptor buffer (VK_EXT_descriptor_buffer + VK_EXT_mutable_descriptor_type)" :
		                                                    "update-after-bind descriptor sets beside DXVK's legacy sets");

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
			if (!state->lockQueueSubmissions)
				return disable("DXVK has no dxvkLockQueueSubmissions (an older DXVK build)");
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
			// device while holding DXVK's submissions back (perf3-fg.md).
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
	}
	// CS_SUBMIT_TRACE=<file> turns on BasicRHI's submission trace before any list is recorded, so every kept list is named.
	if (char path[8]{}; GetEnvironmentVariableA("CS_SUBMIT_TRACE", path, sizeof(path)))
		rhi::submittrace::Enable(true);
	if ((*state->device)->CreateTimeline(state->nativeTimelines, 0, "CS native timeline lookup") != rhi::Result::Ok || !state->nativeTimelines)
		return disable("BasicRHI could not create a timeline on DXVK's Vulkan device");

	try {
		org::GraphHost::Desc desc{};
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
		// The seal queues on the submission thread after the frame's epochs. Native mode queues the present there too, and the
		// render thread waits only when the previous present is still queued.
		desc.queuedSeals = true;
		// Uploads are recorded on the compute queue when that queue uses them first. A pass must declare every upload it reads.
		// DCLF's per-frame publications are read through late-bound buffers for this. An undeclared read once hung the RX 6600.
		desc.queueScopedUploads = true;
		// Stale alias placements are rebuilt off the render thread by the build manager, like other rebuilds.
		desc.reportStaleAliasPlacements = true;
		// The segments in frame order, from DCLF's schedule.
		desc.epochOrder = EpochsOf(frameConfig.epochOrder);
		// The CS stages' epochs, where the frame reaches them (FrameAnchors.h).
		FrameAnchors::AddToFrame(desc.epochOrder);
		if (!desc.epochOrder.empty())
			logger::info("[ORG] epoch order: {}", fmt::join(desc.epochOrder, ","));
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
		// Whole-frame placement of graph transients (ORG_FRAME_PLACEMENT). Off by default.
		// The host packs every epoch's transients over the frame instead of each graph packing its own.
		{
			org::GraphHost::FramePlacementSettings placement{};
			placement.enabled = Switches::On("ORG_FRAME_PLACEMENT");
			placement.logLifetimes = Switches::On("ORG_FRAME_PLACEMENT_LOG");
			// Heaps exactly their need: a version that needs more grows one rarely (twice in a vram-loads run), and headroom cost
			// ~34 MB.
			placement.heapHeadroom = 1.0;
			// Fragment epochs (DCLF's) can run more than once a frame.
			// A resource that crosses their runs must span the whole epoch.
			for (const auto& entry : RenderGraph::Frame::Recipes::PositionedEpochs())
				if (entry.owner != RenderGraph::Frame::Recipes::Owner::Cs)
					placement.repeatedEpochs.push_back(entry.epoch);
			state->host->SetFramePlacement(std::move(placement));
		}
		// The relocation stress switch (ORG_RELOCATION_STRESS). ORG reads it from the environment when its relocation service
		// is first used, which may be before CommunityShaders.env or the test configuration was applied. Set it from the switch.
		if (Switches::IsSet("ORG_RELOCATION_STRESS"))
			org::relocation::Service::Get().SetStress(static_cast<std::uint32_t>((std::min<std::uint64_t>)(Switches::Number("ORG_RELOCATION_STRESS"), 4096)));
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

	if (state->setTeardownCallback)
		state->setTeardownCallback(&Impl::OnDxvkTeardown, nullptr);
	// CS_ORG_RECORDING_TIMESTAMPS also times the recordings kept across frames. Native stages are all kept recordings,
	// so without it they report nothing while GPU timings are collected.
	if (Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "1") || Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "passes"))
		state->startupTimestampMode = org::RenderGraph::RecordingTimestampMode::Passes;
	else if (Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "lists") ||
			 (!Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "0") && GpuTimingSource::Collecting()))
		state->startupTimestampMode = org::RenderGraph::RecordingTimestampMode::Lists;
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
	// One epoch failed to build or prepare. The others run on, and its owner decides what to do.
	state->host->SetEpochFailedCallback([this](const org::GraphHost::EpochFailure& a_failure) {
		OnEpochFailed(a_failure.epoch, a_failure.keptGraph, a_failure.error);
	});
	// Every graph build pins the pipeline versions its recordings bind, so a shader reload never changes what a graph or a kept
	// recording binds (cleanup plan A4). The revision that carries a reload's ShaderGeneration adopts the rebuilt graphs.
	RenderGraph::PipelineVersions::Attach(*state->host);
	RenderGraph::PipelineVersions::Install();
	// The frame anchors' passes, before any graph is built (so adding the extension rebuilds nothing).
	FrameAnchors::Attach(*state->host);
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
				// Stage transients go in the frame arena, each stage in its own reserved range, so alias plans repeat every frame.
				// In a shared arena another epoch took their memory between frames, and every admission replanned at about twice the cost.
				if (!RenderGraph::Frame::Transients::Install(*state->host))
					state->host->SetPrivateAliasEpochs(segments);
				logger::info("[ORG] frame segments: epochs {} are revision-driven and open", fmt::join(segments, ","));
			}
			logger::info("[ORG] async epochs: {}; revision-driven: {}", fmt::join(epochs, ","), fmt::join(revisionEpochs, ","));
			// Guest mode runs the async epochs in DXVK's stream. Native mode has no external epochs,
			// and passes recorded at execution go inline into the epoch's own list.
			if (state->native) {
				state->host->SetInlineAtExecution(true);
				logger::info(
					"[ORG] native: no external epochs; every epoch submits directly, and passes recorded at execution are recorded "
					"inline into their epoch's command list");
			}
			if (!state->native) {
				state->inStreamEpochs = epochs;
				std::ranges::sort(state->inStreamEpochs);
				logger::info("[ORG] in-stream epochs: {} (their graphics work in DXVK's command list, split only where a wait needs it)",
					fmt::join(state->inStreamEpochs, ","));
			}
			state->host->SetExternalEpochs(state->inStreamEpochs);
			state->host->SetAsyncEpochs(std::move(epochs), std::move(revisionEpochs));
			logger::info("[ORG] Async epochs: each epoch is prepared and recorded ahead on the graph host's thread; the render thread submits (the fragment sources' from their fragments)");
		} catch (const std::exception& e) {
			return disable(std::string("async epochs unavailable: ") + e.what());
		}
	}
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
		// The frame anchors handle their own failed builds. Other epochs' owners hear of it like any epoch failure.
		builds.onFailed = [this](std::uint32_t a_epoch, bool a_kept, const std::string& a_error) {
			if (!FrameAnchors::NamesOf(a_epoch))
				OnEpochFailed(a_epoch, a_kept, a_error);
		};
		state->builds = RenderGraph::MakeBuildManager(std::move(builds));
	}
	impl = std::move(state);
	disabledReason.clear();
	// Guest mode: DXVK's moves of the pinless imports reach ORG's relocation service through this source.
	if (!impl->native && impl->trackResources)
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
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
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
	if (impl->native)
		RenderGraph::Engine::Native::OnShaderCompilerReady();
	IndirectCommandsFeatureInfo indirect{};
	if ((*impl->device)->QueryFeatureInfo(&indirect.header) == rhi::Result::Ok) {
		logger::info("[ORG] Indirect commands: generated commands {}, index buffer arguments {}, pipeline sets {} (up to {} pipelines); game resource imports {}",
			indirect.constantArguments, indirect.indexBufferArguments, indirect.pipelineSets, indirect.maxPipelineSetCount,
			impl->native ? "native" : impl->trackResources ? "pinless (relocations followed)" : "pinned");
	}
	return true;
}

void RenderGraphRuntime::Shutdown()
{
	// No program build may create a pipeline on a device being torn down (ProgramService).
	RenderGraph::Programs::Stop();
	if (!impl)
		return;
	// No more polls of DXVK's moves. Registrations still alive keep the source until they go.
	RenderGraph::Relocation::DxvkSource::Uninstall();
	// Let the build thread finish and drop unattached graphs before anything of the host goes.
	if (impl->builds)
		impl->builds->Shutdown();
	// CS's external client waits for its submissions while the runtime it shares with the host is whole.
	RenderGraph::ExternalWork::Shutdown();
	auto state = std::move(impl);
	if (state->setTeardownCallback)
		state->setTeardownCallback(nullptr, nullptr);
	// Graph work in DXVK's stream must reach the queue before the host waits on its timelines.
	// If DXVK dropped it the wait would never end, so leak the graph as at process exit.
	if (state->enqueueSubmission && !state->WaitForStreamSubmissions(std::chrono::seconds(5))) {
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
	return impl && impl->host && !impl->faulted;
}

const std::string& RenderGraphRuntime::GetDisabledReason() const
{
	return disabledReason;
}

org::GraphHost* RenderGraphRuntime::Host()
{
	return IsActive() ? impl->host.get() : nullptr;
}

RenderGraph::BuildManager* RenderGraphRuntime::Builds()
{
	return impl ? impl->builds.get() : nullptr;
}

std::uint64_t RenderGraphRuntime::FlushPendingStreamWork()
{
	if (!IsActive())
		return 0;
	// A stage whose commit point this is commits before the wait.
	FrameAnchors::BeforeGpuWork("a wait for the GPU");
	// So do the epochs still on the submission thread.
	DrainSubmissions("a wait for the GPU");
	const uint64_t enqueued = impl->streamEnqueued.load(std::memory_order_acquire);
	const uint64_t submitted = impl->streamSubmitted.load(std::memory_order_acquire);
	// The epochs emitted since the last flush are in DXVK's current command list, their entries and signals with them.
	const bool epochs = std::exchange(impl->flushedEntry, impl->emittedEntry) != impl->emittedEntry;
	if (enqueued <= submitted && !epochs)
		return 0;
	if (auto* context = globals::d3d::context)
		context->Flush();
	impl->NoteStreamClosed("flush before a wait", "");
	static std::atomic<uint32_t> logged = 0;
	if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
		logger::info("[ORG] flushed DXVK's stream before a render-thread wait: {} graph submissions were still in it (enqueued {}, submitted {}), epochs "
					 "emitted since the last flush: {}",
			enqueued - submitted, enqueued, submitted, epochs);
	return enqueued - submitted + (epochs ? 1 : 0);
}

std::shared_ptr<rhi::TimelinePtr> RenderGraphRuntime::FrameWaitTimeline() const
{
	return IsActive() ? impl->frameWaitTimeline : nullptr;
}

std::shared_ptr<const void> RenderGraphRuntime::DeviceOwner() const
{
	return IsActive() ? impl->device : std::shared_ptr<const void>{};
}

std::uint64_t RenderGraphRuntime::TakeSubmittedSegments()
{
	return impl ? std::exchange(impl->submittedSegments, std::uint64_t{ 0 }) : 0;
}

void RenderGraphRuntime::PollEpochFailures()
{
	if (!IsActive())
		return;
	try {
		(void)impl->host->PollEpochFailures();
	} catch (const std::exception& e) {
		logger::error("[ORG] an epoch failure's handler failed: {}", e.what());
	}
}

bool RenderGraphRuntime::GuardedBuild(const std::function<bool()>& a_build)
{
	FrameAnchors::BeforeGpuWork("a build point");
	try {
		return a_build();
	} catch (const std::exception& e) {
		// The host's thread failed or a build threw. Nothing of the graph runs from here.
		logger::error("[ORG] Render graph build failed, disabling the graph: {}", e.what());
		impl->faulted = true;
		disabledReason = e.what();
		FaultIsFatal(fmt::format("a build failed ({})", e.what()));
		return false;
	}
}

bool RenderGraphRuntime::BuildIfRequested(std::string_view a_caller)
{
	if (!IsActive())
		return false;
	++buildPoints;
	return GuardedBuild([&] { return impl->builds->Poll(a_caller); });
}

bool RenderGraphRuntime::BuildsSettled() const
{
	return !impl || !impl->builds || impl->builds->Settled();
}

bool RenderGraphRuntime::RebuildRequestedUnstaged() const
{
	if (!impl)
		return false;
	if (impl->builds)
		return impl->builds->UnstagedRebuildRequested();
	auto* host = const_cast<RenderGraphRuntime*>(this)->Host();
	return host && host->RebuildRequested();
}

bool RenderGraphRuntime::BuildSetupGraphs(std::string_view a_caller)
{
	if (!IsActive())
		return false;
	++buildPoints;
	return GuardedBuild([&] { return impl->builds->BuildSetupGraphs(a_caller); });
}

void RenderGraphRuntime::OnEpochFailed(std::uint32_t a_epoch, bool a_keptGraph, const std::string& a_error)
{
	// Epochs are segment values, so a failure outside them is the whole graph's.
	if (a_epoch >= static_cast<std::uint32_t>(Segment::Count)) {
		logger::error("[ORG] Render graph failed, disabling the graph: {}", a_error);
		impl->faulted = true;
		disabledReason = a_error;
		FaultIsFatal(a_error);
		return;
	}
	const auto epochSegment = static_cast<Segment>(a_epoch);
	// Graph mode does not drop a failed epoch's clients or hand its work back to the engine.
	FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(epochSegment), a_error));
	logger::error("[ORG] {} failed ({}); the other epochs run on: {}", Impl::SegmentLabel(epochSegment),
		a_keptGraph ? "its previous graph still runs" : "it runs nothing until it is built again", a_error);
	// The frame anchors drop the clients of the stage's failed build and build the stage again without them.
	if (FrameAnchors::NamesOf(a_epoch)) {
		FrameAnchors::OnEpochFailed(a_epoch, a_error, a_keptGraph);
		return;
	}
	// A fragment source's epoch goes to its source.
	if (RenderGraph::Frame::Revision::FragmentEpochFailed(a_epoch, Impl::SegmentLabel(epochSegment), a_error))
		return;
	// Outside graph mode any other epoch now fails ExecuteEpoch, and its feature falls back to D3D11.
}

void RenderGraphRuntime::SignalFramePace(bool a_active)
{
	// The frame's end on the render thread. Shader hot reload's owner point, and where finished D3D11 releases are freed.
	ServicePipelineReload();
	ServiceD3D11Releases();
	RenderGraph::Engine::Tripwire::ServiceRetired();
	// Epoch failures go to their owners at the next adoption point (Frame::Driver::OnBegin), not here.
	if (!IsActive() || !impl->framePace || !a_active)
		return;
	auto& state = *impl;
	// In D3D11 stream order, after every command of the frame: the GPU signals it once the frame's work is done.
	const VkSemaphoreSubmitInfo signal{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, state.framePace, state.framePaceValue + 1,
		VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
	DxvkOrgInteropSubmission submission{};
	submission.version = DXVK_ORG_INTEROP_VERSION;
	submission.signalCount = 1;
	submission.signals = &signal;
	submission.onSubmitted = &Impl::OnStreamSubmitted;
	submission.user = impl.get();
	submission.label = "CS ORG: frame pace";
	state.streamEnqueued.fetch_add(1, std::memory_order_acq_rel);
	if (FAILED(state.enqueueSubmission(globals::d3d::device, &submission))) {
		state.streamEnqueued.fetch_sub(1, std::memory_order_acq_rel);
		return;
	}
	++state.framePaceValue;
	state.framePaceSignalled = true;
}

void RenderGraphRuntime::OnRendererBegin()
{
	const auto frame = RenderGraph::FrameClock::clock.Begin();
	if (FrameAnchors::IsRenderOwner())
		Get().NoteFrameBegin(frame);
}

void RenderGraphRuntime::NoteGpuCompleted(std::uint64_t a_frame)
{
	RenderGraph::FrameClock::clock.NoteGpuCompleted(a_frame);
}

namespace
{
	/**
	 * @brief Times the kept recordings per pass while the profiler has a consumer (the performance overlay, DevBench, a test).
	 * Every native stage and most guest epochs are kept recordings, and those record timestamps only in that mode, so
	 * without it the overlay listed no render graph pass. Back to the startup mode once the profiler has been idle a while.
	 * Each switch rebuilds the graphs.
	 */
	template <class State>
	void FollowProfilerTimestamps(State& a_state)
	{
		if (!a_state.host || a_state.timestampModeForced || !globals::profiler)
			return;
		constexpr std::uint32_t kIdleFrames = 300;
		if (globals::profiler->IsActive()) {
			a_state.profilerIdleFrames = 0;
			if (!a_state.profilerTimestamps) {
				a_state.profilerTimestamps = true;
				a_state.host->SetRecordingTimestampMode(org::RenderGraph::RecordingTimestampMode::Passes);
				logger::info("[ORG] the profiler is in use: the kept recordings record a timestamp per pass");
			}
			return;
		}
		if (a_state.profilerTimestamps && ++a_state.profilerIdleFrames > kIdleFrames) {
			a_state.profilerTimestamps = false;
			a_state.host->SetRecordingTimestampMode(a_state.startupTimestampMode);
			logger::info("[ORG] the profiler is idle: the kept recordings' timestamps go back to the startup mode");
		}
	}
}

void RenderGraphRuntime::NoteFrameBegin(std::uint64_t a_frame)
{
	if (!impl)
		return;
	auto& state = *impl;
	// The deleter takes the frame's posts in one pass.
	if (state.orgRuntime)
		state.orgRuntime->WakeDeleter();
	RenderGraph::PipelineCache::Tick(state.device);
	FollowProfilerTimestamps(state);
	const auto completed = RenderGraph::FrameClock::GpuCompleted();
	if (!completed)
		return;
	const auto ahead = a_frame > completed ? a_frame - completed : 0;
	++state.aheadCounts[(std::min<std::uint64_t>)(ahead, state.aheadCounts.size() - 1)];
	state.aheadPeak = (std::max)(state.aheadPeak, ahead);
	state.aheadPeakSession = (std::max)(state.aheadPeakSession, ahead);
	if (++state.aheadFrames < 600)
		return;
	std::string counts;
	for (std::size_t i = 0; i < state.aheadCounts.size(); ++i)
		if (state.aheadCounts[i])
			counts += fmt::format("{}{}{}: {}", counts.empty() ? "" : ", ", i, i + 1 == state.aheadCounts.size() ? "+" : "", state.aheadCounts[i]);
	logger::info("[ORG] pacing: Begin ahead of the GPU's last completed epoch, last {} frames: peak {} frames (session {}), by distance {}; published copies "
				 "per frame slot {}",
		state.aheadFrames, state.aheadPeak, state.aheadPeakSession, counts, kGameFramesInFlight);
	state.aheadCounts.fill(0);
	state.aheadPeak = 0;
	state.aheadFrames = 0;
}

namespace
{
	/**
	* @brief CS_ORG_DEFRAG=1 in native mode: at loading screens, ORG compacts its device-local memory (GraphHost::DefragmentAtIdle).
	* Each loading frame runs a few passes after the frame's seal. The campaign ends with the loading screen. Render owner.
	*/
	void DefragmentAtLoadingScreens(org::GraphHost& a_host)
	{
		static const bool enabled = Switches::On("CS_ORG_DEFRAG");
		if (!enabled)
			return;
		static bool wasLoading = false;
		const bool loading = RenderGraph::Frame::Driver::Current().kind == RenderGraph::Frame::Kind::Loading;
		if (!loading) {
			if (std::exchange(wasLoading, false))
				a_host.EndDefragmentation();
			return;
		}
		wasLoading = true;
		// ORG's defaults: Full passes of up to 512 MB, at most 4 passes and 40 ms a frame. Buffers move too: a buffer view ref
		// keeps its slot, and the holders of device addresses follow the journal (Relocation::FollowBufferMoves).
		org::relocation::DefragmentBudget budget{};
		budget.moveBuffers = true;
		// Per-frame buffers have their own blocks, so the shared blocks' slack is lower than it was: measured 11-13 %, 120-140 MB.
		// Start above 10 % (and ORG's 64 MB).
		budget.minSlackFraction = 0.10;
		(void)a_host.DefragmentAtIdle(budget);
	}
}

void RenderGraphRuntime::SealPresented()
{
	// Before the seal.
	FrameAnchors::BeforeGpuWork("the frame's end");
	// What a site latches from here on goes to the next present.
	RenderGraph::FrameClock::clock.SealPresent();
	if (impl && impl->host) {
		impl->host->SealSubmitted();
		// The holders of moved buffers' device addresses follow the commit before anything is made for the next frame.
		RenderGraph::Relocation::FollowBufferMoves();
	}
	// Native mode, after the seal's relocation commit: compaction at loading screens, then the native records follow what moved.
	if (impl && impl->host && impl->native && FrameAnchors::IsRenderOwner()) {
		DefragmentAtLoadingScreens(*impl->host);
		RenderGraph::Engine::Native::FollowRelocations();
	}
	// Every stage committed and the present sent the frame's work on, so this release is outside every stage window.
	if (impl) {
		auto released = std::make_shared<std::vector<std::shared_ptr<const void>>>();
		{
			const std::lock_guard lock(impl->frameEndLock);
			released->swap(impl->frameEndReleases);
		}
		if (!released->empty())
			ReleaseAfterD3D11(std::move(released));
	}
	// Native mode bring-up. Logs the host's runs in flight every 600 presents, so a run that never retires shows early.
	if (impl && impl->native && impl->host) {
		static std::uint64_t s_presents = 0;
		// Once: what DCLF's frame values need (FrameValues::Available), the frame-wait timeline and a streaming queue of the uploader's own.
		if (s_presents == 0) {
			const auto uploads = impl->host->RetainUploads();
			logger::info("[ORG native] frame values: frame-wait timeline {}, the uploader's own streaming queue {}", impl->frameWaitTimeline != nullptr,
				uploads && uploads->HasDedicatedStreamingQueue());
		}
		if (++s_presents % 600 == 0)
			logger::info("[ORG native] host state after {} presents: {}", s_presents, impl->host->DescribeAsyncState());
	}
	// The build point for frames DCLF does not run. Render owner only, since a loading screen's thread presents too.
	// DCLF's finished builds are staged here like at any poll. They attach with a snapshot at a Begin.
	if (impl && impl->builds && IsActive() && FrameAnchors::IsRenderOwner()) {
		if (buildPoints == buildPointsAtSeal)
			++buildPoints;
		(void)GuardedBuild([&] { return impl->builds->Poll("frame end"); });
		buildPointsAtSeal = buildPoints;
		impl->builds->NoteFrameEnd();
	}
}

void RenderGraphRuntime::DrainSubmissions(const char* a_why, bool a_anyThread)
{
	if (!impl || !impl->host || !impl->host->SubmissionThreadOn())
		return;
	if (!a_anyThread && !FrameAnchors::IsRenderOwner())
		return;
	impl->host->DrainSubmissions(a_why);
}

bool RenderGraphRuntime::QueuesPresent() const
{
	return QueuesSubmissions();
}

bool RenderGraphRuntime::QueuesSubmissions() const
{
	return impl && impl->host && impl->host->SubmissionThreadOn() && FrameAnchors::IsRenderOwner();
}

void RenderGraphRuntime::QueueOnSubmitThread(std::function<void()> a_closure)
{
	if (!impl || !impl->host) {
		a_closure();
		return;
	}
	impl->host->EnqueueOnSubmitThread(std::move(a_closure));
}

void RenderGraphRuntime::WaitBeforePresent(std::function<void()> a_wait)
{
	if (!impl || !impl->host) {
		a_wait();
		return;
	}
	impl->presentWaits.push_back(std::move(a_wait));
}

std::vector<std::function<void()>> RenderGraphRuntime::TakePresentWaits()
{
	return impl ? std::exchange(impl->presentWaits, {}) : std::vector<std::function<void()>>{};
}

void RenderGraphRuntime::MoveOwnerThread()
{
	// ExecuteEpoch takes the calling thread as DXVK's stream thread at each epoch. The host's owner-thread checks and the upload
	// service follow the new owner.
	if (impl && impl->host) {
		impl->host->SetOwnerThread();
		if (auto* uploads = impl->host->Uploads())
			uploads->SetOwnerThread();
	}
}

void RenderGraphRuntime::WaitFramePace()
{
	if (!impl || !std::exchange(impl->framePaceSignalled, false) || !IsActive())
		return;
	auto& state = *impl;
	// Its signal was enqueued before the present, which flushed it to the queue.
	const uint64_t lag = state.frameLatency - 1;
	if (state.framePaceValue <= lag)
		return;
	const uint64_t target = state.framePaceValue - lag;
	ZoneScopedN("CS.ORG.FramePace");
	const auto start = std::chrono::steady_clock::now();
	VkSemaphoreWaitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
	wait.semaphoreCount = 1;
	wait.pSemaphores = &state.framePace;
	wait.pValues = &target;
	// Bounded so a lost signal cannot hang the game. The next frame waits again.
	if (state.waitSemaphores(state.vkDevice, &wait, 0) != VK_TIMEOUT)
		return;
	(void)state.waitSemaphores(state.vkDevice, &wait, 250'000'000ull);
	++state.framePaceWaits;
	state.framePaceWaited += static_cast<uint64_t>(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
	if (state.framePaceWaits % 3000 == 0)
		logger::info("[ORG] frame pacing: {} waits so far, {:.2f} ms average", state.framePaceWaits,
			static_cast<double>(state.framePaceWaited) / 1000.0 / static_cast<double>(state.framePaceWaits));
}

std::uint32_t RenderGraphRuntime::EpochOf(Segment a_segment)
{
	return static_cast<std::uint32_t>(a_segment);
}

void RenderGraphRuntime::ConfigureFrame(FrameConfig a_config)
{
	auto& runtime = Get();
	runtime.frameConfig = std::move(a_config);
	runtime.frameConfigured = true;
}

namespace
{
	// SetEpochHooks. Work hosted in another module's epoch, for every submission path.
	std::atomic<void (*)(RenderGraphRuntime::Segment)> epochStartingHook{ nullptr };
	std::atomic<void (*)(RenderGraphRuntime::Segment)> epochCommitHook{ nullptr };
}

std::shared_ptr<org::ExternalEpochExecution> RenderGraphRuntime::ExecuteExternalEpoch(Segment a_segment,
	const std::function<void(org::RenderGraph&)>& a_beforePrepare, std::shared_ptr<const void> a_resourceOwner)
{
	ZoneScopedN("CS.ORG.ExecuteExternalEpoch");
	if (!IsActive())
		return nullptr;
	// As in ExecuteEpoch, the hosted work sees the submission first and its commit writes the run's data first.
	if (const auto starting = epochStartingHook.load(std::memory_order_acquire))
		starting(a_segment);
	FrameAnchors::BeforeGpuWork("another epoch", static_cast<std::uint32_t>(a_segment));
	impl->CloseLeftOpenExternal();
	impl->TakeCompletedEpochs();
	std::function<void(org::RenderGraph&)> beforePrepare;
	if (a_beforePrepare) {
		beforePrepare = [&](org::RenderGraph& a_graph) {
			ScopedPerfEvent inputsEvent(Impl::InputsLabel(a_segment));
			if (const auto commit = epochCommitHook.load(std::memory_order_acquire))
				commit(a_segment);
			a_beforePrepare(a_graph);
		};
	}
	const char* label = Impl::SegmentLabel(a_segment);
	RenderGraph::UndeclaredAccess::EpochScope undeclaredScope(label);
	auto outer = impl->OpenEpochStream();
	try {
		impl->host->SubmitEpoch(EpochOf(a_segment), beforePrepare, std::move(a_resourceOwner));
	} catch (...) {
		// The ticket may have submitted its compute work before the throw. Its execution, if the host made one, is signalled
		// unexecuted in the epoch's place, with the stream's exit wait.
		if (!impl->EmitEpoch(impl->host->TakeExternalExecution(), impl->CloseEpochStream(std::move(outer)), false, label))
			logger::error("[ORG] {}: DXVK rejected a failed epoch's commands", label);
		throw;
	}
	impl->MarkEpoch(impl->host->LastHostFrame(), a_segment);
	auto execution = impl->host->TakeExternalExecution();
	// Open until the caller emits it (EmitExternalEpoch) or closes it (CloseExternalEpoch).
	impl->externalOpen = true;
	impl->externalExecution = execution;
	impl->externalOuter = std::move(outer);
	impl->externalLabel = label;
	impl->RecordStreamEvent(execution ? "external epoch" : "external epoch without an execution", label);
	return execution;
}

bool RenderGraphRuntime::EmitExternalEpoch(const SegmentRecorder& a_recorder)
{
	if (!IsActive())
		return false;
	// No epoch is open (its submission failed, or it had nothing to submit): the caller's recording alone.
	if (!impl->externalOpen)
		return impl->EmitEpoch(nullptr, nullptr, true, a_recorder.label, &a_recorder);
	return impl->CloseExternal(true, &a_recorder);
}

void RenderGraphRuntime::CloseExternalEpoch()
{
	if (!IsActive() || !impl->externalOpen)
		return;
	if (!impl->CloseExternal(false, nullptr))
		logger::error("[ORG] {}: DXVK rejected the epoch's commands", impl->externalLabel);
}

std::string RenderGraphRuntime::DescribeStreamOrder(std::size_t a_events) const
{
	return IsActive() ? impl->DescribeStreamOrder(a_events) : std::string("inactive");
}

bool RenderGraphRuntime::ExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare,
	std::shared_ptr<const void> a_resourceOwner)
{
	return TryExecuteEpoch(a_segment, a_beforePrepare, std::move(a_resourceOwner)) == EpochResult::Submitted;
}

void RenderGraphRuntime::AfterEmission(std::function<void()> a_work)
{
	if (impl && impl->joinOpen) {
		impl->afterEmission.push_back(std::move(a_work));
		return;
	}
	a_work();
}

void RenderGraphRuntime::SetEpochHooks(EpochHooks a_hooks)
{
	epochStartingHook.store(a_hooks.starting, std::memory_order_release);
	epochCommitHook.store(a_hooks.commit, std::memory_order_release);
}

RenderGraphRuntime::EpochResult RenderGraphRuntime::TryExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare,
	std::shared_ptr<const void> a_resourceOwner)
{
	ZoneScopedN("CS.ORG.ExecuteEpoch");
	if (!IsActive())
		return EpochResult::Stopped;
	if (const auto starting = epochStartingHook.load(std::memory_order_acquire))
		starting(a_segment);
	// Native mode: the stages that commit first and this epoch reach the submission thread together, as one group: their queue
	// submissions can share a vkQueueSubmit. A drain or a submitted point inside hands them over first. Guest mode hands each
	// ticket over at once: DXVK's CS thread may already wait for it.
	std::optional<org::GraphHost::SubmissionGroup> submissionGroup;
	if (impl->native && QueuesSubmissions())
		submissionGroup.emplace(*impl->host);
	// An epoch submitted while another epoch's stages commit (below) is joined to that epoch. Its ticket is submitted here as
	// before, but its execution is left in the host, and the outer epoch's ticket appends its own (GraphHost::TakeExternalExecution).
	// The outer epoch emits both as one execution, with one compute exit and one flush of the pending submits.
	const bool joined = impl->joinOpen;
	// Guest mode: the epoch's place in DXVK's stream, which its tickets and those of the stages joined to it carry.
	std::shared_ptr<Impl::EpochStream> outerStream;
	bool streamOpen = false;
	if (!joined) {
		impl->batching = impl->enqueueSubmission && impl->enqueueSubmissions;
		impl->pendingCount = 0;
		impl->joinOpen = true;
		if (!impl->native) {
			outerStream = impl->OpenEpochStream();
			streamOpen = true;
		}
	}
	// The outer epoch's emission: its execution (the joined epochs' too) in its place in DXVK's stream, with its compute entry
	// and exit. a_execute false signals the segments unexecuted.
	const auto emit = [&](bool a_execute) {
		auto execution = impl->host->TakeExternalExecution();
		auto stream = streamOpen ? impl->CloseEpochStream(std::move(outerStream)) : nullptr;
		streamOpen = false;
		return impl->EmitEpoch(std::move(execution), std::move(stream), a_execute, Impl::SegmentLabel(a_segment));
	};
	{
		struct CloseJoin
		{
			bool& open;
			bool outer;
			~CloseJoin()
			{
				if (outer)
					open = false;
			}
		} closeJoin{ impl->joinOpen, !joined };
		// Stages whose commit point this epoch is commit first, joined to this epoch.
		FrameAnchors::BeforeGpuWork("another epoch", static_cast<std::uint32_t>(a_segment));
	}
	impl->CloseLeftOpenExternal();
	// Read by passes while the frame prepares and records, all before ExecuteFrame returns.
	segment = a_segment;
	ZoneText(Impl::SegmentLabel(a_segment), std::strlen(Impl::SegmentLabel(a_segment)));
	// Undeclared accesses made meanwhile on this thread (the commits, the inputs) name this epoch.
	RenderGraph::UndeclaredAccess::EpochScope undeclaredScope(Impl::SegmentLabel(a_segment));
	// The epoch's CPU side in capture tools. Its submissions carry a queue label of the same name.
	ScopedPerfEvent epochEvent(Impl::SegmentLabel(a_segment));
	const auto start = std::chrono::steady_clock::now();
	if (!impl->native) {
		// The graph's batches land in DXVK's stream between the D3D11 work issued before and after. Entry and exit barriers order the memory.
		impl->streamThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
	}
	impl->TakeCompletedEpochs();
	const auto completed = std::chrono::steady_clock::now();
	// The outer epoch's end after a failure: the joined epochs' execution still goes into the stream.
	const auto closeAfterFailure = [&] {
		if (joined)
			return;
		(void)emit(true);
		if (impl->batching)
			(void)impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment));
	};
	// AfterEmission's work for the epochs that joined this one, once this epoch is emitted or failed.
	struct RunAfterEmission
	{
		Impl& impl;
		bool outer;
		~RunAfterEmission()
		{
			if (!outer)
				return;
			for (auto& work : std::exchange(impl.afterEmission, {}))
				work();
		}
	} runAfterEmission{ *impl, !joined };
	try {
		// An epoch with no graph builds at its submission on this thread. That is logged after the first world frame.
		if (!impl->host->Graph(EpochOf(a_segment)) && !impl->host->EpochFailed(EpochOf(a_segment)))
			impl->builds->WarnSynchronous(fmt::format("{} has no graph and is built at its submission", Impl::SegmentLabel(a_segment)), "ExecuteEpoch");
		std::function<void(org::RenderGraph&)> beforePrepare;
		if (a_beforePrepare) {
			beforePrepare = [&](org::RenderGraph& a_graph) {
				ScopedPerfEvent inputsEvent(Impl::InputsLabel(a_segment));
				// Work other modules keep in this epoch's graph writes its run's data first (SetEpochHooks).
				if (const auto commit = epochCommitHook.load(std::memory_order_acquire))
					commit(a_segment);
				a_beforePrepare(a_graph);
			};
		}
		impl->host->SubmitEpoch(EpochOf(a_segment), beforePrepare, a_resourceOwner);
		impl->MarkEpoch(impl->host->LastHostFrame(), a_segment);
		if (joined) {
			// Emitted with the outer epoch's execution.
			impl->submittedSegments |= std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment);
			impl->failedEpochsLogged &= ~(std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment));
			return EpochResult::Submitted;
		}
		// An in-stream epoch: its graphics work into DXVK's own command stream, here.
		if (!emit(true))
			throw std::runtime_error("DXVK took no external commands for an in-stream epoch");
		if (impl->batching && !impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment)))
			throw std::runtime_error("DXVK rejected the epoch's submissions");
		const auto elapsed = std::chrono::steady_clock::now() - start;
		{
			// Since ExecuteEpoch's last lap (the completions): the host's call and the stream's close.
			const double totalUs = std::chrono::duration<double, std::micro>(elapsed).count();
			const auto& t = impl->host->LastFrameTimings();
			const double sinceCompletions = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - completed).count();
			const double hostUs = t.buildUs + t.ticketWaitUs + t.releaseUs + t.beforePrepareUs + t.checkUs + t.uploadsUs + t.submitUs + t.postUs;
			const double closeUs = (std::max)(0.0, sinceCompletions - hostUs);
			const double inputsUs = t.beforePrepareUs;
			const double submitUs = t.ticketWaitUs + t.submitUs + closeUs;
			epochTotals.inputsUs += inputsUs;
			epochTotals.submitUs += submitUs;
			epochTotals.overheadUs += (std::max)(0.0, totalUs - inputsUs - submitUs);
			++epochTotals.epochs;
		}
		impl->submittedSegments |= std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment);
		impl->failedEpochsLogged &= ~(std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment));
		return EpochResult::Submitted;
	} catch (const org::GraphHost::EpochCopiesBusyError& e) {
		// A revision-driven epoch ran more often since Present than it has published copies.
		// Nothing was submitted or failed, so the caller falls back for this run.
		closeAfterFailure();
		if (const std::uint64_t bit = std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment); !(impl->copiesBusyLogged & bit)) {
			impl->copiesBusyLogged |= bit;
			logger::info("[ORG] {} ran more than its {} published copies in one frame; runs past them fall back until the next Present", Impl::SegmentLabel(a_segment),
				e.copies);
		}
		return EpochResult::Skipped;
	} catch (const org::GraphHost::EpochFailedError& e) {
		// Only this epoch's graph failed and nothing was submitted. Fatal in graph mode. Otherwise its owner hears at the next
		// PollEpochFailures, and the caller falls back until then.
		FaultIsFatal(fmt::format("{} did not run, its graph failed ({})", Impl::SegmentLabel(a_segment), e.what()));
		closeAfterFailure();
		if (const std::uint64_t bit = std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment); !(impl->failedEpochsLogged & bit)) {
			impl->failedEpochsLogged |= bit;
			logger::error("[ORG] {} did not run, its graph failed (the other epochs run on): {}", Impl::SegmentLabel(a_segment), e.what());
		}
		return EpochResult::EpochFailed;
	} catch (const std::exception& e) {
		// What the graph committed still goes to DXVK in order, then the graph stops. The outer epoch's execution is signalled
		// unexecuted in its place, since compute work may wait for its segments. A joined epoch's goes with the outer's.
		if (!joined) {
			if (!emit(false))
				logger::error("[ORG] {}: DXVK rejected a failed epoch's commands", Impl::SegmentLabel(a_segment));
			if (impl->batching)
				(void)impl->FlushPendingSubmits(Impl::SegmentLabel(a_segment));
		}
		// Fatal in graph mode. Outside it the graph stops and callers fall back to D3D11.
		logger::error("[ORG] Render graph epoch failed, disabling the graph: {}", e.what());
		// What the host held when it failed: its runs in flight, what each waits for, and the timelines (read racily, for the report).
		if (impl->host)
			logger::error("[ORG] host state at the failure: {}", impl->host->DescribeAsyncState());
		impl->faulted = true;
		disabledReason = e.what();
		FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(a_segment), e.what()));
		return EpochResult::Stopped;
	}
}

void RenderGraphRuntime::ReportGpuTimings(std::uint32_t a_frames, bool a_log)
{
	if (!impl || !a_frames)
		return;
	impl->TakeCompletedEpochs();
	const double frames = double(a_frames);
	std::string summary;
	if (a_log)
		logger::info("[ORG] GPU time from ORG's pass timestamps, ms per frame over {} frames ({} epochs read back, {} completed):", a_frames, impl->timedEpochs, impl->completedFrames);
	for (std::size_t s = 0; s < Impl::kSegments; ++s) {
		auto& segmentTime = impl->segmentTimes[s];
		if (!segmentTime.epochs)
			continue;
		const char* label = Impl::SegmentLabel(static_cast<Segment>(s));
		std::vector<std::pair<std::string, Impl::PassTime>> passes(segmentTime.passes.begin(), segmentTime.passes.end());
		std::sort(passes.begin(), passes.end(), [](const auto& a, const auto& b) { return a.second.exclusiveMs > b.second.exclusiveMs; });
		double exclusiveTotal = 0.0;
		std::string detail;
		for (const auto& [name, time] : passes) {
			exclusiveTotal += time.exclusiveMs;
			// Every epoch runs every pass; the ones with nothing to do in this segment cost ~nothing.
			if (time.exclusiveMs / frames >= 0.005)
				detail += fmt::format("{}{} {:.3f} ({:.3f} incl)", detail.empty() ? "" : ", ", name, time.exclusiveMs / frames, time.inclusiveMs / frames);
		}
		if (a_log)
			logger::info("[ORG]   {}: {:.3f} ms span, {:.3f} ms in passes, {:.1f} epochs/frame; by pass (exclusive): {}",
				label, segmentTime.spanMs / frames, exclusiveTotal / frames, segmentTime.epochs / frames, detail.empty() ? "-" : detail);
		summary += fmt::format("{}{}: {:.3f} ms/frame ({:.1f} epochs/frame)", summary.empty() ? "" : "\n", label, segmentTime.spanMs / frames, segmentTime.epochs / frames);
		segmentTime = {};
	}
	impl->timedEpochs = 0;
	impl->completedFrames = 0;
	gpuTimingSummary = std::move(summary);
}

org::services::ShaderCompiler* RenderGraphRuntime::ShaderCompiler()
{
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	return impl ? impl->shaderCompiler.get() : nullptr;
#else
	return nullptr;
#endif
}

org::services::PipelineRegistry* RenderGraphRuntime::PipelineRegistry()
{
	// Never destroyed: a rebuild may complete while the process tears down (Shutdown releases what it holds of the device's).
	static auto* registry = [] {
		auto* made = new org::services::PipelineRegistry;
		// A reload's task only starts each rebuild in turn; their compiles go through the compiler's submitter.
		made->Configure([](org::services::ServiceTask a_task) {
			return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Preparation, "ORG pipeline reload", std::move(a_task));
		});
		return made;
	}();
	return registry;
}

void RenderGraphRuntime::RequestTimestampDump(std::uint32_t a_epochs)
{
	timestampDumps.store(static_cast<int>(a_epochs), std::memory_order_relaxed);
}

void RenderGraphRuntime::RequestShaderReload(std::string_view a_changedFile, bool a_force)
{
	logger::info("[ORG] shader reload asked: {}{}", a_changedFile.empty() ? std::string("every live pipeline") : fmt::format("the live pipelines built from {}", a_changedFile),
		a_force ? ", each swapped even if unchanged" : "");
	PipelineRegistry()->RequestReload(a_changedFile, a_force);
}

namespace
{
	/** @brief RequestDefinesReload's file scans still running. */
	std::atomic<int> definesScans{ 0 };

	/** @brief Whether a_text names a_name as a whole identifier. */
	bool NamesIdentifier(std::string_view a_text, std::string_view a_name)
	{
		const auto identifier = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
		for (auto at = a_text.find(a_name); at != std::string_view::npos; at = a_text.find(a_name, at + 1)) {
			const bool before = at > 0 && identifier(a_text[at - 1]);
			const bool after = at + a_name.size() < a_text.size() && identifier(a_text[at + a_name.size()]);
			if (!before && !after)
				return true;
		}
		return false;
	}
}

void RenderGraphRuntime::RequestDefinesReload(std::uint64_t a_from, std::uint64_t a_to)
{
	const auto before = globals::state->GetDefinesAt(a_from);
	const auto after = globals::state->GetDefinesAt(a_to);
	if (!before || !after)
		return;
	// The names added, removed or given another value.
	std::vector<std::string> changed;
	for (const auto* list : { before.get(), after.get() }) {
		const auto* other = list == before.get() ? after.get() : before.get();
		for (const auto& define : *list)
			if (std::ranges::find(*other, define) == other->end() && std::ranges::find(changed, define.first) == changed.end())
				changed.push_back(define.first);
	}
	if (changed.empty())
		return;
	// The shader files are read off the render thread. Only the files that name a changed define, and the files that include
	// those, are reloaded: a define no shader reads changes no binary. The registry rebuilds every entry for a file no entry is
	// built from (an include).
	definesScans.fetch_add(1, std::memory_order_acq_rel);
	const bool posted = RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "ORG defines reload", [changed, a_from, a_to] {
		struct ScanDone
		{
			~ScanDone() { definesScans.fetch_sub(1, std::memory_order_acq_rel); }
		} scanDone;
		const auto& files = ShaderSourceFiles();
		std::vector<std::string> texts(files.size());
		std::vector<std::size_t> reload;
		for (std::size_t i = 0; i < files.size(); ++i) {
			std::ifstream in(files[i], std::ios::binary);
			texts[i].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			if (std::ranges::any_of(changed, [&](const std::string& a_name) { return NamesIdentifier(texts[i], a_name); }))
				reload.push_back(i);
		}
		// Add each includer of a file in the set, by its file name in an #include, until no file is added.
		for (std::size_t next = 0; next < reload.size(); ++next) {
			const auto name = files[reload[next]].filename().string();
			for (std::size_t i = 0; i < files.size(); ++i) {
				if (std::ranges::find(reload, i) != reload.end())
					continue;
				for (auto at = texts[i].find(name); at != std::string::npos; at = texts[i].find(name, at + 1)) {
					const char end = at + name.size() < texts[i].size() ? texts[i][at + name.size()] : ' ';
					const char start = at > 0 ? texts[i][at - 1] : ' ';
					if ((end == '"' || end == '>') && (start == '"' || start == '/' || start == '\\' || start == '<')) {
						reload.push_back(i);
						break;
					}
				}
			}
		}
		std::string names;
		for (const auto& name : changed)
			names += (names.empty() ? "" : ", ") + name;
		if (reload.empty()) {
			logger::info("[ORG] Shader Defines changed (revision {} to {}: {}): no shader reads them, so no pipeline is rebuilt", a_from, a_to, names);
			return;
		}
		std::string list;
		for (const auto i : reload) {
			const auto file = files[i].generic_string();
			list += (list.empty() ? "" : ", ") + files[i].filename().string();
			PipelineRegistry()->RequestReload(file);
		}
		logger::info("[ORG] Shader Defines changed (revision {} to {}: {}): the live pipelines built from {} files are built again: {}", a_from, a_to, names,
			reload.size(), list.substr(0, 1500));
	});
	if (!posted) {
		logger::warn("[ORG] Shader Defines changed (revision {} to {}): the file scan could not be posted; every live pipeline is built again", a_from, a_to);
		PipelineRegistry()->RequestReload();
		definesScans.fetch_sub(1, std::memory_order_acq_rel);
	}
}

bool RenderGraphRuntime::DefinesReloadSettled()
{
	const auto& registry = *PipelineRegistry();
	return definesScans.load(std::memory_order_acquire) == 0 && registry.Idle() && RenderGraph::PipelineVersions::Adopted() >= registry.Generation();
}

void RenderGraphRuntime::ServicePipelineReload()
{
	auto& registry = *PipelineRegistry();
	// A Shader Defines change (the user's field, or a feature define such as LLF's visualisation) rebuilds the live pipelines
	// whose shaders read a changed define, as a shader file reload does (RequestDefinesReload). Frames keep the old pipelines
	// until the graphs adopt the new versions. A program built later reads the new defines itself (ProgramBuild::RefreshDefines).
	if (const auto definesRevision = globals::state->GetDefinesRevision(); definesRevision != definesRevisionSeen) {
		if (definesRevisionSeen && impl)
			RequestDefinesReload(definesRevisionSeen, definesRevision);
		definesRevisionSeen = definesRevision;
	}
	const auto result = registry.Service();
	// A reload still running logs its progress every 10 s, naming rebuilds that are not in yet.
	if (const auto running = registry.Running(); running && running->seconds >= reloadProgressLoggedAt + 10.0) {
		reloadProgressLoggedAt = running->seconds;
		std::string waiting;
		for (const auto& id : running->waiting)
			waiting += (waiting.empty() ? "" : "; ") + id;
		logger::info("[ORG] shader reload running {:.0f} s: {} of {} rebuilds in; waiting on {}", running->seconds, running->entries - running->remaining, running->entries,
			waiting.substr(0, 1500));
	} else if (!running) {
		reloadProgressLoggedAt = 0.0;
	}
	if (result.finished) {
		const auto outcome = registry.LastReload();
		logger::info("[ORG] shader reload: {} of {} pipelines rebuilt ({} failed, {} unchanged) in {:.2f} s off the render thread; {} new versions at pipeline "
					 "generation {}",
			outcome.rebuilt, outcome.entries, outcome.failed, outcome.unchanged, outcome.seconds, result.published, outcome.generation);
		for (const auto& error : outcome.errors)
			logger::error("[ORG] shader reload: {} (it keeps its pipeline)", error.substr(0, 2000));
	}
	if (result.published)
		pipelineGenerationPublished = (std::max)(pipelineGenerationPublished, registry.Generation());
	// The new versions are an event: every graph is built again off the render thread, and the revision that carries the new
	// ShaderGeneration adopts them once every graph is at it (RenderGraph/PipelineVersions.h). Frames keep the old versions meanwhile.
	// Render owner only: a loading screen's thread presents too, and the adopted values are the render thread's.
	if (pipelineGenerationPublished > pipelineGenerationRaised && impl && impl->builds && FrameAnchors::IsRenderOwner()) {
		pipelineGenerationRaised = pipelineGenerationPublished;
		const auto why = fmt::format("shader reload {}: pipeline generation {}", registry.LastReload().serial, pipelineGenerationRaised);
		RenderGraph::Builds::Wanted wanted;
		wanted.all = true;
		RenderGraph::Builds::Ask(std::move(wanted), why);
		(void)RenderGraph::Frame::Vars::Set(RenderGraph::Frame::Vars::ShaderGeneration(), pipelineGenerationRaised, why);
		logger::info("[ORG] {}: every graph is built again off the render thread; the revision that carries it adopts them", why);
	} else if (result.published && impl && impl->host && !impl->builds) {
		// No build manager: the host builds again at its next build point, and those builds pin the new versions.
		impl->host->RequestRebuild("shader reload: new pipeline versions");
	}
	// The versions no graph or kept recording pins any more go once the retirement clock passes everything submitted so far.
	if (impl && impl->host) {
		registry.Release(RenderGraph::Frame::Retirement::SubmittedPoint());
		registry.Retire(RenderGraph::Frame::Retirement::Clock()->Completed());
	} else {
		registry.Release(0);
		registry.Retire(~0ull);
	}
}

const std::vector<std::filesystem::path>& RenderGraphRuntime::ShaderSourceFiles()
{
	// Scanned once, and again after each shader reload that added or removed files. The reference stays valid until this thread's next call.
	static std::mutex mutex;
	static std::shared_ptr<const std::vector<std::filesystem::path>> current;
	static std::uint64_t scannedFor = ~0ull;
	thread_local std::shared_ptr<const std::vector<std::filesystem::path>> held;
	const std::uint64_t generation = PipelineRegistry()->SourcesGeneration();
	std::scoped_lock lock(mutex);
	if (!current || scannedFor != generation) {
		auto found = std::make_shared<std::vector<std::filesystem::path>>();
		std::error_code ec;
		for (auto it = std::filesystem::recursive_directory_iterator(kShaderDirectory, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			const auto extension = it->path().extension();
			if (it->is_regular_file() && (extension == ".hlsl" || extension == ".hlsli"))
				found->push_back(it->path());
		}
		current = std::move(found);
		scannedFor = generation;
	}
	held = current;
	return *held;
}

bool RenderGraphRuntime::DescribeResource(IUnknown* a_object, DxvkOrgInteropResourceInfo& a_info)
{
	// Native mode: the images its device made (the back buffer, the native textures), described as DXVK would describe its own.
	if (impl && impl->native)
		return RenderGraph::Engine::Native::DescribeResource(a_object, a_info);
	// An engine field may hold a tripwire handle (CS_ORG_ENGINE_TARGET_HANDLES): DXVK describes the object it wraps.
	a_object = RenderGraph::Engine::Tripwire::UnwrapObject(a_object);
	if (!impl || !a_object)
		return false;
	a_info = {};
	a_info.version = DXVK_ORG_INTEROP_VERSION;
	const bool described = SUCCEEDED(impl->getResourceInfo(globals::d3d::device, a_object, &a_info));
	return described;
}

namespace
{
	/** @brief Unwraps tripwire handles in a batch for DXVK. Copies into a_scratch only when the batch holds a handle. */
	std::span<IUnknown* const> UnwrapBatch(std::span<IUnknown* const> a_objects, std::vector<IUnknown*>& a_scratch)
	{
		using RenderGraph::Engine::Tripwire::IsHandle;
		if (std::none_of(a_objects.begin(), a_objects.end(), [](IUnknown* a_object) { return a_object && IsHandle(a_object); }))
			return a_objects;
		a_scratch.assign(a_objects.begin(), a_objects.end());
		for (auto& object : a_scratch)
			object = RenderGraph::Engine::Tripwire::UnwrapObject(object);
		return a_scratch;
	}
}

bool RenderGraphRuntime::DescribeResources(std::span<IUnknown* const> a_objects, std::span<DxvkOrgInteropResourceInfo> a_infos, std::span<HRESULT> a_results)
{
	// Native mode: one at a time, from native mode's own records (no DXVK to ask).
	if (impl && impl->native) {
		if (a_infos.size() != a_objects.size() || a_results.size() != a_objects.size())
			return false;
		for (std::size_t i = 0; i < a_objects.size(); ++i)
			a_results[i] = RenderGraph::Engine::Native::DescribeResource(a_objects[i], a_infos[i]) ? S_OK : E_INVALIDARG;
		return true;
	}
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (!impl || a_infos.size() != a_objects.size() || a_results.size() != a_objects.size())
		return false;
	for (auto& info : a_infos) {
		info = {};
		info.version = DXVK_ORG_INTEROP_VERSION;
	}
	const bool described = SUCCEEDED(impl->getResourceInfos(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data(), a_infos.data(), a_results.data()));
	return described;
}

bool RenderGraphRuntime::PinlessImports() const
{
	return impl && impl->trackResources;
}

bool RenderGraphRuntime::TrackResources(std::span<IUnknown* const> a_objects, std::span<DxvkOrgInteropTrackedResource> a_resources, std::span<HRESULT> a_results)
{
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (!PinlessImports() || a_resources.size() != a_objects.size() || a_results.size() != a_objects.size())
		return false;
	for (auto& resource : a_resources) {
		resource = {};
		resource.version = DXVK_ORG_TRACKED_RESOURCE_VERSION;
		resource.info.version = DXVK_ORG_INTEROP_VERSION;
	}
	const bool described = SUCCEEDED(impl->trackResources(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data(), a_resources.data(), a_results.data()));
	return described;
}

void RenderGraphRuntime::UntrackResources(std::span<IUnknown* const> a_objects)
{
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (PinlessImports() && !a_objects.empty())
		impl->untrackResources(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data());
}

bool RenderGraphRuntime::OffStreamQueuesIdle() const
{
	return !impl || (!impl->epochStream && !impl->externalOpen);
}

bool RenderGraphRuntime::EmitExternalCommands(void (*a_record)(void* a_user, VkCommandBuffer a_commandBuffer), void* a_user,
	std::span<const ExternalCommandsWait> a_waits, std::span<const ExternalCommandsWait> a_signals, bool a_bindsState, const char* a_label,
	bool a_fullBarrier)
{
	if (!impl || !a_record)
		return false;
	// Native mode takes no Vulkan command buffers. EmitCommands records BasicRHI commands, and epoch work records inline at execution.
	if (impl->native) {
		static std::atomic_flag logged;
		if (!logged.test_and_set())
			logger::error(
				"[ORG] native: EmitExternalCommands ('{}') takes Vulkan command buffers, which native mode has none of; use EmitCommands "
				"(logged once)",
				a_label ? a_label : "");
		return false;
	}
	// Stages whose commit point this is commit first.
	FrameAnchors::BeforeGpuWork("external commands");
	// DXVK copies the semaphores at the call: one scratch per calling thread (the render thread), reused.
	thread_local std::vector<VkSemaphoreSubmitInfo> semaphores;
	semaphores.clear();
	for (const auto points : { a_waits, a_signals }) {
		for (const auto& point : points) {
			VkSemaphoreSubmitInfo info{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
			info.semaphore = point.semaphore;
			info.value = point.value;
			info.stageMask = point.stages;
			semaphores.push_back(info);
		}
	}
	DxvkOrgInteropExternalCommands commands{};
	commands.version = DXVK_ORG_EXTERNAL_COMMANDS_VERSION;
	commands.flags = (a_bindsState ? DXVK_ORG_EXTERNAL_COMMANDS_BINDS_STATE : 0u) | (a_fullBarrier ? DXVK_ORG_EXTERNAL_COMMANDS_FULL_BARRIER : 0u);
	commands.callback = a_record;
	commands.user = a_user;
	commands.waitCount = static_cast<std::uint32_t>(a_waits.size());
	commands.waits = semaphores.data();
	commands.signalCount = static_cast<std::uint32_t>(a_signals.size());
	commands.signals = semaphores.data() + a_waits.size();
	commands.label = a_label;
	// The guard may flush, and DXVK's worker sees that before these commands. The scratch above is unaffected.
	impl->GuardStreamWaits(a_waits, a_label);
	if (FAILED(impl->emitExternalCommands(globals::d3d::device, &commands)))
		return false;
	impl->NoteExternalCommands(a_label, a_waits, a_signals);
	return true;
}

RenderGraphRuntime::ExternalCommandsWait RenderGraphRuntime::NativeTimelinePoint(const rhi::TimelinePoint& a_point)
{
	const auto& runtime = Get();
	rhi::Timeline object(a_point.t);
	if (runtime.IsActive() && runtime.impl->nativeTimelines) {
		object.impl = runtime.impl->nativeTimelines.Get().impl;
		object.vt = runtime.impl->nativeTimelines.Get().vt;
	}
	rhi::VulkanTimelineInfo info{};
	if (!object || !rhi::QueryNativeTimeline(object, rhi::RHI_IID_VK_TIMELINE, &info, sizeof(info)))
		return {};
	return { static_cast<VkSemaphore_T*>(info.timeline), a_point.value, 0 };
}

bool RenderGraphRuntime::EmitCommands(void (*a_record)(void* a_user, rhi::CommandList& a_commands), void* a_user, const rhi::TimelinePoint* a_waits,
	std::uint32_t a_waitCount, const rhi::TimelinePoint* a_signals, std::uint32_t a_signalCount, bool a_bindsState, const char* a_label, bool a_fullBarrier)
{
	if (!impl || !impl->host)
		return false;
	if (impl->native) {
		// Stages whose commit point this is commit first.
		FrameAnchors::BeforeGpuWork("commands");
		// The commands follow the epochs still on the submission thread: queued after them, or after a drain (Native::EmitCommands).
		return RenderGraph::Engine::Native::EmitCommands(a_record, a_user, a_waits, a_waitCount, a_signals, a_signalCount, a_label);
	}
	// DXVK takes Vulkan semaphores: each point through the host's timelines.
	thread_local std::vector<ExternalCommandsWait> points;
	points.clear();
	for (const auto& point : std::span(a_waits, a_waitCount))
		points.push_back(NativeTimelinePoint(point));
	for (const auto& point : std::span(a_signals, a_signalCount))
		points.push_back(NativeTimelinePoint(point));
	if (std::ranges::any_of(points, [](const ExternalCommandsWait& a_point) { return a_point.semaphore == nullptr; })) {
		static std::atomic_flag logged;
		if (!logged.test_and_set())
			logger::error("[ORG] EmitCommands ('{}'): a wait or signal is not on one of the host's timelines; nothing emitted (logged once)", a_label ? a_label : "");
		return false;
	}
	const std::span<const ExternalCommandsWait> waits(points.data(), a_waitCount), signals(points.data() + a_waitCount, a_signalCount);
	if (!a_record)
		return EmitExternalCommands(&Impl::NoCommands, nullptr, waits, signals, false, a_label, a_fullBarrier);
	auto wrapper = std::make_shared<rhi::CommandListPtr>();
	// DXVK's CS thread frees it in the callback, which may run before the call returns; when the call fails, it never runs.
	auto* commands = new AdoptedCommands{ a_record, a_user, impl->host->Device(), wrapper };
	if (!EmitExternalCommands(&RecordAdoptedCommands, commands, waits, signals, a_bindsState, a_label, a_fullBarrier)) {
		delete commands;
		return false;
	}
	// Released at the frame's end behind the frame's work, which covers these commands.
	{
		const std::lock_guard lock(impl->frameEndLock);
		impl->frameEndReleases.push_back(std::move(wrapper));
	}
	return true;
}

bool RenderGraphRuntime::RecordsAtExecution(std::uint32_t a_epoch) const
{
	if (!impl || !impl->host)
		return false;
	return impl->host->InlineAtExecution() || std::ranges::contains(impl->inStreamEpochs, a_epoch);
}

std::vector<std::uint32_t> RenderGraphRuntime::InStreamEpochs() const
{
	return impl ? impl->inStreamEpochs : std::vector<std::uint32_t>{};
}

winrt::com_ptr<ID3D11Buffer> RenderGraphRuntime::WrapBuffer(org::Resource& a_buffer, const D3D11_BUFFER_DESC& a_desc)
{
	winrt::com_ptr<ID3D11Buffer> result;
	if (!IsActive())
		return result;
	// The wrap names the native buffer, so the buffer never moves.
	RenderGraph::Relocation::Pin(a_buffer);
	// Native mode: a native buffer handle over the graph's buffer.
	if (impl->native)
		return RenderGraph::Engine::Native::WrapBuffer(a_buffer.GetAPIResource(), a_desc, a_buffer.GetName().c_str());
	rhi::VulkanResourceInfo info{};
	const auto api = a_buffer.GetAPIResource();
	if (!rhi::vulkan::get_resource_info(api, info) || !info.resource) {
		logger::error("[ORG] WrapBuffer: '{}' has no Vulkan buffer", a_buffer.GetName());
		return result;
	}
	const auto buffer = rhi::vulkan::from_native_void<VkBuffer>(info.resource);
	if (FAILED(impl->createBufferFromVkBuffer(globals::d3d::device, &a_desc, buffer, result.put()))) {
		logger::error("[ORG] WrapBuffer: DXVK rejected '{}'", a_buffer.GetName());
		result = nullptr;
	} else {
		// The D3D11 view of the graph's buffer: named after it, so VRAM attribution lists the two together.
		Util::SetResourceName(result.get(), "%s (D3D11)", a_buffer.GetName().c_str());
	}
	return result;
}

winrt::com_ptr<ID3D11Resource> RenderGraphRuntime::WrapTexture(const rhi::Resource& a_image, const DxvkOrgInteropTextureWrap& a_wrap,
	DxvkOrgInteropResourceInfo& a_info, const char* a_name, const D3D11_SUBRESOURCE_DATA* a_initialData, RenderGraph::Engine::Native::WrapFlags a_flags)
{
	winrt::com_ptr<ID3D11Resource> result;
	// Native mode: a native texture handle over the port's image. DXVK's wrap only queues its zero fill, so guest ignores a_flags.
	if (IsActive() && impl->native)
		return RenderGraph::Engine::Native::WrapTexture(a_image, a_wrap, a_info, a_name, a_initialData, a_flags);
	if (!IsActive())
		return result;
	rhi::VulkanResourceInfo info{};
	if (!rhi::vulkan::get_resource_info(a_image, info) || !info.resource) {
		logger::error("[ORG] WrapTexture: '{}' has no Vulkan image", a_name);
		return result;
	}
	auto wrap = a_wrap;
	wrap.version = DXVK_ORG_INTEROP_VERSION;
	wrap.image = rhi::vulkan::from_native_void<VkImage>(info.resource);
	wrap.imageFormat = static_cast<VkFormat>(info.nativeFormat);
	wrap.imageFlags = info.flags;
	wrap.imageUsage = info.usage;
	a_info = {};
	a_info.version = DXVK_ORG_INTEROP_VERSION;
	const HRESULT created = a_initialData ? impl->createTextureFromVkImageWithData(globals::d3d::device, &wrap, a_initialData, result.put(), &a_info) :
	                                        impl->createTextureFromVkImage(globals::d3d::device, &wrap, result.put(), &a_info);
	if (FAILED(created)) {
		logger::error("[ORG] WrapTexture: DXVK rejected '{}' (format {}, usage 0x{:X}, flags 0x{:X}; see DXVK's log)", a_name,
			wrap.format, wrap.imageUsage, wrap.imageFlags);
		result = nullptr;
	} else {
		// The D3D11 view of the graph's image, named after it as WrapBuffer names buffers.
		Util::SetResourceName(result.get(), "%s (D3D11)", a_name);
	}
	return result;
}

namespace
{
	/** @brief An event query ended at this point of D3D11's stream; null, logged once, when D3D11 cannot make one. */
	winrt::com_ptr<ID3D11Query> IssueReleaseQuery()
	{
		D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
		winrt::com_ptr<ID3D11Query> query;
		if (FAILED(globals::d3d::device->CreateQuery(&desc, query.put()))) {
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[ORG] a release query could not be made; the release waits for a later frame's");
			return nullptr;
		}
		globals::d3d::context->End(query.get());
		return query;
	}
}

void RenderGraphRuntime::ReleaseAtFrameEnd(std::shared_ptr<const void> a_owner)
{
	if (!a_owner || !impl)
		return;
	const std::lock_guard lock(impl->frameEndLock);
	impl->frameEndReleases.push_back(std::move(a_owner));
}

void RenderGraphRuntime::ReleaseAfterD3D11(std::shared_ptr<const void> a_owner)
{
	if (!a_owner)
		return;
	if (!impl)
		return;  // shut down: DXVK's device is gone or going, and nothing of the graph's runs any more
	if (impl->native) {
		impl->nativeReleases.push_back({ impl->host ? impl->host->SubmissionsMade() : 0, RenderGraph::Engine::Native::GraphicsProgress(), std::move(a_owner) });
		ServiceD3D11Releases();
		return;
	}
	// Parked without a query when D3D11 cannot make one now. A later frame issues it, which is still after the release in the stream.
	impl->d3d11Releases.push_back({ IssueReleaseQuery(), std::move(a_owner) });
	ServiceD3D11Releases();
}

void RenderGraphRuntime::ServiceD3D11Releases()
{
	if (!impl)
		return;
	if (impl->native) {
		const std::uint64_t retired = impl->retiredSubmissions.load(std::memory_order_acquire);
		const std::size_t before = impl->nativeReleases.size();
		while (!impl->nativeReleases.empty() && impl->nativeReleases.front().submissions <= retired) {
			auto& queue = impl->nativeReleases.front().queue;
			if (queue.timeline && queue.submitted && queue.timeline.GetCompletedValue() < queue.submitted)
				break;
			impl->nativeReleases.pop_front();
		}
		if (impl->nativeReleases.empty() || impl->nativeReleases.size() != before)
			impl->nativeHeadWaits = 0;
		else if (++impl->nativeHeadWaits % 2000 == 0) {
			auto& head = impl->nativeReleases.front();
			logger::warn("[ORG] native releases: the head has waited {} services; {} queued; it needs submission {} (retired {}) and queue value {} (completed {})",
				impl->nativeHeadWaits, impl->nativeReleases.size(), head.submissions, retired, head.queue.submitted,
				head.queue.timeline ? head.queue.timeline.GetCompletedValue() : 0);
		}
		return;
	}
	auto& releases = impl->d3d11Releases;
	// Owners parked without a query get one now, in order: each covers its release and everything issued since.
	for (auto& release : releases) {
		if (release.query)
			continue;
		release.query = IssueReleaseQuery();
		if (!release.query)
			break;
	}
	// In stream order: once one is pending (or still parked), every later one is too.
	while (!releases.empty() && releases.front().query &&
		   globals::d3d::context->GetData(releases.front().query.get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
		releases.pop_front();
}

