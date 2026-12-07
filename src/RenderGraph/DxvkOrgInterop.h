#pragma once

// C ABI exported by the DXVK fork (dxvk_d3d11.dll) for clients that record their own
// Vulkan work on DXVK's device. Mirrors extern/dxvk/src/d3d11/d3d11_org_interop.h;
// keep the two identical.
//
// Like DXVKInteropInterfaces.h, Vulkan headers are only included when none are visible,
// so volk-based translation units can include this after rhi_interop_vulkan.h.

#include <d3d11.h>
#include <cstdint>

#ifndef VK_VERSION_1_0
#	include <vulkan/vulkan.h>
#endif

// Version 6 added the guest-device exports, which were removed later. Version 7: dxvkCreateTextureFromVkImage (DxvkOrgInteropTextureWrap).
// Version 8: dxvkPollInteropRelocations2 (DxvkOrgInteropRelocation2: the new storage and when its copy is done). No struct of
// version 7 changed, so DXVK accepts both.
#define DXVK_ORG_INTEROP_VERSION 8u
#define DXVK_ORG_INTEROP_MIN_VERSION 7u

extern "C" {

struct DxvkOrgInteropFeature
{
	const char* extension;  // null for core features
	const char* feature;    // feature struct member name, e.g. "descriptorHeap"
};

struct DxvkOrgInteropFeatureRequest
{
	uint32_t version;
	uint32_t featureCount;
	const DxvkOrgInteropFeature* features;
};

struct DxvkOrgInteropDeviceInfo
{
	uint32_t version;
	PFN_vkGetInstanceProcAddr getInstanceProcAddr;
	VkInstance instance;
	uint32_t instanceApiVersion;
	VkPhysicalDevice physicalDevice;
	VkDevice device;
	VkQueue graphicsQueue;
	uint32_t graphicsQueueFamily;
	uint32_t graphicsQueueIndex;
	uint32_t enabledExtensionCount;
	const char* const* enabledExtensions;
	const VkPhysicalDeviceFeatures2* enabledFeatures;
	uint32_t grantedFeatureCount;
	uint32_t deniedFeatureCount;
	uint32_t enabledInstanceExtensionCount;  // version 2
	const char* const* enabledInstanceExtensions;
	// Version 3: a queue of a compute-only family that DXVK never uses, or null. The client submits to it itself, under a
	// lock of its own; DXVK's resources stay exclusive to its graphics and transfer families.
	VkQueue computeQueue;
	uint32_t computeQueueFamily;
	uint32_t computeQueueIndex;
	// Version 4: a transfer-capable queue for the client's uploads that neither DXVK nor computeQueue uses, or null. The client
	// submits to it itself, under DXVK's submission lock.
	VkQueue uploadQueue;
	uint32_t uploadQueueFamily;
	uint32_t uploadQueueIndex;
	// Version 5: a queue of the transfer-only family for the client's graph copies, which no other queue here uses, or null. The
	// client submits to it itself, under DXVK's submission lock.
	VkQueue copyQueue;
	uint32_t copyQueueFamily;
	uint32_t copyQueueIndex;
};

enum DxvkOrgInteropResourceKind : uint32_t
{
	DXVK_ORG_INTEROP_RESOURCE_BUFFER = 1,
	DXVK_ORG_INTEROP_RESOURCE_IMAGE = 2,
};

struct DxvkOrgInteropBufferInfo
{
	VkBuffer buffer;  // a D3D11 buffer is a range of a (possibly shared) VkBuffer
	VkDeviceSize offset;
	VkDeviceSize size;
	VkDeviceAddress address;  // of the range's first byte
	VkBufferUsageFlags usage;
};

// What the client handles itself (dxvkSetInteropOptions). Set before the first import; it applies to every import after it.
// DXVK_ORG_INTEROP_RESTING_LAYOUTS: the client imports every image in the layout DxvkOrgInteropImageInfo::layout reports (DXVK's
// own resting layout for it), uses it exclusively unless that layout is GENERAL, and leaves it in that layout again before
// DXVK's next command. DXVK then never moves an imported image to GENERAL. Without it, DXVK pins every imported image there,
// which on AMD's Windows driver turns its colour and depth compression off for DXVK's passes and the client's.
enum DxvkOrgInteropOptionBits : uint32_t
{
	DXVK_ORG_INTEROP_RESTING_LAYOUTS = 1u << 0,
};
typedef HRESULT(__stdcall* PFN_dxvkSetInteropOptions)(ID3D11Device* pDevice, uint32_t options);

struct DxvkOrgInteropImageInfo
{
	VkImage image;
	VkImageType type;
	VkFormat format;
	VkImageCreateFlags flags;
	VkExtent3D extent;
	uint32_t mipLevels;
	uint32_t arrayLayers;
	VkSampleCountFlagBits samples;
	VkImageUsageFlags usage;
	VkImageLayout layout;  // the layout DXVK keeps the image in between its own commands
	VkImageViewType viewType;  // the SRV's view, or the whole image for a texture
	VkFormat viewFormat;
	VkComponentMapping components;
	VkImageSubresourceRange subresourceRange;
};

struct DxvkOrgInteropResourceInfo
{
	uint32_t version;
	uint32_t kind;  // DxvkOrgInteropResourceKind
	DxvkOrgInteropBufferInfo buffer;
	DxvkOrgInteropImageInfo image;
};

typedef void (*PFN_dxvkOrgInteropTeardown)(void* user, VkDevice device);
typedef void (*PFN_dxvkOrgInteropSubmitted)(void* user, VkResult result);
// On DXVK's submission thread in stream order with the graphics queue locked (dxvkEnqueueQueueCallback).
typedef void (*PFN_dxvkOrgInteropQueueCallback)(void* user, VkQueue queue);
// On DXVK's worker thread in D3D11 stream order, outside any render pass, with the command buffer it records
// (dxvkEmitCommandBufferCallback).
typedef void (*PFN_dxvkOrgInteropCommandBufferCallback)(void* user, VkCommandBuffer commandBuffer);

// Client command buffers submitted in D3D11 stream order (dxvkEnqueueInteropSubmission).
struct DxvkOrgInteropSubmission
{
	uint32_t version;
	uint32_t waitCount;
	const VkSemaphoreSubmitInfo* waits;
	uint32_t commandBufferCount;
	const VkCommandBufferSubmitInfo* commandBuffers;
	uint32_t signalCount;
	const VkSemaphoreSubmitInfo* signals;
	PFN_dxvkOrgInteropSubmitted onSubmitted;  // on DXVK's submission thread, after vkQueueSubmit2
	void* user;
	const char* label;  // version 2, optional: a queue label around the submission under a capture tool
};

typedef HRESULT(__stdcall* PFN_dxvkRequestDeviceFeatures)(const DxvkOrgInteropFeatureRequest* pRequest);
// Device extensions for the next device beyond the features (a profiler's driver interface, VK_AMD_gpa_interface): each
// enabled where the device supports it; DXVK never uses them. Adds to earlier requests.
typedef HRESULT(__stdcall* PFN_dxvkRequestDeviceExtensions)(uint32_t extensionCount, const char* const* ppExtensions);

// Descriptor binding models; the values equal BasicRHI's rhi::vulkan::BindingModelBits.
enum DxvkOrgInteropBindingModelBits : uint32_t
{
	DXVK_ORG_BINDING_MODEL_DESCRIPTOR_HEAP = 1u << 0,    // the client is granted descriptorHeap
	DXVK_ORG_BINDING_MODEL_DESCRIPTOR_BUFFER = 1u << 1,  // the client is granted descriptorBuffer and mutableDescriptorType
};

// During each device creation attempt, once DXVK picked its physical device and its own model (dxvkPreferredModel: one
// bit, or 0 for legacy descriptor sets), before the VkDevice exists: the models the client can record with. Instance-level
// Vulkan queries only; must not call into D3D11 or DXVK, and must not throw.
typedef uint32_t (*PFN_dxvkOrgInteropBindingModelCallback)(void* user, VkInstance instance, VkPhysicalDevice physicalDevice,
	PFN_vkGetInstanceProcAddr getInstanceProcAddr, uint32_t dxvkPreferredModel);

#define DXVK_ORG_BINDING_MODEL_NEGOTIATION_VERSION 1u

struct DxvkOrgInteropBindingModelNegotiation
{
	uint32_t version;  // DXVK_ORG_BINDING_MODEL_NEGOTIATION_VERSION
	PFN_dxvkOrgInteropBindingModelCallback callback;  // null clears it
	void* user;
};

// Before the device is created: DXVK runs on its own choice if accepted, else (heap <-> buffer only) on the other accepted model the
// device supports (dxvk.enableDescriptorHeap/enableDescriptorBuffer keep precedence), else on its own choice; legacy sets stay. The client is only ever granted
// DXVK's model: descriptorHeap on heaps, descriptorBuffer + mutableDescriptorType on descriptor buffers, neither on legacy sets.
typedef HRESULT(__stdcall* PFN_dxvkSetBindingModelCallback)(const DxvkOrgInteropBindingModelNegotiation* pNegotiation);

// enabledFeatures chains Vulkan 1.1-1.3 and the descriptor heap, descriptor buffer, mutable descriptor type, device-generated
// commands and robustness2 feature structs; walk it by sType.
typedef HRESULT(__stdcall* PFN_dxvkGetInteropDeviceInfo)(ID3D11Device* pDevice, DxvkOrgInteropDeviceInfo* pInfo);
typedef HRESULT(__stdcall* PFN_dxvkCreateBufferFromVkBuffer)(ID3D11Device* pDevice,
	const D3D11_BUFFER_DESC* pDesc, VkBuffer buffer, ID3D11Buffer** ppBuffer);

// A client-owned image to wrap as a D3D11 texture (dxvkCreateTextureFromVkImage): the D3D11 description, then the image and
// what it was created with.
struct DxvkOrgInteropTextureWrap
{
	uint32_t version;
	uint32_t dimension;  // D3D11_RESOURCE_DIMENSION_TEXTURE2D or _TEXTURE3D
	uint32_t width;
	uint32_t height;
	uint32_t depthOrArraySize;  // the depth of a 3D texture, the array size of a 2D one (six per cube)
	uint32_t mipLevels;
	uint32_t format;  // a typed DXGI_FORMAT: views of another format need VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT on the image
	uint32_t sampleCount;
	uint32_t bindFlags;  // D3D11_BIND_*
	uint32_t miscFlags;  // only D3D11_RESOURCE_MISC_TEXTURECUBE
	VkImage image;
	VkFormat imageFormat;  // the image's format, create flags and usage, exactly as created
	VkImageCreateFlags imageFlags;
	VkImageUsageFlags imageUsage;
};
// Wraps a client-owned VkImage as a D3D11 texture (2D or 3D, returned as its ID3D11Resource). The client keeps the image and its
// memory, which must outlive DXVK's GPU use of the texture (wait for an event query issued after the last release). DEFAULT usage,
// no CPU access; the image needs every usage the bind flags imply and the format DXVK picks. DXVK zeroes it in its stream and from
// then on it rests in pInfo->image.layout, as for dxvkGetInteropResourceInfo.
typedef HRESULT(__stdcall* PFN_dxvkCreateTextureFromVkImage)(ID3D11Device* pDevice, const DxvkOrgInteropTextureWrap* pWrap,
	ID3D11Resource** ppTexture, DxvkOrgInteropResourceInfo* pInfo);
// dxvkCreateTextureFromVkImage with the texture's contents, one entry per subresource: DXVK uploads them in its stream where the
// plain call zeroes the image. Any thread. Optional (no version of its own): null pInitialData is the plain call.
typedef HRESULT(__stdcall* PFN_dxvkCreateTextureFromVkImageWithData)(ID3D11Device* pDevice, const DxvkOrgInteropTextureWrap* pWrap,
	const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Resource** ppTexture, DxvkOrgInteropResourceInfo* pInfo);
typedef HRESULT(__stdcall* PFN_dxvkSetDeviceTeardownCallback)(PFN_dxvkOrgInteropTeardown pCallback, void* pUser);
typedef HRESULT(__stdcall* PFN_dxvkEnqueueInteropSubmission)(ID3D11Device* pDevice, const DxvkOrgInteropSubmission* pSubmission);

// Several submissions as one (dxvkEnqueueInteropSubmissions): one flush, one stream entry, one vkQueueSubmit2.
struct DxvkOrgInteropSubmissionBatch
{
	uint32_t version;
	uint32_t submitCount;
	const VkSubmitInfo2* submits;  // pNext and flags ignored
	PFN_dxvkOrgInteropSubmitted onSubmitted;
	void* user;
	const char* label;
};
typedef HRESULT(__stdcall* PFN_dxvkEnqueueInteropSubmissions)(ID3D11Device* pDevice, const DxvkOrgInteropSubmissionBatch* pBatch);
// Describes a buffer, texture or SRV and marks it stable (never relocated or renamed from then on).
// Buffers the application can map are rejected (E_INVALIDARG): discard maps rename them.
typedef HRESULT(__stdcall* PFN_dxvkEnqueueQueueCallback)(ID3D11Device* pDevice, PFN_dxvkOrgInteropQueueCallback pCallback, void* pUser);
typedef HRESULT(__stdcall* PFN_dxvkEmitCommandBufferCallback)(ID3D11Device* pDevice, PFN_dxvkOrgInteropCommandBufferCallback pCallback, void* pUser);

// Real work recorded into DXVK's command buffer (dxvkEmitExternalCommands). The callback runs as dxvkEmitCommandBufferCallback's,
// outside any render pass (ended, not suspended: every image in DxvkOrgInteropImageInfo::layout, deferred clears done), after DXVK
// flushed its barriers. The client leaves every image it touched in that layout, ends what it began, and releases its own accesses
// with barriers (or sets FULL_BARRIER): DXVK's barrier tracker never sees them.
enum DxvkOrgInteropExternalCommandsFlagBits
{
	// The callback binds pipelines, layouts, descriptor heaps or buffers, push data, vertex/index buffers or dynamic state: DXVK
	// forgets every binding afterwards and rebinds its descriptor heaps or buffers.
	DXVK_ORG_EXTERNAL_COMMANDS_BINDS_STATE = 1u << 0,
	// DXVK records a full memory barrier (all commands, writes -> reads and writes) after the callback.
	DXVK_ORG_EXTERNAL_COMMANDS_FULL_BARRIER = 1u << 1,
};

#define DXVK_ORG_EXTERNAL_COMMANDS_VERSION 1u

struct DxvkOrgInteropExternalCommands
{
	uint32_t version;  // DXVK_ORG_EXTERNAL_COMMANDS_VERSION
	uint32_t flags;    // DxvkOrgInteropExternalCommandsFlagBits
	PFN_dxvkOrgInteropCommandBufferCallback callback;
	void* user;
	// Timeline waits and signals joined to the graphics submission that executes the commands (stages 0: all commands); copied.
	// A signal completes once that whole submission did; values grow in stream order per semaphore.
	uint32_t waitCount;
	const VkSemaphoreSubmitInfo* waits;
	uint32_t signalCount;
	const VkSemaphoreSubmitInfo* signals;
	const char* label;  // optional debug label region around the commands; copied
};
typedef HRESULT(__stdcall* PFN_dxvkEmitExternalCommands)(ID3D11Device* pDevice, const DxvkOrgInteropExternalCommands* pCommands);
// A place in the D3D11 stream for external commands known only later (dxvkEmitDeferredExternalCommands). The callback runs once on
// DXVK's worker thread, in stream order, and may block until it knows them. It records any number of external commands through the
// recorder, each as dxvkEmitExternalCommands would have; with split, DXVK ends and submits its command list first.
struct DxvkOrgInteropStreamRecorder
{
	void* context;
	HRESULT (*record)(void* context, const DxvkOrgInteropExternalCommands* pCommands, VkBool32 split);
};
typedef void (*PFN_dxvkOrgInteropDeferredCallback)(void* user, const DxvkOrgInteropStreamRecorder* pRecorder);
typedef HRESULT(__stdcall* PFN_dxvkEmitDeferredExternalCommands)(ID3D11Device* pDevice, PFN_dxvkOrgInteropDeferredCallback pCallback, void* pUser);
// On DXVK's worker thread: onEnd records into each command buffer right before it ends, onBegin into the next right
// after it begins, so that what a client opened in one stays balanced across DXVK's flushes. Null clears them.
typedef HRESULT(__stdcall* PFN_dxvkSetCommandBufferBoundaryCallbacks)(ID3D11Device* pDevice, PFN_dxvkOrgInteropCommandBufferCallback pOnEnd,
	PFN_dxvkOrgInteropCommandBufferCallback pOnBegin, void* pUser);
typedef HRESULT(__stdcall* PFN_dxvkGetInteropResourceInfo)(ID3D11Device* pDevice, IUnknown* pObject, DxvkOrgInteropResourceInfo* pInfo);
// dxvkGetInteropResourceInfo for many objects: the buffers needing a stable address are pinned by one chunk on DXVK's worker
// thread, one synchronization in all. pResults[i] is object i's result.
typedef HRESULT(__stdcall* PFN_dxvkGetInteropResourceInfos)(ID3D11Device* pDevice, UINT count, IUnknown* const* pObjects, DxvkOrgInteropResourceInfo* pInfos, HRESULT* pResults);

// Pinless imports. dxvkTrackInteropResources describes resources like dxvkGetInteropResourceInfos without pinning them: each
// call counts one import of each object's resource, and while it has any, DXVK may still move it, only with moves that copy its
// contents (renames that discard them are suppressed). Each move is a relocation (dxvkPollInteropRelocations) holding the old
// storage, valid and in the described layout until dxvkReleaseInteropStorage. Tracked resources are never evicted. The client
// keeps a reference on each object until dxvkUntrackInteropResources (any thread) ends the import.
#define DXVK_ORG_TRACKED_RESOURCE_VERSION 1u
// A tracked resource the GPU writes (a render target, depth, storage image or buffer) is pinned instead: it never moves, as its
// old storage would read stale after a move.
#define DXVK_ORG_TRACKED_PINNED 1u
struct DxvkOrgInteropTrackedResource
{
	uint32_t version;  // DXVK_ORG_TRACKED_RESOURCE_VERSION
	uint32_t flags;    // DXVK_ORG_TRACKED_PINNED
	uint64_t cookie;         // names the resource (not the view) in relocations; never reused
	uint64_t storageSerial;  // the storage info describes: a relocation with a greater serial replaced it
	DxvkOrgInteropResourceInfo info;  // info.version: DXVK_ORG_INTEROP_VERSION
};
struct DxvkOrgInteropRelocation
{
	uint64_t cookie;
	uint64_t storageSerial;  // the new storage's
	void* storage;           // the old storage, alive until dxvkReleaseInteropStorage
	uint32_t kind;           // DxvkOrgInteropResourceKind
	uint32_t reserved;
};
typedef HRESULT(__stdcall* PFN_dxvkTrackInteropResources)(ID3D11Device* pDevice, UINT count, IUnknown* const* pObjects, DxvkOrgInteropTrackedResource* pResources, HRESULT* pResults);
typedef HRESULT(__stdcall* PFN_dxvkUntrackInteropResources)(ID3D11Device* pDevice, UINT count, IUnknown* const* pObjects);
// Takes up to capacity relocations, oldest first (any thread). Each taken must be released, including those of resources no
// longer imported.
typedef HRESULT(__stdcall* PFN_dxvkPollInteropRelocations)(ID3D11Device* pDevice, DxvkOrgInteropRelocation* pRelocations, uint32_t capacity, uint32_t* pCount);
// Version 8: one move of a tracked resource with its new storage. The first fields match DxvkOrgInteropRelocation.
// - next describes the new storage as dxvkTrackInteropResources describes the whole resource (next.version is 8). A buffer: the new
//   range's buffer, offset, address and usage; size is DXVK's size, at least the imported one. An image: the new VkImage, its
//   properties, usage and the layout it rests in now; a client that imported a view keeps its own view fields. The handles stay valid
//   until the resource moves again or the client ends its last import.
// - DXVK's timeline readySemaphore reaches readyValue once the command list holding the copy completed. The client must not read the
//   new storage before that. Work enqueued into DXVK's stream after the poll returned runs after the copy and needs nothing. Another
//   queue waits for a signal of such work, or for readySemaphore directly: never a wait DXVK's stream waits for before its next
//   flush, and never a host wait that holds DXVK's submission lock. The client must not signal the semaphore.
struct DxvkOrgInteropRelocation2
{
	uint64_t cookie;
	uint64_t storageSerial;  // the new storage's
	void* storage;           // the old storage, alive until dxvkReleaseInteropStorage
	uint32_t kind;           // DxvkOrgInteropResourceKind
	uint32_t reserved;
	DxvkOrgInteropResourceInfo next;
	VkSemaphore readySemaphore;
	uint64_t readyValue;
};
// dxvkPollInteropRelocations with the new storage and its ready point. Takes up to capacity, oldest first (any thread). Both exports
// take from the same queue. Each one taken must be released, including those of resources no longer imported.
typedef HRESULT(__stdcall* PFN_dxvkPollInteropRelocations2)(ID3D11Device* pDevice, DxvkOrgInteropRelocation2* pRelocations, uint32_t capacity, uint32_t* pCount);
typedef HRESULT(__stdcall* PFN_dxvkReleaseInteropStorage)(ID3D11Device* pDevice, UINT count, void* const* pStorages);
// Address of the immediate context's submission counter: +1 each time DXVK closes a command list (implicit
// flushes, Flush(), the flush ahead of an enqueued submission). Read on the immediate context's thread.
// Locks DXVK's queue submissions (TRUE) or unlocks them (FALSE): held around each of DXVK's vkQueueSubmit calls, never across
// a present. For submissions to the queues DXVK never uses (computeQueue, uploadQueue, copyQueue).
typedef HRESULT(__stdcall* PFN_dxvkLockQueueSubmissions)(ID3D11Device* pDevice, BOOL lock);
typedef HRESULT(__stdcall* PFN_dxvkGetSubmissionCounter)(ID3D11Device* pDevice, const volatile uint64_t** ppCounter);

// Submission trace (diagnostics): every submission on DXVK's graphics queue, bracketed by timestamps.
enum DxvkOrgSubmissionKind
{
	DXVK_ORG_SUBMISSION_COMMAND_LIST = 0,
	DXVK_ORG_SUBMISSION_EXTERNAL = 1,
	DXVK_ORG_SUBMISSION_PRESENT = 2,
};

struct DxvkOrgSubmissionTraceRecord
{
	uint32_t kind;          // DxvkOrgSubmissionKind
	uint32_t flushType;     // command lists: the GpuFlushType that closed it, ~0u if unknown
	uint64_t submissionId;  // command lists flushed by the immediate context: its submission counter value
	int64_t appQpc;         // command lists: the application thread issued the flush
	int64_t csQpc;          // command lists: DXVK's CS thread closed the list
	int64_t queueQpc;       // the submission thread handed it to the queue
	uint64_t gpuBegin;      // timestamp ticks when the GPU reached it (0 for presents)
	uint64_t gpuEnd;        // timestamp ticks once everything up to its end completed (0 for presents)
	char label[64];         // flush reason, or the external submission's label
};

typedef HRESULT(__stdcall* PFN_dxvkSetSubmissionTrace)(ID3D11Device* pDevice, BOOL enable);
typedef HRESULT(__stdcall* PFN_dxvkReadSubmissionTrace)(ID3D11Device* pDevice, DxvkOrgSubmissionTraceRecord* pRecords, uint32_t capacity, uint32_t* pCount);

// VRAM attribution: every DXVK buffer and image carries a label (the creating thread's owner scope, DXVK's internal kind, the
// D3D11 object it backs and that object's debug name), kept independent of DXVK_DEBUG.
#define DXVK_MEMORY_REPORT_VERSION 1u

#define DXVK_MEMORY_RESOURCE_OWNS_MEMORY (1u << 0)  // dedicated VkDeviceMemory
#define DXVK_MEMORY_RESOURCE_CAN_MOVE (1u << 4)
#define DXVK_MEMORY_RESOURCE_IMPORTED (1u << 5)  // memory DXVK did not allocate, e.g. dxvkCreateBufferFromVkBuffer
#define DXVK_MEMORY_RESOURCE_ORG_RETIRED (1u << 8)

	// One live DXVK buffer or image and its current storage.
	struct DxvkMemoryResourceRow
	{
		uint64_t cookie;
		uint64_t parentCookie;  // the resource this one is part of (a texture's mapped subresource buffers), or 0
		uint64_t size;          // the current storage's size in bytes
		uint64_t memory;        // VkDeviceMemory, 0 for imported or sparse storage
		uint64_t offset;
		uint32_t flags;  // DXVK_MEMORY_RESOURCE_*
		uint32_t isImage;
		uint32_t isSparse;
		uint32_t memoryType;  // ~0u for imported or sparse storage
		uint32_t heapIndex;   // ~0u for imported or sparse storage
		uint32_t format;      // VkFormat, images only
		uint32_t width;       // buffers: size in bytes, clamped
		uint32_t height;
		uint32_t depth;
		uint32_t mipLevels;
		uint32_t layers;
		uint32_t usage;  // VkImageUsageFlags or VkBufferUsageFlags
		uint32_t idleFrames;
		// Interned strings, valid while the device lives; null when absent.
		const char* owner;   // the creating thread's owner scope
		const char* kind;    // DXVK's internal kind, e.g. "Staging buffer"
		const char* origin;  // e.g. "D3D11 buffer", "D3D11 texture", "D3D11 mapped subresource"
		char name[96];       // the debug name the application gave the D3D11 object, truncated
	};

	// One memory heap: Vulkan's view of it, and DXVK's share.
	struct DxvkMemoryHeapReport
	{
		uint32_t version;  // DXVK_MEMORY_REPORT_VERSION
		uint32_t heapIndex;
		uint32_t heapFlags;    // VkMemoryHeapFlags
		uint32_t hasVkBudget;  // VK_EXT_memory_budget is supported: vkUsage and vkBudget are valid
		uint64_t heapSize;
		uint64_t vkUsage;  // process-wide usage of the heap (VK_EXT_memory_budget)
		uint64_t vkBudget;
		uint64_t dxvkBudget;       // DXVK's own budget for the heap
		uint64_t dxvkAllocated;    // VkDeviceMemory DXVK allocated: chunks and dedicated allocations
		uint64_t dxvkUsed;         // suballocated and dedicated memory in use, caches included
		uint64_t cacheBytes;       // free allocations held by DXVK's shared allocation caches
		uint64_t orgRetiredBytes;  // old storages a client holds after relocations (dxvkReleaseInteropStorage)
	};

	// Owner scopes on the calling thread: every buffer and image DXVK creates on it until the matching pop is labeled with the
	// owner. The string must stay valid until the pop. Scopes nest.
	typedef void(__stdcall* PFN_dxvkPushResourceOwner)(const char* owner);
	typedef void(__stdcall* PFN_dxvkPopResourceOwner)(void);
	// The owner of a resource that already exists (a buffer, a texture, or the texture behind an SRV); without overwrite, an owner
	// from a creation scope is kept. The string is copied.
	typedef HRESULT(__stdcall* PFN_dxvkSetResourceOwner)(ID3D11Device* pDevice, IUnknown* pObject, const char* pOwner, BOOL overwrite);
	// Asks for a snapshot of every live buffer and image, taken on DXVK's CS thread; does not wait for it.
	typedef HRESULT(__stdcall* PFN_dxvkRequestMemorySnapshot)(ID3D11Device* pDevice);
	// Copies the last completed snapshot, up to capacity rows; *pCount is its row count, *pSerial (optional) its serial (0 before
	// the first). S_FALSE if capacity was too small.
	typedef HRESULT(__stdcall* PFN_dxvkSetResourcesSpillable)(ID3D11Device* pDevice, uint32_t count, const uint64_t* pCookies, BOOL spillable, uint32_t* pQueued);
	typedef HRESULT(__stdcall* PFN_dxvkSetDefragPressurePercent)(ID3D11Device* pDevice, uint32_t percent);
	typedef HRESULT(__stdcall* PFN_dxvkForceResourcePlacement)(ID3D11Device* pDevice, uint32_t count, const uint64_t* pCookies, BOOL toSystem, uint32_t* pQueued);
	typedef HRESULT(__stdcall* PFN_dxvkReadMemorySnapshot)(ID3D11Device* pDevice, DxvkMemoryResourceRow* pRows, uint32_t capacity, uint32_t* pCount, uint64_t* pSerial);
	// One report per memory heap, up to capacity; *pCount is the heap count. Set each report's version.
	typedef HRESULT(__stdcall* PFN_dxvkGetMemoryHeapReports)(ID3D11Device* pDevice, DxvkMemoryHeapReport* pReports, uint32_t capacity, uint32_t* pCount);

	// A Vulkan device DXVK adopts for a D3D11 device of its own (dxvkCreateDeviceOnVkDevice). The client made the instance and the
	// device and keeps them. DXVK submits to the one queue given and calls lockQueue around every access to it. enabledFeatures is
	// the pNext chain the device was made with; DXVK uses only what it enables.
	struct DxvkOrgImportDeviceInfo
	{
		uint32_t version;  // 1
		PFN_vkGetInstanceProcAddr getInstanceProcAddr;
		VkInstance instance;
		uint32_t instanceExtensionCount;
		const char* const* instanceExtensions;
		VkPhysicalDevice physicalDevice;
		VkDevice device;
		VkQueue queue;
		uint32_t queueFamily;
		uint32_t queueIndex;
		uint32_t deviceExtensionCount;
		const char* const* deviceExtensions;
		const VkPhysicalDeviceFeatures2* enabledFeatures;
		void (*lockQueue)(void* user, BOOL lock);
		void* user;
	};
	// A D3D11 device (feature level 11_1 at most) and its immediate context on the client's Vulkan device. It has no DXGI adapter.
	typedef HRESULT(__stdcall* PFN_dxvkCreateDeviceOnVkDevice)(const DxvkOrgImportDeviceInfo* pInfo, ID3D11Device** ppDevice,
		ID3D11DeviceContext** ppImmediateContext);

// VRAM attribution's debug features: process-wide, for resources created afterwards (set before the device exists).
#define DXVK_MEMORY_DEBUG_CREATION_STACKS (1u << 0)  // record each buffer's and image's creation stack
	typedef void(__stdcall* PFN_dxvkConfigureMemoryDebug)(uint32_t flags);
	// A live resource's creation stack (return addresses, innermost first; DXVK's own frames first), up to capacity; *pCount is its
	// depth. S_FALSE if none was recorded or the resource is gone.
	typedef HRESULT(__stdcall* PFN_dxvkGetResourceCreationStack)(ID3D11Device* pDevice, uint64_t cookie, void** pFrames, uint32_t capacity, uint32_t* pCount);
}
