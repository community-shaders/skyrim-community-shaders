#pragma once

// What NativeDevice*.cpp share: the native device's state (NativeState), its resource records, the immediate context's
// submission path, and the functions one file defines for another. Only those files include it.

#include "RenderGraph/Engine/Native/Native.h"

#include <OpenRenderGraph/Runtime.h>

#include <mutex>
#include <set>
// Records mirror D3D11 description member names, and locals that copy them keep those names.
#pragma warning(disable: 4458)

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include <rhi_helpers.h>
#include <rhi_memcheck.h>

#include <d3d11_1.h>
#include <functional>

#include "Aftermath.h"
#include "RenderGraph/PipelineCache.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/NativePresenter.h"
#include "Features/Upscaling/Streamline.h"
#include "Globals.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/Engine/Tripwire/GuestDevice.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/Engine/D3D12Device.h"
#include "RenderGraph/Engine/Skeleton/SkeletonSites.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"
#include "Utils/FrameTiming.h"
#include "Utils/Align.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/TextureShape.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/DeviceMemory.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>

#if defined(CS_ORG_HAS_D3D12)
#	include <d3d12.h>
#endif

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/Relocation.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <chrono>
#include <mutex>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief The native device's internals, shared by NativeDevice*.cpp. The using-directive below lets their code name these
	 * without a prefix, as the public functions of this namespace do.
	 */
	namespace detail
	{
		// Defined in NativeDevice.cpp.
		bool OnD3D12();

		/** @brief Where one D3D11 subresource lies in a CPU-side copy of a texture. */
		struct SubresourceLayout
		{
			uint64_t offset = 0;
			uint32_t rowPitch = 0;
			uint32_t depthPitch = 0;
			// Depth-stencil staging keeps the GPU's separate planes at these offsets. The CPU sees D3D11's interleaved texels at offset.
			uint64_t depthOffset = 0, stencilOffset = 0;
			uint32_t depthRowPitch = 0, stencilRowPitch = 0;
		};

		/** @brief A texture's shape. Rows and row bytes count blocks for compressed formats. */
		struct Shape
		{
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
			rhi::Format format = rhi::Format::Unknown;
			uint32_t width = 1, height = 1, depth = 1, mips = 1, layers = 1;
			bool blocks = false;
			uint32_t blockBytes = 4;
			// The aspect a buffer copy takes is depth for depth-stencil formats.
			VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
			VkImageAspectFlags copyAspect = VK_IMAGE_ASPECT_COLOR_BIT;
			// Differs from format only for a D3D12 typeless depth image, whose views take its depth format.
			rhi::Format viewFormat = rhi::Format::Unknown;

			uint32_t Width(uint32_t a_mip) const { return (std::max)(width >> a_mip, 1u); }
			uint32_t Height(uint32_t a_mip) const { return (std::max)(height >> a_mip, 1u); }
			uint32_t Depth(uint32_t a_mip) const { return (std::max)(depth >> a_mip, 1u); }
			uint32_t Subresources() const { return mips * layers; }
			uint32_t BlockSize() const { return blocks ? 4u : 1u; }
			uint32_t Rows(uint32_t a_height) const { return (a_height + BlockSize() - 1) / BlockSize(); }
			uint32_t RowBytes(uint32_t a_width) const { return (a_width + BlockSize() - 1) / BlockSize() * blockBytes; }
		};

		struct NativeResource : std::enable_shared_from_this<NativeResource>
		{
			enum class Kind : uint8_t
			{
				Buffer,
				Image,    // DEFAULT, IMMUTABLE or DYNAMIC
				Staging,  // a buffer laid out by subresource
				Shell,    // no storage, read through its window
			};
			/**
			 * @brief Who keeps an image's state. Host images are imported by the graph. Tracked images are ORG textures.
			 * Exempt images were made with contents, are only read, and rest in the shader-read state untracked.
			 */
			enum class Ownership : uint8_t
			{
				Host,
				Tracked,
				Exempt,
			};
			Kind kind = Kind::Buffer;
			Ownership ownership = Ownership::Host;
			// Declared before resource so the import below is destroyed first.
			std::shared_ptr<org::PixelBuffer> graphOwned;
			rhi::ResourcePtr resource;
			std::string name;
			std::string debugName;                      // under the registry's lock: the last name D3D11 code gave it
			std::atomic<uint64_t> committedBytes{ 0 };  // an image's own allocation, set once its shape is
			VkBuffer vkBuffer = VK_NULL_HANDLE;
			VkDeviceSize offset = 0;  // where the buffer starts in vkBuffer (a packed D3D12 buffer shares its resource)
			VkDeviceAddress address = 0;  // 0 when the buffer has none
			VkBufferUsageFlags usage = 0;
			uint64_t size = 0;
			bool hostVisible = false;
			bool readback = false;
			// An upload buffer's mapping (MapForLife). Destroying the resource ends it.
			std::atomic<void*> lifeMapping{ nullptr };
			// Set once the graph imports the buffer. The CPU must then wait for graph work before touching its memory.
			std::atomic<bool> graphShared{ false };
			D3D11_BUFFER_DESC bufferDesc{};
			DxvkOrgInteropImageInfo image{};
			Shape shape;
			std::vector<SubresourceLayout> layout;
			// A DYNAMIC texture's CPU side. Map writes it and Unmap copies it into the image.
			std::shared_ptr<NativeResource> upload;
			// Lets Map wait only for the last immediate work that used this resource.
			std::atomic<uint64_t> lastUse{ 0 };
			// Whether a GPU copy wrote the depth-stencil planes since Map last rebuilt the CPU texels.
			std::atomic<bool> planesNewer{ false };
			bool planeFloat = false;
			// A UAV twin that GenerateMips builds the chain in, made on first use.
			std::shared_ptr<NativeResource> mipScratch;
			std::mutex windowLock;
			winrt::com_ptr<ID3D11ShaderResourceView> window;
			bool streamEnabled = false;
			// Read by the undeclared-access check.
			UINT bindFlags = 0;
			D3D11_USAGE d3dUsage = D3D11_USAGE_DEFAULT;
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			bool initialData = false;
			std::atomic<bool> written{ false };
			const uint64_t serial;
			// Exempt texture state. The immediate context moves it out of shader-read and back around its own work.
			std::atomic<bool> restsShaderRead{ false };
			uint64_t readyValue = 0;
			std::atomic<bool> promoted{ false };
			std::mutex graphLock;
			std::shared_ptr<org::ExternalTextureResource> exemptResource;
			// A static vertex or index buffer (WrapGeometry), and under graphLock the range the description above names.
			std::shared_ptr<org::RangeItem> geometry;
			std::shared_ptr<const org::Range> described;

			NativeResource();
			~NativeResource();
			NativeResource(const NativeResource&) = delete;
			NativeResource& operator=(const NativeResource&) = delete;

			/**
			 * @brief A graph-owned texture's backing moved (an ORG relocation). Under graphLock, points the record at the new image:
			 * a_next is the context's import of it and a_image its description. Returns the old import, which the caller releases once
			 * no work can use it.
			 */
			rhi::ResourcePtr Rebind(rhi::ResourcePtr a_next, const DxvkOrgInteropImageInfo& a_image);
		};

		/** @brief The live NativeResource records, so DescribeResource can tell them from other owners. */
		struct Registry
		{
			std::mutex lock;
			std::unordered_set<const void*> live;
		};

		// Defined in NativeDeviceResources.cpp.
		Registry& GetRegistry();
		void NoteOwnedImage(NativeResource& a_record);

		// Defined in NativeDevicePresent.cpp. Labels name the work in crash markers.
		void BeginLabel(rhi::CommandList& a_list, const std::string& a_label);
		void EndLabel(rhi::CommandList& a_list);

		/**
		 * @brief Native mode's one way to submit work outside the graphs: the immediate context's operations, DCLF's commands outside
		 * its epochs and the present's copy, one at a time in call order, all through ORG's external client (made with the device).
		 * Each slot has its own descriptors and keeps what its work reads, reused once the context's timeline passes the slot's work.
		 */
		class Immediate
		{
		public:
			/** @brief One UAV per clear in an operation, since D3D12 reads a UAV clear's descriptor at execution. */
			static constexpr uint32_t kUavsPerSlot = 16;

			/** @brief A slot's descriptors. RTV and DSV are read at record time, so one each is enough. */
			struct Descriptors
			{
				rhi::DescriptorSlot rtv, dsv, uavShaderVisible, uavCpu;
			};

			/** @brief What a submission uses and orders against. */
			struct Work
			{
				std::span<const ::RenderGraph::ExternalWork::Access> accesses;  // graph resources, moved through the ledger
				std::span<NativeResource* const> untracked;  // records outside the ledgers; exempt images among them leave shader-read for the work
				std::span<NativeResource* const> used;       // every record the work uses, so a CPU access waits only for it
				std::span<const rhi::TimelinePoint> waits;
				std::span<const rhi::TimelinePoint> signals;
				bool bindHeaps = true;  // false for commands that start with nothing bound
			};

			bool Init(rhi::Device a_device)
			{
				const auto heapOf = [&](rhi::DescriptorHeapType a_type, uint32_t a_capacity, bool a_shaderVisible, const char* a_name, rhi::DescriptorHeapPtr& a_out) {
					return a_device.CreateDescriptorHeap(rhi::DescriptorHeapDesc{ a_type, a_capacity, a_shaderVisible, a_name }, a_out) == rhi::Result::Ok && a_out;
				};
				const auto heap = [&](rhi::DescriptorHeapType a_type, bool a_shaderVisible, const char* a_name, rhi::DescriptorHeapPtr& a_out) {
					return heapOf(a_type, kSlots, a_shaderVisible, a_name, a_out);
				};
				const bool ok = heap(rhi::DescriptorHeapType::RTV, false, "CS native immediate RTVs", rtvHeap) &&
				                heap(rhi::DescriptorHeapType::DSV, false, "CS native immediate DSVs", dsvHeap) &&
				                heapOf(rhi::DescriptorHeapType::CbvSrvUav, kSlots * kUavsPerSlot, true, "CS native immediate UAVs", uavHeap) &&
				                heapOf(rhi::DescriptorHeapType::CbvSrvUav, kSlots * kUavsPerSlot, false, "CS native immediate UAVs (CPU)", uavCpuHeap);
				return ok && a_device.CreateTimeline(timeline, 0, "CS native immediate context") == rhi::Result::Ok && timeline;
			}

			/**
			 * @brief Records and submits a_record through ORG's external client. Returns the work's value on the context's timeline, or 0
			 * only after the client's shutdown at the window's close.
			 */
			uint64_t Run(const std::string& a_label, const Work& a_work, const std::function<void(rhi::CommandList&, const Descriptors&)>& a_record,
				std::vector<std::shared_ptr<const void>> a_keep)
			{
				// Commit stages before taking this lock. Committing can run CS code that re-enters Run and would deadlock.
				::FrameAnchors::BeforeGpuWork("native context");
				// Drain pending epochs before the lock too, since a pass recorded there may use the context.
				RenderGraphRuntime::Get().DrainSubmissions(a_label.c_str());
				std::lock_guard guard(lock);
				const uint32_t index = AcquireSlotLocked();
				auto& slot = slots[index];
				const Descriptors descriptors = DescriptorsOf(index);
				// The client submits on this queue too. The lock keeps this context's signals in order.
				std::vector<rhi::TimelinePoint> signals(a_work.signals.begin(), a_work.signals.end());
				signals.push_back({ timeline->GetHandle(), value + 1 });
				const bool submitted = ::RenderGraph::ExternalWork::Submit(
					a_label, a_work.accesses,
					[&](rhi::CommandList& a_list) {
						// Memcheck: work that declares no accesses (initial contents, zeroing, transfers) is named as an upload by its label.
						if (const auto* memcheck = rhi::memcheck::Active(); memcheck && a_work.accesses.empty()) {
							auto annotation = std::make_shared<rhi::memcheck::ListAnnotation>();
							annotation->kind = rhi::memcheck::ListKind::Upload;
							annotation->label = a_label;
							memcheck->annotate(a_list, std::move(annotation));
						}
						BeginLabel(a_list, a_label);
						if (a_work.bindHeaps)
							BindHeaps(a_list);
						LeaveShaderRead(a_list, a_work.untracked, false);
						a_record(a_list, descriptors);
						LeaveShaderRead(a_list, a_work.untracked, true);
						EndLabel(a_list);
					},
					{}, signals, a_work.waits);
				if (!submitted)
					return 0;
				slot.value = ++value;
				slot.keep = std::move(a_keep);
				for (auto* used : a_work.used)
					if (used)
						used->lastUse.store(value, std::memory_order_release);
				if (!a_work.accesses.empty())
					::RenderGraph::RawAccess::Count(::RenderGraph::RawAccess::Kind::Routed);
				return value;
			}

			/** @brief Work that records its own barriers and touches no graph-tracked image. */
			uint64_t RunUntracked(const std::string& a_label, const std::function<void(rhi::CommandList&, const Descriptors&)>& a_record,
				std::vector<std::shared_ptr<const void>> a_keep, std::span<NativeResource* const> a_used)
			{
				Work work;
				work.untracked = a_used;
				work.used = a_used;
				return Run(a_label, work, a_record, std::move(a_keep));
			}

			bool Done(uint64_t a_value) { return !a_value || timeline->GetCompletedValue() >= a_value; }

			/**
			 * @brief Releases what finished work kept. A slot is reused only after kSlots more operations, and native mode runs few
			 * once a scene settles, so without this a slot would keep a replaced version alive until the next load or longer.
			 */
			void ReleaseDone()
			{
				std::lock_guard guard(lock);
				ReleaseDoneLocked();
			}

			bool Wait(uint64_t a_value) { return Done(a_value) || timeline->HostWait(a_value) == rhi::Result::Ok; }

		private:
			// Context operations and DCLF's commands share the slots, a few dozen a frame, so a reuse never waits on recent work.
			static constexpr uint32_t kSlots = 64;

			struct Slot
			{
				uint64_t value = 0;
				std::vector<std::shared_ptr<const void>> keep;
			};

			/** @brief Clears the keep list of every slot whose work the GPU finished. Call with the lock. */
			void ReleaseDoneLocked()
			{
				if (!timeline)
					return;
				const uint64_t completed = timeline->GetCompletedValue();
				std::vector<std::shared_ptr<const void>> done;
				for (auto& slot : slots)
					if (slot.value && slot.value <= completed && !slot.keep.empty()) {
						std::move(slot.keep.begin(), slot.keep.end(), std::back_inserter(done));
						slot.keep.clear();
					}
				// The kept objects' driver frees run on the runtime's deleter thread, off the render thread.
				if (!done.empty()) {
					if (auto* runtime = org::Runtime::Current())
						runtime->DestroyDetached(std::make_shared<std::vector<std::shared_ptr<const void>>>(std::move(done)), "native immediate");
				}
			}

			/** @brief The next slot once the GPU is done with it. Releases what its last work kept. Call with the lock. */
			uint32_t AcquireSlotLocked()
			{
				ReleaseDoneLocked();
				const uint32_t index = static_cast<uint32_t>(next++ % kSlots);
				auto& slot = slots[index];
				if (slot.value && timeline->GetCompletedValue() < slot.value)
					(void)timeline->HostWait(slot.value);
				slot.keep.clear();
				return index;
			}

			Descriptors DescriptorsOf(uint32_t a_index) const
			{
				Descriptors descriptors{};
				if (rtvHeap) {
					descriptors.rtv = { rtvHeap->GetHandle(), a_index };
					descriptors.dsv = { dsvHeap->GetHandle(), a_index };
					descriptors.uavShaderVisible = { uavHeap->GetHandle(), a_index * kUavsPerSlot };
					descriptors.uavCpu = { uavCpuHeap->GetHandle(), a_index * kUavsPerSlot };
				}
				return descriptors;
			}

			void BindHeaps(rhi::CommandList& a_list) const
			{
				if (uavHeap)
					a_list.SetDescriptorHeaps(uavHeap->GetHandle(), std::nullopt);
			}

			/** @brief Moves exempt images between shader-read and Common. Images still uploading are left alone. */
			static void LeaveShaderRead(rhi::CommandList& a_list, std::span<NativeResource* const> a_used, bool a_back)
			{
				std::array<rhi::TextureBarrier, 4> barriers{};
				uint32_t count = 0;
				for (auto* used : a_used) {
					if (!used || used->kind != NativeResource::Kind::Image || !used->resource || !used->restsShaderRead.load(std::memory_order_acquire) ||
						count == barriers.size())
						continue;
					auto& barrier = barriers[count++];
					barrier.texture = used->resource->GetHandle();
					barrier.range = { 0, used->shape.mips, 0, used->shape.layers, 0, 1 };
					barrier.beforeSync = barrier.afterSync = rhi::ResourceSyncState::All;
					barrier.beforeAccess = a_back ? rhi::ResourceAccessType::Common : rhi::ResourceAccessType::ShaderResource;
					barrier.afterAccess = a_back ? rhi::ResourceAccessType::ShaderResource : rhi::ResourceAccessType::Common;
					barrier.beforeLayout = a_back ? rhi::ResourceLayout::Common : rhi::ResourceLayout::ShaderResource;
					barrier.afterLayout = a_back ? rhi::ResourceLayout::ShaderResource : rhi::ResourceLayout::Common;
				}
				if (count)
					a_list.Barriers({ { barriers.data(), count }, {}, {} });
			}

			std::mutex lock;
			rhi::DescriptorHeapPtr rtvHeap, dsvHeap, uavHeap, uavCpuHeap;
			std::array<Slot, kSlots> slots;
			uint64_t next = 0;
			rhi::TimelinePtr timeline;
			uint64_t value = 0;
		};

		// Defined in NativeDeviceResources.cpp.
		void LogOnce(std::atomic<bool>& a_logged, std::string_view a_name, std::string_view a_why);
		DXGI_FORMAT ResolveTypeless(DXGI_FORMAT a_format, UINT a_bindFlags);
		uint32_t StencilTexelBytes(const Shape& a_shape);

		/** @brief A texture the engine or CS asks native for: its shape, contents and name. */
		struct TextureRequest : ::RenderGraph::TextureShape
		{
			const D3D11_SUBRESOURCE_DATA* data = nullptr;
			std::string name;
			// Graph-owned before RenderGraphRuntime::Initialize too. Only the back buffer asks: the ORG runtime exists from stage 3.
			bool beforeGraph = false;
		};

		void NoteRequest(NativeResource& a_record, const TextureRequest& a_request);

		/**
		 * @brief How a texture made without contents is zeroed. DXVK and D3D11 drivers zero new textures, so a texture read before its
		 * first write shows zeros, not leftover memory.
		 */
		enum class ZeroWay : uint8_t
		{
			Depth,      // a depth and stencil clear
			Color,      // a render target clear
			Unordered,  // a UAV clear
			Copy,       // copies from the zero buffer, for textures no view can clear (shader-only, block-compressed or 1D)
		};

		/** @brief What zeroing one texture records. The copies read the zero buffer from offset 0. */
		struct ZeroWork
		{
			ZeroWay way = ZeroWay::Copy;
			std::shared_ptr<NativeResource> source;  // the zero buffer, kept until the work is done
			std::vector<rhi::BufferTextureCopyFootprint> copies;
			uint64_t bytes = 0;  // what the texture holds, for the counts
		};

		/**
		 * @brief Records a_work on a texture that rests in Common with a_restAccess and a_restSync, and leaves it there. a_texture is the
		 * handle the work names (the ledger's for a tracked texture).
		 */
		void RecordZero(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, NativeResource& a_record, const rhi::Resource& a_texture,
			const ZeroWork& a_work, rhi::ResourceAccessType a_restAccess, rhi::ResourceSyncState a_restSync);

		/** @brief The swap chain's presentation. */
		struct PresentationState
		{
			std::uint64_t serial = 0;     // the request the swap chain was last made for. 0 is the swap chain made at startup
			std::uint32_t format = 0;     // the swap chain images' rhi::Format
			bool hdr10 = false;
			bool presentationLayer = false;
			bool vsync = false;  // with a presentation layer, the vsync the swap chain was made for. Its presents keep it
		};

		/** @brief NativeState's part: the device, its graphics queue, the immediate context and what is made with them. */
		struct NativeStateDevice
		{
			std::shared_ptr<rhi::DevicePtr> device;
			rhi::Queue graphics;
			Immediate immediate;
			// GenerateMips' compute programs for 2D and for arrays and cubes. Loaded once the graph is up.
			std::shared_ptr<const ComputeProgram> mips2D, mipsArray;
			// ORG's runtime, made with the device for the external client. RenderGraphRuntime::Initialize takes it (TakeOrgRuntime).
			std::shared_ptr<org::Runtime> orgRuntime;
		};

		/** @brief NativeState's part: the swap chain, the back buffer slot and the present's pacing. Most of it under presentLock. */
		struct NativeStatePresentation
		{
			static constexpr uint32_t kPresentSlots = 3;

			rhi::SwapchainPtr swapchain;
			HWND window = nullptr;
			// kFRAMEBUFFER's format, which is the swap chain images' own, so the present copies between equal formats.
			DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rhi::Format swapchainFormat = rhi::Format::R8G8B8A8_UNorm;
			// The format the game asked for when the surface had none like it and the swap chain took another (format holds that
			// one): the game's later ResizeBuffers name it again. DXGI_FORMAT_UNKNOWN when the swap chain has the format asked for.
			DXGI_FORMAT substitutedFormat = DXGI_FORMAT_UNKNOWN;
			// What the engine asked for last (ResizeBuffers). Render thread, under presentLock.
			uint32_t bufferCount = 2;
			uint32_t width = 0, height = 0;
			// The swap chain's own size and image count. The submission thread changes them after the presents queued before the
			// resize (ResizeSwapchain), under presentLock.
			uint32_t swapBufferCount = 2;
			uint32_t swapWidth = 0, swapHeight = 0;
			// The latest swap chain resize asked for. An older one still queued does nothing.
			std::atomic<uint64_t> resizesAsked = 0;
			uint32_t frameLatency = 2;
			// What GetBuffer answers: the startup version's handle, then kFRAMEBUFFER's field once the set adopted the slot.
			winrt::com_ptr<ID3D11Texture2D> backBuffer;

			// Each present slot's copy value on the present timeline. A slot is reused once the timeline passes it.
			std::array<uint64_t, kPresentSlots> slotValues{};
			rhi::TimelinePtr presentTimeline;
			uint64_t presentValue = 0;
			uint64_t presents = 0;
			bool resizeRequested = false;
			/**
			 * @brief kFRAMEBUFFER's slot, made with the swap chain. The present copies its current version. Native makes its versions
			 * until the engine target set adopts it at Engine::Setup (AdoptBackBufferSlot); the set makes them after that.
			 */
			std::shared_ptr<org::VersionedTexture> backBufferSlot;
			// Whether the set adopted the slot. GetBuffer then answers the set's field, and a resize makes no version here. Under presentLock.
			bool setAdopted = false;
			/** @brief What a present copies: the slot's current version when the present was asked for. */
			struct PresentSource
			{
				std::shared_ptr<org::Resource> graph;
				uint32_t width = 0, height = 0;
			};
			/**
			 * @brief The "native present copy" GPU range: a timestamp pair around each present's copy, resolved into a readback buffer
			 * and read when its slot comes round again. On while GpuTimingSource collects (CS_GPU_EVENT_TIMERS).
			 */
			struct PresentTimer
			{
				rhi::QueryPoolPtr pool;
				rhi::ResourcePtr readback;
				uint64_t stride = 8;
				double msPerTick = 0.0;
				std::array<bool, kPresentSlots> pending{};
			} presentTimer;
			std::atomic<bool> lost = false;
			std::mutex presentLock;
			// The presentation (NativePresenter::RequestConfig). Requests come from any thread, and NativePresenter counts them. The
			// submission thread replaces the swap chain under presentLock and publishes what it made under presentationLock, which
			// never waits on anything.
			std::mutex presentationLock;
			PresentationState adoptedPresentation{};
			std::function<void()> leaving;  // under presentationLock
			// With a presentation layer, the vsync the swap chain was made for. Submission thread, under presentLock.
			std::optional<bool> layerVsync;
			PresentationState framePresentation{};  // render owner
			// Whether the output took HDR10 when the swap chain was last made, for a presentation taken before it is replaced.
			std::atomic<bool> hdr10Supported = false;
			// The render thread queues a present only once the one before has finished.
			std::atomic<uint64_t> queuedPresents = 0, donePresents = 0;
			// Each queued present's copy value on the present timeline (0: it copied nothing), by its number in queuedPresents. The
			// render thread paces on them (QueuePresent), so the submission thread's present never waits for frame latency.
			static constexpr uint32_t kPacedPresents = 16;
			std::array<std::atomic<uint64_t>, kPacedPresents> pacedCopies{};
			// The queued present whose closure is in its own waits (the present waits, the swap chain slot, D3D12's frame latency), as
			// its number in queuedPresents plus one; 0 once it starts the copy or finished. The render thread frees queued driver
			// memory only meanwhile (FreeSlice::Window::PresentWait).
			std::atomic<uint64_t> waitingPresent = 0;
			// When each queued present's closure left its waits, in steady_clock nanoseconds, by its number in queuedPresents.
			std::array<std::atomic<int64_t>, kPacedPresents> leftWaitingNs{};
		};

		/** @brief NativeState's part: the validation switch and the D3D11 and DXGI handles the engine holds. */
		struct NativeStateHandles
		{
			// Each present drains BasicRHI's queued validation messages into the log.
			bool validation = false;

			winrt::com_ptr<IDXGIAdapter> adapter;
			ID3D11Device* deviceHandle = nullptr;  // the engine holds it for the process
			winrt::com_ptr<IDXGIDevice1> dxgiDevice;
		};

		/** @brief NativeState's part: what resource creation logs once, and the zero buffer with its counts. */
		struct NativeStateResources
		{
			std::atomic<bool> loggedCpuAccess = false, loggedFormat = false, loggedCreate = false, loggedUpload = false, loggedMultisample = false;

			// The zero buffer textures made without contents are copied from when no view can clear them (PrepareZero).
			std::mutex zeroLock;
			std::shared_ptr<NativeResource> zeroSource;
			struct ZeroCounts
			{
				std::atomic<uint64_t> textures{ 0 }, bytes{ 0 }, copies{ 0 };
				std::array<std::atomic<uint64_t>, 4> ways{};  // by ZeroWay
			} zeroCounts;
		};

		/** @brief NativeState's part: the queued presents' wall times (LogPresentStats). */
		struct NativeStatePresentStats
		{
			/** @brief Wall time of one kind of present step: count, total and worst, read and reset by LogPresentStats. */
			struct PresentStepStats
			{
				uint64_t count = 0;
				double totalMs = 0.0, maxMs = 0.0;
				void Add(std::chrono::steady_clock::duration a_duration)
				{
					const double ms = std::chrono::duration<double, std::milli>(a_duration).count();
					++count;
					totalMs += ms;
					maxMs = (std::max)(maxMs, ms);
				}
				std::string Take()
				{
					const auto text = fmt::format("{:.2f} ms (at most {:.2f})", count ? totalMs / static_cast<double>(count) : 0.0, maxMs);
					*this = {};
					return text;
				}
			};

			// Submission thread, under presentLock. The swap chain's Present call (frame generation's present runs inside it), the whole
			// queued present, and how long it waited in the submission thread's queue behind earlier work.
			PresentStepStats presentCallStats, presentTaskStats, presentLagStats;
		};

		/**
		 * @brief The native device. Its parts are bases, declared in the order their members had, so construction and destruction
		 * order stay as they were and members keep their names. Methods are defined in the file of their responsibility.
		 */
		struct NativeState : NativeStateDevice, NativeStatePresentation, NativeStateHandles, NativeStateResources, NativeStatePresentStats
		{
			rhi::Device Rhi() { return device->Get(); }

			/**
			 * @brief Makes a texture. Exempt ones rest in shader-read. Tracked ones become persistent ORG textures once the graph is up.
			 * Anything else is a BasicRHI image in Common.
			 */
			HRESULT MakeTexture(const TextureRequest& a_request, std::shared_ptr<NativeResource>& a_out);

			/**
			 * @brief Makes a tracked texture as a persistent, never-aliased ORG PixelBuffer. From then on its layout lives in the ledgers.
			 * False when ORG cannot make it as D3D11 asked, and the caller falls back to BasicRHI.
			 */
			bool MakeGraphOwned(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format, rhi::Format a_viewFormat, const rhi::FormatSupport& a_support,
				bool a_typelessDepth, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth, std::shared_ptr<NativeResource>& a_out);

			/** @brief Finishes MakeGraphOwned once the PixelBuffer has memory. Logs and returns false when a step fails. */
			bool FinishGraphOwned(const std::shared_ptr<NativeResource>& a_record, const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
				rhi::Format a_viewFormat, const rhi::FormatSupport& a_support, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth);

			/** @brief Fills the description importers read, in the layout the image rests in. */
			static bool FillImage(NativeResource& a_record, const rhi::Resource& a_resource, const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
				const rhi::FormatSupport& a_support, uint32_t mips, uint32_t layers, uint32_t depth, VkImageLayout a_resting);

			static Shape ShapeOf(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth);

			/** @brief A STAGING texture or DYNAMIC upload side, as a buffer with 512-byte subresource offsets and 256-byte rows. */
			HRESULT MakeStaging(const TextureRequest& a_request, bool a_upload, std::shared_ptr<NativeResource>& a_out);

			static void WriteSubresource(std::byte* a_base, const SubresourceLayout& a_entry, const Shape& a_shape, uint32_t a_mip, const D3D11_SUBRESOURCE_DATA& a_data);

			bool MakeBufferResource(NativeResource& a_record, uint64_t a_size, rhi::HeapType a_heap, bool a_unorderedAccess);

			/**
			 * @brief A small engine buffer made with contents, placed in ORG's allocator's blocks. The engine makes many small vertex and index buffers while cells and
			 * LOD blocks attach (tree LOD groups, grass), on the main thread and its job threads; a committed buffer was one device memory
			 * allocation each. The record's handle keeps the allocation alive and does not destroy the resource itself. ORG frees an
			 * allocation's range at once, so the handle's last reference parks it until the GPU finishes the work made up to the frame's
			 * end, as BasicRHI's deferred deletion does for a committed buffer. Otherwise a buffer made meanwhile could take the range while
			 * frames in flight still read it. False for a buffer it does not place, and when the allocator cannot place it (logged once);
			 * the caller then makes a committed buffer.
			 */
			bool MakePlacedBuffer(NativeResource& a_record, const rhi::ResourceDesc& a_desc);
			/** @brief A small exempt image made with contents, placed in ORG's allocator blocks instead of an allocation of its own. Vulkan only. */
			bool MakePlacedImage(NativeResource& a_record, const rhi::ResourceDesc& a_desc);

			/** @brief Fills a buffer record's handle and address. On D3D12 the VkBuffer field holds the ID3D12Resource. */
			static bool DescribeBuffer(NativeResource& a_record, const rhi::Resource& a_buffer);

			/** @brief Loads GenerateMips' programs once the graph's shader compiler is up. */
			void LoadMipPrograms();

			/** @brief GenerateMips' UAV scratch texture for a_image, resting in Common. Null when it cannot be made. */
			std::shared_ptr<NativeResource> MakeMipScratch(const NativeResource& a_image, rhi::Format a_format);

			/** @brief A short-lived device buffer for one copy, kept until that copy's work is done. */
			std::shared_ptr<NativeResource> MakeBounce(uint64_t a_size);

			/** @brief A short-lived upload buffer for one context operation, kept until its work is done. */
			std::shared_ptr<NativeResource> MakeUpload(uint64_t a_size);

			/** @brief One subresource of a new image's initial data, in D3D11's mip-then-slice order. */
			struct InitialCopy
			{
				uint32_t mip, slice;
				rhi::CopyableFootprint footprint;
			};

			/** @brief Stages a new image's initial data in a pooled upload buffer. Null without data. False when it cannot be staged. */
			bool StageInitialData(rhi::ResourceHandle a_texture, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers,
				uint32_t a_depth, std::shared_ptr<rhi::ResourcePtr>& a_upload, std::vector<InitialCopy>& a_copies, rhi::TextureSubresourceRange& a_all);

			/** @brief Records the first barrier from Undefined, the initial copies, and the move into a_layout. */
			static void RecordInitialize(rhi::CommandList& a_list, rhi::ResourceHandle a_texture, const rhi::TextureSubresourceRange& a_all,
				const rhi::ResourcePtr& a_upload, const std::vector<InitialCopy>& a_copies, rhi::ResourceLayout a_layout, rhi::ResourceAccessType a_access);

			/**
			 * @brief Writes a new image's initial data and moves it into Common. Waits for the GPU so the image is ready when the handle exists.
			 * Common is what graph executions return host-made and tracked textures to, and what the context's raw operations expect.
			 */
			bool Initialize(NativeResource& a_record, const rhi::Resource& a_texture, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips,
				uint32_t a_layers, uint32_t a_depth);

			/**
			 * @brief A tracked texture's first contents. With data they go through the graphs' upload service, which copies them ahead
			 * of the next work that can use the texture (the graphs' next submission, or the context's next operation on the render
			 * thread). Without data the external client moves it out of Undefined and the same submission zeroes it. No wait, since the
			 * ledger orders every later use.
			 */
			bool InitializeTracked(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth);

			/** @brief The zero buffer's size. A larger subresource is copied in bands of rows. */
			static constexpr uint64_t kZeroBytes = uint64_t{ 4 } << 20;

			/**
			 * @brief How a texture made without contents is zeroed, and the copies when no view can clear it. False when its footprints
			 * or the zero buffer cannot be had.
			 */
			bool PrepareZero(const NativeResource& a_record, rhi::ResourceHandle a_texture, ZeroWork& a_out);

			/** @brief The zero buffer, made on first use. Upload memory written with zeros once. */
			std::shared_ptr<NativeResource> ZeroSource();

			/** @brief Counts a zeroed texture. Logged at 64 textures and each doubling after, which a load reaches in a few lines. */
			void NoteZeroed(const ZeroWork& a_work);

			/** @brief InitializeTracked's contents, through the graphs' upload service. False, logged once, when it cannot take them. */
			bool UploadTracked(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth);

			/**
			 * @brief Uploads an exempt texture and leaves it in shader-read. No wait. Returns the timeline value it is ready at, or 0.
			 * ImmutableTextureOf waits for that value before handing the texture to a graph.
			 */
			uint64_t InitializeShaderRead(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers,
				uint32_t a_depth);

			/** @brief A buffer. Device-local without CPU access or contents, else in upload memory. */
			HRESULT MakeBuffer(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, std::shared_ptr<NativeResource>& a_out);

			/**
			 * @brief kFRAMEBUFFER's next version before the engine target set adopts the slot: InitD3D's GetBuffer and every frame up
			 * to Engine::Setup draw into it. A graph-owned texture from stage 3, so the present copies it through the ledger as it
			 * copies the set's versions. The first call makes the slot. Render thread, under presentLock after stage 3.
			 */
			bool MakeBackBuffer();

			/** @brief The present's timeline and timer. Its copies are recorded through the external client. */
			bool MakePresentObjects();

			/** @brief The present copy's timestamps, when the GPU timers collect. Without them the copy is untimed, which is logged. */
			void MakePresentTimer();

			/** @brief Starts a_slot's timed range on a_list. */
			void BeginPresentTimer(rhi::CommandList& a_list, uint32_t a_slot);

			/** @brief Ends a_slot's timed range on a_list and resolves it for EndPresentSlot. */
			void EndPresentTimer(rhi::CommandList& a_list, uint32_t a_slot);

			/** @brief After a_slot's last present finished on the GPU: hands its copy's time to GpuTimingSource. */
			void ReadPresentTimer(uint32_t a_slot);

			/** @brief CS_ORG_PRESENT_COPY_SKIP=1 (development builds): the present keeps its barriers and skips its copy, for timing. */
			static bool SkipPresentCopy();

			/** @brief The slot's current version as a present copies it. Empty when it has no readable description. Under presentLock. */
			PresentSource CurrentSource() const;

			/**
			 * @brief The engine target set adopted kFRAMEBUFFER's slot (its twin's first version joined it). GetBuffer answers the
			 * set's field from now on. Render thread, at Engine::Setup, before the first frame that draws into it.
			 */
			void AdoptBackBufferSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, winrt::com_ptr<ID3D11Texture2D> a_field);

			/**
			 * @brief Waits for every queued copy, so the swap chain images can change. The submission thread's, before it replaces or
			 * resizes the swap chain, and the window's close. A failed wait is a lost device: nothing more is shown.
			 */
			void WaitPresents();

			/** @brief A swap chain resize for the submission thread. */
			struct ResizeRequest
			{
				uint32_t count = 0, width = 0, height = 0;
				uint64_t serial = 0;
			};

			/**
			 * @brief The engine's ResizeBuffers. Render thread, under presentLock. Takes the engine's new size and, before the engine
			 * target set adopted the slot, makes kFRAMEBUFFER's next version. The swap chain itself is resized by the
			 * submission thread after the presents queued so far (QueueSwapchainResize with a_request), so nothing waits here.
			 * Until kFRAMEBUFFER's version at the new size is adopted, the present copies the smaller extent.
			 */
			HRESULT Resize(uint32_t a_count, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, ResizeRequest& a_request);

			/**
			 * @brief Render owner, outside presentLock. Queues a_request's swap chain resize on the submission thread, after the presents
			 * queued so far. A newer request supersedes it. Never waits.
			 */
			void QueueSwapchainResize(const ResizeRequest& a_request);

			/** @brief Submission thread, under presentLock. Resizes the swap chain once its images are free. A failure is fatal. */
			void ResizeSwapchain(uint32_t a_count, uint32_t a_width, uint32_t a_height);

			/**
			 * @brief Remakes the swap chain after Present reports a mode change or failure, at the window's client size. The thread that
			 * presents, under presentLock: the submission thread when presents are queued. The back buffer stays, since the engine draws
			 * through its views. A window resized before the engine's resize reached the render side (the render thread presents on) gives
			 * a Vulkan surface of the new size: images made at the old size would be the surface's, and the present copy would write past
			 * them. The engine's own resize follows and queues its size.
			 */
			void RecreateSwapchain();

			/**
			 * @brief Whether the window has a client area a swap chain can match. A minimized window has none, and a Vulkan surface
			 * then has a 0x0 extent no swap chain can be made at. Presents and swap chain resizes wait for it.
			 */
			bool WindowDrawable() const;

			/** @brief The queued present's closure left its own waits (waitingPresent): notes when, and clears waitingPresent. Submission thread. */
			void LeaveWaiting();
			/** @brief Publishes what the swap chain is now. Under presentLock. */
			void PublishPresentation(uint64_t a_serial, bool a_vsync);

			/**
			 * @brief The submission thread's replacement: waits for the presents, destroys the swap chain, runs a_tornDown, creates the
			 * new one. Under presentLock, so a loading screen's present on its own thread cannot use the swap chain in between.
			 */
			void ReplacePresentation(const FrameGen::PresentationConfig& a_config, uint64_t a_serial);

			/**
			 * @brief The engine's Present. A DXGI_PRESENT_TEST present does no work. The render owner queues the present on the
			 * submission thread. Two kinds run on the calling thread: presents before RenderGraphRuntime::Initialize, which made no
			 * submission thread yet, and presents of a thread that does not own rendering (a loading screen's), which cannot take the
			 * render owner's pacing counters. Every present copies the slot's current version through the external
			 * client.
			 */
			HRESULT Present(UINT a_syncInterval, UINT a_flags);

			/**
			 * @brief Gives the swap chain frameLatency + 1. The render thread paces queued presents at frameLatency itself (QueuePresent),
			 * so the swap chain's own wait never blocks them. A present on the calling thread paces one frame looser. Under presentLock or
			 * while making the swap chain.
			 */
			bool SetSwapchainLatency();

			/**
			 * @brief Queues the present on the submission thread after the frame's epochs. Render owner only.
			 * It queues only once the previous present finished, so the render thread runs at most one frame ahead.
			 */
			/**
			 * @brief Render owner: waits until the next queued present may go. The previous present must have finished, and the present
			 * frame latency + 1 back must have finished on the GPU (its copy is that frame's last work). The swap chain allows one frame
			 * more (SetSwapchainLatency), so its own wait on the submission thread never blocks the epochs queued behind a present.
			 * QueuePresent calls it; the native render thread calls it earlier too, before it takes Renderer::Lock for the frame's end.
			 * a_freeSlice (the render thread's call): queued driver frees run in the frame latency wait first (FreeSlice.h).
			 */
			void PaceQueuedPresent(bool a_freeSlice = false);

			HRESULT QueuePresent(UINT a_syncInterval);

			/**
			 * @brief Every ten seconds, the queued presents' wall times: what the submission thread spends per present, which no CPU
			 * time readout shows when the present blocks. Submission thread, under presentLock.
			 */
			void LogPresentStats();

			/** @brief The present under presentLock: copies a_source, a version of kFRAMEBUFFER's slot, into the swap chain image. */
			HRESULT PresentLocked(UINT a_syncInterval, const PresentSource& a_source);

			/**
			 * @brief The present's copy through ORG's external client, which moves the back buffer out of wherever the frame left it.
			 * The swap chain image is not the graph's, so its barriers are recorded here. A client that cannot submit is fatal.
			 */
			HRESULT PresentThroughLedger(org::Resource& a_backBuffer, std::shared_ptr<const void> a_keepAlive, uint32_t a_width, uint32_t a_height,
				uint32_t a_slot, rhi::ResourceHandle a_target, UINT a_syncInterval);

			/** @brief Runs the present after the copy was submitted. */
			HRESULT FinishPresent(const rhi::TimelinePoint& a_signal, UINT a_syncInterval);

			void FillDesc(DXGI_SWAP_CHAIN_DESC& a_out) const;
		};

		// Defined in NativeDevice.cpp. Set once stage 3 made the device, never cleared.
		extern NativeState* g_device;

		/**
		 * @brief The records WrapGraphTexture made. A frame placement gives their textures new images with no journal entry, so they
		 * are checked every frame. Expired entries are dropped as they are found.
		 */
		struct GraphTextureRecords
		{
			std::mutex lock;
			std::vector<std::weak_ptr<NativeResource>> records;
		};

		// Defined in NativeDeviceResources.cpp.
		GraphTextureRecords& GraphTextures();
		bool FollowMovedImage(NativeResource& a_record, std::vector<std::pair<std::uint64_t, std::uint64_t>>* a_rekeys = nullptr);

		// The services the native handles call. Defined in NativeDeviceResources.cpp.
		HRESULT CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out);
		HRESULT CreateTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out);
		HRESULT CreateTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture3D** a_out);
		HRESULT CreateBuffer(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Buffer** a_out);
		void NameResource(const void* a_owner, const std::string& a_name);

		// Defined in NativeDeviceContext.cpp.
		HRESULT CheckFormatSupport(DXGI_FORMAT a_format, UINT* a_support);
		HRESULT CheckFeatureSupport(D3D11_FEATURE a_feature, void* a_data, UINT a_size);
		std::shared_ptr<NativeResource> Resolve(const void* a_object);
		HRESULT ContextMap(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out);
		void ContextUnmap(ID3D11Resource* a_resource, UINT a_subresource);
		void ContextUpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch);
		void ContextCopySubresourceRegion(ID3D11Resource* a_destination, UINT a_destinationSub, UINT a_x, UINT a_y, UINT a_z, ID3D11Resource* a_source,
			UINT a_sourceSub, const D3D11_BOX* a_box);
		void ContextCopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source);
		void ContextGenerateMips(ID3D11ShaderResourceView* a_view);
		void ContextClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4]);
		void ContextClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* a_view, const UINT a_values[4]);
		void ContextClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4]);
		void ContextClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil);
		void ContextEnd(ID3D11Asynchronous*);
		HRESULT ContextGetData(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT);
		HRESULT ContextQueryInterface(REFIID a_riid, void** a_out);

		// Defined in NativeDevicePresent.cpp.
		DXGI_FORMAT BackBufferFormat(DXGI_FORMAT a_format);
		HRESULT SwapChainPresent(UINT a_syncInterval, UINT a_flags);
		HRESULT SwapChainGetBuffer(UINT a_buffer, REFIID a_riid, void** a_out);
		void RunPresentationLeaving();
		HRESULT SwapChainResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT);
		HRESULT SwapChainGetDesc(DXGI_SWAP_CHAIN_DESC* a_out);
		HRESULT SwapChainGetContainingOutput(IDXGIOutput** a_out);
	}

	using namespace detail;
}
