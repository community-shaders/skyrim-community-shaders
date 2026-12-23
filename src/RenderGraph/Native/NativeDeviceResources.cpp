// The native device's resources: NativeResource records and their registry, textures (exempt, tracked as ORG textures, or
// host-made), staging textures, buffers and their first contents, and following graph-owned textures to new images.

#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "Vram/OwnImages.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>

#include <map>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		// ---- Native resources ------------------------------------------------------------------------------------------------

		void* D3D12ResourceOf(const rhi::Resource& a_resource)
		{
			rhi::D3D12ResourceInfo info{};
			return rhi::QueryNativeResource(a_resource, rhi::RHI_IID_D3D12_RESOURCE, &info, sizeof(info)) ? info.resource : nullptr;
		}

		/** @brief A D3D12 buffer's resource and where the buffer starts in it: a small buffer may be a range of a shared resource. */
		void* D3D12BufferRangeOf(const rhi::Resource& a_buffer, uint64_t& a_offset)
		{
			rhi::D3D12BufferRangeInfo info{};
			a_offset = 0;
			if (!rhi::QueryNativeResource(a_buffer, rhi::RHI_IID_D3D12_BUFFER_RANGE, &info, sizeof(info)))
				return nullptr;
			a_offset = info.offset;
			return info.resource;
		}

		/** @brief A D3D12 buffer's GPU virtual address. 0 for a texture or off D3D12. */
		uint64_t D3D12AddressOf(void* a_resource)
		{
#if defined(CS_ORG_HAS_D3D12)
			if (!a_resource)
				return 0;
			auto* resource = static_cast<ID3D12Resource*>(a_resource);
			return resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? resource->GetGPUVirtualAddress() : 0;
#else
			(void)a_resource;
			return 0;
#endif
		}

		uint64_t NextSerial()
		{
			static std::atomic<uint64_t> next{ 0 };
			return ++next;
		}

		/** @brief The native image of a BasicRHI texture as the record keeps it: the VkImage, or on D3D12 the ID3D12Resource. Null on failure. */
		VkImage NativeImageOf(const rhi::Resource& a_resource)
		{
			if (OnD3D12())
				return reinterpret_cast<VkImage>(D3D12ResourceOf(a_resource));
			rhi::VulkanResourceInfo info{};
			if (!rhi::vulkan::get_resource_info(a_resource, info) || !info.resource)
				return VK_NULL_HANDLE;
			return rhi::vulkan::from_native_void<VkImage>(info.resource);
		}

		/** @brief A typeless depth format's depth SRV format; any other format as it is. */
		DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT a_format)
		{
			const auto srv = ::RenderGraph::DxgiFormats::DepthFormatsOf(a_format).srv;
			return srv != DXGI_FORMAT_UNKNOWN ? srv : a_format;
		}

		/** @brief Logs a refused texture with its reason. Only the first 32 are logged. */
		void LogRefused(const TextureRequest& a_request, std::string_view a_why);

		/** @brief A BasicRHI swizzle, in D3D12's 3-bit-per-channel encoding, as Vulkan components. */
		VkComponentMapping ComponentsOf(rhi::ComponentMapping a_mapping)
		{
			if (!a_mapping)
				return { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
			const auto channel = [&](uint32_t a_index) {
				switch ((a_mapping >> (a_index * 3)) & 7u) {
				case 0:
					return VK_COMPONENT_SWIZZLE_R;
				case 1:
					return VK_COMPONENT_SWIZZLE_G;
				case 2:
					return VK_COMPONENT_SWIZZLE_B;
				case 3:
					return VK_COMPONENT_SWIZZLE_A;
				case 4:
					return VK_COMPONENT_SWIZZLE_ZERO;
				default:
					return VK_COMPONENT_SWIZZLE_ONE;
				}
			};
			return { channel(0), channel(1), channel(2), channel(3) };
		}

		/**
		 * @brief Whether a texture is exempt from tracking. It must be shader-only, made with contents, and without CPU access.
		 * Only one such texture is written later, the loading screen's, which NoteWrite promotes.
		 */
		bool IsExemptRequest(const TextureRequest& a_request)
		{
			return (a_request.bindFlags & ~UINT(D3D11_BIND_SHADER_RESOURCE)) == 0 && (a_request.bindFlags & D3D11_BIND_SHADER_RESOURCE) &&
			       a_request.usage != D3D11_USAGE_DYNAMIC && a_request.usage != D3D11_USAGE_STAGING && !a_request.cpuAccess && a_request.samples <= 1 &&
			       a_request.data && a_request.data->pSysMem;
		}

		/** @brief Logs once per reason why a tracked texture stays host-made. */
		void LogHostMade(std::string_view a_why, std::string_view a_name)
		{
			static std::mutex lock;
			static std::unordered_set<std::string> logged;
			std::lock_guard guard(lock);
			if (logged.emplace(a_why).second)
				logger::info("[ORG native] {}: kept host-made, not graph-owned: {} (logged once per reason)", a_name, a_why);
		}

		void LogRefused(const TextureRequest& a_request, std::string_view a_why)
		{
			static std::atomic<uint32_t> logged{ 0 };
			const uint32_t count = logged.fetch_add(1, std::memory_order_relaxed);
			if (count >= 32) {
				if (count == 32)
					logger::error("[ORG native] more textures were refused; only the first 32 are logged");
				return;
			}
			logger::error("[ORG native] {} refused: {}. Request: dimension {}, {}x{}, depth or array {}, mips {}, samples {}, DXGI format {}, usage {}, bind {:#x}, "
						  "CPU access {:#x}, misc {:#x}{}",
				a_request.name, a_why, static_cast<int>(a_request.dimension), a_request.width, a_request.height, a_request.depthOrArraySize, a_request.mips,
				a_request.samples, static_cast<int>(a_request.format), static_cast<int>(a_request.usage), a_request.bindFlags, a_request.cpuAccess,
				a_request.miscFlags, a_request.data ? ", with data" : "");
		}

		// ---- The services the native handles call ----------------------------------------------------------------------------

		template <class Desc, class Out>
		HRESULT MakeTextureHandle(const TextureRequest& a_request, const Desc& a_desc, Out** a_out,
			winrt::com_ptr<Out> (*a_factory)(const Desc&, Tripwire::Options, Out*))
		{
			*a_out = nullptr;
			std::shared_ptr<NativeResource> record;
			if (const HRESULT hr = g_device->MakeTexture(a_request, record); FAILED(hr))
				return hr;
			// D3D11 reports the mips made, not 0, and ImageSpace checks a mip target's mip against it.
			Desc desc = a_desc;
			desc.MipLevels = record->shape.mips;
			Tripwire::Options options;
			options.name = a_request.name;
			options.owner = std::move(record);
			*a_out = a_factory(desc, std::move(options), nullptr).detach();
			return S_OK;
		}

	/**
	 * @brief Upload memory for new textures' initial data, kept mapped and reused. Streaming stages one texture after another, and a
	 * buffer made for each would be a driver allocation and its drop a driver free, which take the driver's locks for long enough to
	 * stall the render thread's recording.
	 *
	 * Segments: 64 MB upload buffers, each handing out ranges first fit. A request takes a range of a segment that has room, else a
	 * new segment. A range comes back when its last holder drops it (after the GPU copy). An emptied segment stays while it is the only
	 * empty one; a second empty one is freed. Requests over half a segment get a buffer of their own, sizes rounded up to a power of
	 * two, idle buffers kept up to a budget.
	 */
	class TextureUploadPool
	{
	public:
		static TextureUploadPool& Get()
		{
			// Never destroyed: the native device is not either, and buffers returned after exit would find a dead pool.
			static auto* pool = new TextureUploadPool();
			return *pool;
		}

		/**
		 * @brief Mapped upload memory for a_bytes at a_offset in the returned buffer; a_mapped is the buffer's first byte. It comes
		 * back here when the last holder drops it. Any thread.
		 */
		std::shared_ptr<rhi::ResourcePtr> Take(rhi::Device a_device, uint64_t a_bytes, std::byte*& a_mapped, uint64_t& a_offset)
		{
			a_mapped = nullptr;
			a_offset = 0;
			if (a_bytes <= kSegmentBytes / 2)
				return TakeRange(a_device, a_bytes, a_mapped, a_offset);
			return TakeBuffer(a_device, a_bytes, a_mapped);
		}

	private:
		// ---- Segments ----

		static constexpr uint64_t kSegmentBytes = 64ull << 20;
		// D3D12's placement alignment for texture data, which every backend accepts.
		static constexpr uint64_t kRangeAlignment = 512;

		struct Segment
		{
			rhi::ResourcePtr buffer;
			std::byte* mapped = nullptr;
			std::map<uint64_t, uint64_t> free;  // offset -> bytes, neighbours merged
			uint64_t used = 0;                  // bytes in ranges handed out
			uint64_t number = 0;
		};

		static bool MakeBuffer(rhi::Device a_device, uint64_t a_bytes, const char* a_name, rhi::ResourcePtr& a_buffer, std::byte*& a_mapped)
		{
			rhi::ResourceDesc desc{};
			desc.contentLifetime = rhi::ContentLifetime::Transient;
			desc.type = rhi::ResourceType::Buffer;
			desc.heapType = rhi::HeapType::Upload;
			desc.resourceFlags = rhi::RF_None;
			desc.debugName = a_name;
			desc.buffer.sizeBytes = a_bytes;
			if (a_device.CreateCommittedResource(desc, a_buffer) != rhi::Result::Ok || !a_buffer)
				return false;
			void* mapped = nullptr;
			a_buffer->Map(&mapped);
			a_mapped = static_cast<std::byte*>(mapped);
			return a_mapped != nullptr;
		}

		/** @brief A range of a_bytes in a_segment, first fit. False when none is free. Under mutex. */
		static bool AllocateLocked(Segment& a_segment, uint64_t a_bytes, uint64_t& a_offset)
		{
			for (auto it = a_segment.free.begin(); it != a_segment.free.end(); ++it) {
				if (it->second < a_bytes)
					continue;
				a_offset = it->first;
				const uint64_t rest = it->second - a_bytes;
				a_segment.free.erase(it);
				if (rest)
					a_segment.free.emplace(a_offset + a_bytes, rest);
				a_segment.used += a_bytes;
				return true;
			}
			return false;
		}

		/** @brief Gives a range back, merged with its free neighbours. Under mutex. */
		static void FreeLocked(Segment& a_segment, uint64_t a_offset, uint64_t a_bytes)
		{
			a_segment.used -= a_bytes;
			auto next = a_segment.free.lower_bound(a_offset);
			if (next != a_segment.free.end() && a_offset + a_bytes == next->first) {
				a_bytes += next->second;
				next = a_segment.free.erase(next);
			}
			if (next != a_segment.free.begin()) {
				const auto previous = std::prev(next);
				if (previous->first + previous->second == a_offset) {
					previous->second += a_bytes;
					return;
				}
			}
			a_segment.free.emplace(a_offset, a_bytes);
		}

		std::shared_ptr<rhi::ResourcePtr> Lease(Segment* a_segment, uint64_t a_offset, uint64_t a_bytes, std::byte*& a_mapped, uint64_t& a_at)
		{
			a_mapped = a_segment->mapped;
			a_at = a_offset;
			return std::shared_ptr<rhi::ResourcePtr>(&a_segment->buffer, [this, a_segment, a_offset, a_bytes](rhi::ResourcePtr*) { GiveRange(a_segment, a_offset, a_bytes); });
		}

		std::shared_ptr<rhi::ResourcePtr> TakeRange(rhi::Device a_device, uint64_t a_bytes, std::byte*& a_mapped, uint64_t& a_offset)
		{
			const uint64_t bytes = (std::max)((a_bytes + kRangeAlignment - 1) & ~(kRangeAlignment - 1), kRangeAlignment);
			{
				std::scoped_lock lock(mutex);
				// Newest first: an older segment is more likely to empty and go.
				for (auto it = segments.rbegin(); it != segments.rend(); ++it) {
					uint64_t offset = 0;
					if (AllocateLocked(**it, bytes, offset))
						return Lease(it->get(), offset, bytes, a_mapped, a_offset);
				}
			}
			// A new segment: the driver allocation runs without the pool's lock, so other loader threads' takes don't wait for it.
			auto segment = std::make_unique<Segment>();
			segment->number = made.fetch_add(1, std::memory_order_relaxed);
			if (!MakeBuffer(a_device, kSegmentBytes, "CS native texture upload segment", segment->buffer, segment->mapped))
				return nullptr;
			segment->free.emplace(0, kSegmentBytes);
			std::scoped_lock lock(mutex);
			uint64_t offset = 0;
			AllocateLocked(*segment, bytes, offset);
			Segment* raw = segment.get();
			segments.push_back(std::move(segment));
			if (segments.size() > peakSegments) {
				peakSegments = segments.size();
				logger::info("[ORG native] texture upload segments: {} ({} MB)", peakSegments, peakSegments * (kSegmentBytes >> 20));
			}
			return Lease(raw, offset, bytes, a_mapped, a_offset);
		}

		void GiveRange(Segment* a_segment, uint64_t a_offset, uint64_t a_bytes)
		{
			std::unique_ptr<Segment> dropped;  // freed after the lock
			{
				std::scoped_lock lock(mutex);
				FreeLocked(*a_segment, a_offset, a_bytes);
				if (a_segment->used != 0)
					return;
				// At most one empty segment stays: the next burst takes it at once.
				const auto empties = std::ranges::count_if(segments, [](const auto& a_other) { return a_other->used == 0; });
				if (empties <= 1)
					return;
				const auto it = std::ranges::find_if(segments, [&](const auto& a_other) { return a_other.get() == a_segment; });
				if (it == segments.end())
					return;
				dropped = std::move(*it);
				segments.erase(it);
			}
		}

		// ---- One buffer per request over half a segment ----

		std::shared_ptr<rhi::ResourcePtr> TakeBuffer(rhi::Device a_device, uint64_t a_bytes, std::byte*& a_mapped)
		{
			const uint32_t size = SizeClass(a_bytes);
			Entry* entry = nullptr;
			if (size < kClasses) {
				std::scoped_lock lock(mutex);
				if (!idle[size].empty()) {
					entry = idle[size].back();
					idle[size].pop_back();
					idleBytes -= entry->bytes;
				}
			}
			if (!entry) {
				const uint64_t bytes = size < kClasses ? (kSmallest << size) : a_bytes;
				auto made = std::make_unique<Entry>();
				if (!MakeBuffer(a_device, bytes, "CS native texture upload", made->buffer, made->mapped))
					return nullptr;
				made->bytes = bytes;
				made->size = size;
				entry = made.release();
			}
			a_mapped = entry->mapped;
			return std::shared_ptr<rhi::ResourcePtr>(&entry->buffer, [this, entry](rhi::ResourcePtr*) { Give(entry); });
		}

		static constexpr uint64_t kSmallest = 64ull << 10;
		static constexpr uint32_t kClasses = 10;  // 64 KB to 32 MB; larger buffers are made and freed each time
		static constexpr uint64_t kIdleBudget = 64ull << 20;

		struct Entry
		{
			rhi::ResourcePtr buffer;
			std::byte* mapped = nullptr;
			uint64_t bytes = 0;
			uint32_t size = kClasses;
		};

		static uint32_t SizeClass(uint64_t a_bytes)
		{
			uint32_t size = 0;
			while (size < kClasses && (kSmallest << size) < a_bytes)
				++size;
			return size;
		}

		void Give(Entry* a_entry)
		{
			{
				std::scoped_lock lock(mutex);
				if (a_entry->size < kClasses && idleBytes + a_entry->bytes <= kIdleBudget) {
					idle[a_entry->size].push_back(a_entry);
					idleBytes += a_entry->bytes;
					return;
				}
			}
			delete a_entry;
		}

		std::mutex mutex;
		std::vector<std::unique_ptr<Segment>> segments;  // oldest first
		std::size_t peakSegments = 0;
		std::atomic<uint64_t> made{ 0 };
		std::array<std::vector<Entry*>, kClasses> idle;
		uint64_t idleBytes = 0;
	};
	}

	namespace detail
	{
		/**
		 * @brief Upload buffers for context writes (UpdateSubresource), as records, kept and reused like TextureUploadPool's: each
		 * new one is a driver allocation and each drop a driver free. Sizes round up to a power of two; idle ones past a budget are
		 * freed. A record's size is the size asked for; its buffer may be larger.
		 */
		class UploadRecordPool
		{
		public:
			static UploadRecordPool& Get()
			{
				// Never destroyed, as TextureUploadPool.
				static auto* pool = new UploadRecordPool();
				return *pool;
			}

			/** @brief A record of at least a_bytes; a_make(record, capacity) makes a new one's buffer. Any thread. */
			template <class Make>
			std::shared_ptr<NativeResource> Take(uint64_t a_bytes, Make&& a_make)
			{
				const uint32_t size = SizeClass(a_bytes);
				NativeResource* record = nullptr;
				if (size < kClasses) {
					std::scoped_lock lock(mutex);
					if (!idle[size].empty()) {
						record = idle[size].back();
						idle[size].pop_back();
						idleBytes -= kSmallest << size;
					}
				}
				if (!record) {
					auto made = std::make_unique<NativeResource>();
					if (!a_make(*made, size < kClasses ? (kSmallest << size) : a_bytes))
						return nullptr;
					record = made.release();
				}
				record->size = a_bytes;
				return std::shared_ptr<NativeResource>(record, [this, size](NativeResource* a_record) { Give(a_record, size); });
			}

		private:
			static constexpr uint64_t kSmallest = 4ull << 10;
			static constexpr uint32_t kClasses = 14;  // 4 KB to 32 MB; larger records are made and freed each time
			static constexpr uint64_t kIdleBudget = 32ull << 20;

			static uint32_t SizeClass(uint64_t a_bytes)
			{
				uint32_t size = 0;
				while (size < kClasses && (kSmallest << size) < a_bytes)
					++size;
				return size;
			}

			void Give(NativeResource* a_record, uint32_t a_size)
			{
				if (a_size < kClasses) {
					std::scoped_lock lock(mutex);
					if (idleBytes + (kSmallest << a_size) <= kIdleBudget) {
						idle[a_size].push_back(a_record);
						idleBytes += kSmallest << a_size;
						return;
					}
				}
				delete a_record;
			}

			std::mutex mutex;
			std::array<std::vector<NativeResource*>, kClasses> idle;
			uint64_t idleBytes = 0;
		};

		rhi::ResourcePtr NativeResource::Rebind(rhi::ResourcePtr a_next, const DxvkOrgInteropImageInfo& a_image)
		{
			std::lock_guard guard(graphLock);
			image = a_image;
			return std::exchange(resource, std::move(a_next));
		}

		Registry& GetRegistry()
		{
			static Registry registry;
			return registry;
		}

		NativeResource::NativeResource() :
			serial(NextSerial())
		{
			auto& registry = GetRegistry();
			std::lock_guard guard(registry.lock);
			registry.live.insert(this);
		}

		NativeResource::~NativeResource()
		{
			// The exempt import does not own the image, so no lookup may find either graph resource after this record goes.
			::RenderGraph::ImageRegistry::Retire(exemptResource.get());
			if (ownership == Ownership::Tracked)
				::RenderGraph::ImageRegistry::Retire(graphOwned.get());
			auto& registry = GetRegistry();
			std::lock_guard guard(registry.lock);
			registry.live.erase(this);
		}

		/** @brief Registers a tracked texture's ORG texture as its image's graph resource. An exempt one registers on its first lookup (ImmutableTextureOf). */
		void NoteOwnedImage(NativeResource& a_record)
		{
			if (a_record.ownership != NativeResource::Ownership::Tracked || !a_record.graphOwned)
				return;
			::RenderGraph::ImageRegistry::Register(reinterpret_cast<std::uint64_t>(a_record.image.image),
				{ a_record.graphOwned, nullptr, nullptr, "native", fmt::format("cs.native.texture.{}", a_record.serial), ::RenderGraph::ImageRegistry::Kind::Owned });
		}

		void LogOnce(std::atomic<bool>& a_logged, std::string_view a_name, std::string_view a_why)
		{
			if (!a_logged.exchange(true, std::memory_order_relaxed))
				logger::error("[ORG native] {}: {}; resources like it are not made (logged once)", a_name, a_why);
		}

		/** @brief The format a typeless texture is made in. Depth if a depth-stencil binding implies it, else UNORM. */
		DXGI_FORMAT ResolveTypeless(DXGI_FORMAT a_format, UINT a_bindFlags)
		{
			const bool depth = (a_bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
			switch (a_format) {
			case DXGI_FORMAT_R24G8_TYPELESS:
				return DXGI_FORMAT_D24_UNORM_S8_UINT;
			case DXGI_FORMAT_R32G8X24_TYPELESS:
				return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
			case DXGI_FORMAT_R32_TYPELESS:
				return depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
			case DXGI_FORMAT_R16_TYPELESS:
				return depth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_R16_UNORM;
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			case DXGI_FORMAT_R32G32B32A32_TYPELESS:
				return DXGI_FORMAT_R32G32B32A32_FLOAT;
			case DXGI_FORMAT_R16G16_TYPELESS:
				return DXGI_FORMAT_R16G16_FLOAT;
			case DXGI_FORMAT_R32G32_TYPELESS:
				return DXGI_FORMAT_R32G32_FLOAT;
			case DXGI_FORMAT_R8_TYPELESS:
				return DXGI_FORMAT_R8_UNORM;
			case DXGI_FORMAT_R8G8_TYPELESS:
				return DXGI_FORMAT_R8G8_UNORM;
			case DXGI_FORMAT_BC1_TYPELESS:
				return DXGI_FORMAT_BC1_UNORM;
			case DXGI_FORMAT_BC2_TYPELESS:
				return DXGI_FORMAT_BC2_UNORM;
			case DXGI_FORMAT_BC3_TYPELESS:
				return DXGI_FORMAT_BC3_UNORM;
			case DXGI_FORMAT_BC7_TYPELESS:
				return DXGI_FORMAT_BC7_UNORM;
			default:
				return a_format;
			}
		}

		/** @brief D3D11 depth-stencil texel size. 4 for D24S8, 8 for D32S8X24, 0 without stencil. */
		uint32_t StencilTexelBytes(const Shape& a_shape)
		{
			return (a_shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? a_shape.blockBytes : 0u;
		}

		void NoteRequest(NativeResource& a_record, const TextureRequest& a_request)
		{
			a_record.bindFlags = a_request.bindFlags;
			a_record.d3dUsage = a_request.usage;
			a_record.dimension = a_request.dimension;
			a_record.initialData = a_request.data && a_request.data->pSysMem;
		}

		HRESULT NativeState::MakeTexture(const TextureRequest& a_request, std::shared_ptr<NativeResource>& a_out)
		{
			if (a_request.usage == D3D11_USAGE_STAGING)
				return MakeStaging(a_request, false, a_out);
			if (a_request.samples > 1) {
				LogOnce(loggedMultisample, a_request.name, "native multisampled textures are not built");
				return E_NOTIMPL;
			}
			const DXGI_FORMAT dxgiFormat = ResolveTypeless(a_request.format, a_request.bindFlags);
			// D3D12 keeps typeless depth typeless as D3D11 does, since a typed D24 or D32 resource cannot have an SRV there.
			// Vulkan resolves it to the depth format because its views can reinterpret the aspect.
			const bool typelessDepth = OnD3D12() && (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) && dxgiFormat != a_request.format;
			const rhi::Format format = rhi::helpers::ToRHI(typelessDepth ? a_request.format : dxgiFormat);
			const rhi::Format viewFormat = rhi::helpers::ToRHI(dxgiFormat);
			rhi::FormatSupport support{};
			std::string refused;
			if (typelessDepth) {
				rhi::FormatSupport depthSupport{}, srvSupport{};
				const rhi::Format srvFormat = rhi::helpers::ToRHI(DepthSrvFormat(a_request.format));
				if (format == rhi::Format::Unknown || viewFormat == rhi::Format::Unknown || Rhi().QueryFormatSupport(viewFormat, depthSupport) != rhi::Result::Ok ||
					!(depthSupport.usage & rhi::FU_DepthStencil))
					refused = fmt::format("its depth format {} cannot be a depth-stencil view", static_cast<int>(dxgiFormat));
				else if ((a_request.bindFlags & D3D11_BIND_SHADER_RESOURCE) &&
						 (srvFormat == rhi::Format::Unknown || Rhi().QueryFormatSupport(srvFormat, srvSupport) != rhi::Result::Ok || !(srvSupport.usage & rhi::FU_ShaderResource)))
					refused = fmt::format("its shader resource format {} cannot be read", static_cast<int>(DepthSrvFormat(a_request.format)));
				support = srvSupport;
			} else {
				uint32_t needed = 0;
				if (!(a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) || (a_request.bindFlags & D3D11_BIND_SHADER_RESOURCE))
					needed |= rhi::FU_ShaderResource;
				if (a_request.bindFlags & D3D11_BIND_UNORDERED_ACCESS)
					needed |= rhi::FU_UnorderedAccess;
				// D3D12 checks every binding, as its resource creation does.
				if (OnD3D12() && (a_request.bindFlags & D3D11_BIND_RENDER_TARGET))
					needed |= rhi::FU_RenderTarget;
				if (OnD3D12() && (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL))
					needed |= rhi::FU_DepthStencil;
				if (format == rhi::Format::Unknown)
					refused = fmt::format("DXGI format {} has no BasicRHI format", static_cast<int>(dxgiFormat));
				else if (Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok || (support.usage & needed) != needed)
					refused = fmt::format("the device's support for DXGI format {} is {:#x}, and the bind flags need {:#x} (1 shader resource, 2 render target, "
										  "4 depth-stencil, 8 unordered access)",
						static_cast<int>(dxgiFormat), support.usage, needed);
			}
			if (!refused.empty()) {
				LogRefused(a_request, refused);
				return E_INVALIDARG;
			}

			const uint32_t depth = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? a_request.depthOrArraySize : 1;
			const uint32_t layers = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? 1 : a_request.depthOrArraySize;
			const uint32_t mips = a_request.MipCount();
			const bool exempt = IsExemptRequest(a_request);
			if (!exempt) {
				std::shared_ptr<NativeResource> owned;
				if (MakeGraphOwned(a_request, dxgiFormat, format, viewFormat, support, typelessDepth, mips, layers, depth, owned)) {
					a_out = std::move(owned);
					return S_OK;
				}
			}

			const auto desc = ::RenderGraph::ImageDescOf(rhi::ContentLifetime::Persistent, a_request, format, a_request.name.c_str());

			auto record = std::make_shared<NativeResource>();
			record->name = a_request.name;
			NoteRequest(*record, a_request);
			if (!(exempt && a_request.data && MakePlacedImage(*record, desc)) &&
				(Rhi().CreateCommittedResource(desc, record->resource) != rhi::Result::Ok || !record->resource)) {
				LogRefused(a_request, fmt::format("BasicRHI could not create the image (resource format {}, flags {:#x})", static_cast<int>(format),
											  static_cast<uint32_t>(desc.resourceFlags)));
				return E_OUTOFMEMORY;
			}

			// An exempt image rests in shader-read and any other in Common.
			if (!FillImage(*record, record->resource.Get(), a_request, dxgiFormat, format, support, mips, layers, depth,
					exempt ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL)) {
				LogRefused(a_request, "BasicRHI did not describe the image it made");
				return E_FAIL;
			}
			record->shape.viewFormat = viewFormat;
			rhi::ResourceAllocationInfo allocation{};
			Rhi().GetResourceAllocationInfo(&desc, 1, &allocation);
			record->committedBytes.store(allocation.sizeInBytes, std::memory_order_release);

			if (exempt) {
				record->readyValue = InitializeShaderRead(*record, a_request, format, mips, layers, depth);
				if (!record->readyValue) {
					LogOnce(loggedUpload, a_request.name, "its contents could not be transferred");
					return E_FAIL;
				}
				record->ownership = NativeResource::Ownership::Exempt;
				record->restsShaderRead.store(true, std::memory_order_release);
				a_out = std::move(record);
				return S_OK;
			}
			if (!Initialize(*record, record->resource.Get(), a_request, format, mips, layers, depth)) {
				LogOnce(loggedUpload, a_request.name, "its initial layout or contents could not be written");
				return E_FAIL;
			}
			if (a_request.usage == D3D11_USAGE_DYNAMIC) {
				TextureRequest cpu = a_request;
				cpu.data = nullptr;
				cpu.name = a_request.name + " (upload)";
				if (const HRESULT hr = MakeStaging(cpu, true, record->upload); FAILED(hr))
					return hr;
			}
			a_out = std::move(record);
			return S_OK;
		}

		bool NativeState::MakeGraphOwned(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format, rhi::Format a_viewFormat, const rhi::FormatSupport& a_support,
			bool a_typelessDepth, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth, std::shared_ptr<NativeResource>& a_out)
		{
			// The engine's startup textures stay host-made until the graph is up. The back buffer is graph-owned from stage 3.
			if (!a_request.beforeGraph && !RenderGraphRuntime::Get().IsActive())
				return false;
			const bool depthStencil = (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
			const bool renderTarget = (a_request.bindFlags & D3D11_BIND_RENDER_TARGET) != 0;
			const bool unordered = (a_request.bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
			const bool volume = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
			const char* kept = nullptr;
			if (a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
				kept = "a 1D texture";
			// GENERATE_MIPS only asks the context for mip generation, which works on any image.
			else if (a_request.miscFlags & ~UINT(D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS))
				kept = "misc flags other than a cube or mip generation";
			else if (a_support.srvSwizzle)
				kept = "a format BasicRHI stores as another (read through a swizzle)";
			else if (a_typelessDepth)
				kept = "a typeless D3D12 depth texture";
			else if (depthStencil && (volume || a_layers > 1 || renderTarget || unordered))
				kept = "a depth texture that is not one 2D slice without RTVs or UAVs";
			else if (unordered && rhi::helpers::IsSRGB(a_format))
				kept = "an sRGB texture with a UAV";
			if (kept) {
				LogHostMade(kept, a_request.name);
				return false;
			}

			::RenderGraph::TextureViews views;
			views.image = a_format;
			const rhi::Format depthSrv = depthStencil ? rhi::helpers::ToRHI(DepthSrvFormat(a_request.format)) : rhi::Format::Unknown;
			views.srv = depthStencil && depthSrv != rhi::Format::Unknown && depthSrv != a_format ? depthSrv : a_format;
			if (unordered)
				views.uav = a_format;
			if (renderTarget)
				views.rtv = a_format;
			if (depthStencil)
				views.dsv = a_format;
			views.channels = depthStencil ? 1 : 4;
			const auto desc = ::RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, a_request, views, ::RenderGraph::ImageEntries::PerSliceAndMip);

			auto record = std::make_shared<NativeResource>();
			record->name = a_request.name;
			NoteRequest(*record, a_request);
			try {
				record->graphOwned = org::PixelBuffer::CreateShared(desc);
				record->graphOwned->SetName(fmt::format("cs.native.texture.{}", record->serial));
			} catch (const std::exception& e) {
				LogHostMade(fmt::format("ORG could not make it ({})", e.what()), a_request.name);
				return false;
			}
			if (!FinishGraphOwned(record, a_request, a_dxgiFormat, a_format, a_viewFormat, a_support, a_mips, a_layers, a_depth))
				return false;
			a_out = std::move(record);
			return true;
		}

		bool NativeState::FinishGraphOwned(const std::shared_ptr<NativeResource>& a_record, const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
			rhi::Format a_viewFormat, const rhi::FormatSupport& a_support, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth)
		{
			const auto& record = a_record;
			try {
				auto texture = record->graphOwned;
				record->graphOwned = nullptr;
				if (!FillImage(*record, texture->GetAPIResource(), a_request, a_dxgiFormat, a_format, a_support, a_mips, a_layers, a_depth, VK_IMAGE_LAYOUT_GENERAL)) {
					LogHostMade("BasicRHI did not describe the image ORG made", a_request.name);
					return false;
				}
				record->shape.viewFormat = a_viewFormat;
				record->resource = ::RenderGraph::ImportDxvkImage(Rhi(), record->image, a_request.name.c_str());
				if (!record->resource) {
					LogHostMade("the image ORG made could not be imported for the context", a_request.name);
					return false;
				}
				record->graphOwned = std::move(texture);
			} catch (const std::exception& e) {
				LogHostMade(fmt::format("ORG could not make it ({})", e.what()), a_request.name);
				return false;
			}
			// Going through the external client lets the ledger move it out of Undefined and track it after.
			if (!InitializeTracked(*record, a_request, a_format, a_mips, a_layers, a_depth)) {
				LogOnce(loggedUpload, a_request.name, "its initial layout or contents could not be written");
				return false;
			}
			record->ownership = NativeResource::Ownership::Tracked;
			NoteOwnedImage(*record);
			if (a_request.usage == D3D11_USAGE_DYNAMIC) {
				TextureRequest cpu = a_request;
				cpu.data = nullptr;
				cpu.name = a_request.name + " (upload)";
				if (FAILED(MakeStaging(cpu, true, record->upload)))
					return false;
			}
			return true;
		}

		bool NativeState::FillImage(NativeResource& a_record, const rhi::Resource& a_resource, const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
			const rhi::FormatSupport& a_support, uint32_t mips, uint32_t layers, uint32_t depth, VkImageLayout a_resting)
		{
			// On D3D12 the VkImage field carries the ID3D12Resource, with no Vulkan format, flags or usage.
			rhi::VulkanResourceInfo info{};
			void* d3d12 = nullptr;
			if (OnD3D12()) {
				d3d12 = D3D12ResourceOf(a_resource);
				if (!d3d12)
					return false;
			} else if (!rhi::vulkan::get_resource_info(a_resource, info) || !info.resource) {
				return false;
			}
			const bool cube = (a_request.miscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
			auto& image = a_record.image;
			image.image = d3d12 ? reinterpret_cast<VkImage>(d3d12) : rhi::vulkan::from_native_void<VkImage>(info.resource);
			image.type = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? VK_IMAGE_TYPE_3D :
			             a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? VK_IMAGE_TYPE_1D :
			                                                                        VK_IMAGE_TYPE_2D;
			image.format = static_cast<VkFormat>(info.nativeFormat);
			image.flags = static_cast<VkImageCreateFlags>(info.flags);
			image.extent = { a_request.width, a_request.height, depth };
			image.mipLevels = mips;
			image.arrayLayers = layers;
			image.samples = VK_SAMPLE_COUNT_1_BIT;
			image.usage = static_cast<VkImageUsageFlags>(info.usage);
			image.layout = a_resting;
			image.viewType = image.type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D :
			                 cube                           ? (layers > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) :
			                 image.type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) :
			                                                  (layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
			image.viewFormat = image.format;
			// BasicRHI stores some formats as others, such as A8 as R8, so the swizzle makes readers see the channels the format names.
			image.components = ComponentsOf(a_support.srvSwizzle);
			const bool depthFormat = (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
			image.subresourceRange = { static_cast<VkImageAspectFlags>(depthFormat ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, mips, 0, layers };
			a_record.kind = NativeResource::Kind::Image;
			a_record.shape = ShapeOf(a_request, a_dxgiFormat, a_format, mips, layers, depth);
			return true;
		}

		Shape NativeState::ShapeOf(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth)
		{
			Shape shape;
			shape.dimension = a_request.dimension;
			shape.format = a_format;
			shape.width = a_request.width;
			shape.height = a_request.height;
			shape.depth = a_depth;
			shape.mips = a_mips;
			shape.layers = a_layers;
			shape.viewFormat = a_format;
			shape.blocks = rhi::helpers::IsBlockCompressed(a_format);
			shape.blockBytes = (std::max)(rhi::helpers::BytesPerBlock(a_format), 1u);
			switch (a_dxgiFormat) {
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
				shape.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
				shape.copyAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
				break;
			case DXGI_FORMAT_D32_FLOAT:
			case DXGI_FORMAT_D16_UNORM:
				shape.aspects = shape.copyAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
				break;
			default:
				break;
			}
			return shape;
		}

		HRESULT NativeState::MakeStaging(const TextureRequest& a_request, bool a_upload, std::shared_ptr<NativeResource>& a_out)
		{
			const DXGI_FORMAT dxgiFormat = ResolveTypeless(a_request.format, a_request.bindFlags);
			const rhi::Format format = rhi::helpers::ToRHI(dxgiFormat);
			if (format == rhi::Format::Unknown) {
				LogOnce(loggedFormat, a_request.name, fmt::format("native staging textures of DXGI format {} are not built", static_cast<int>(a_request.format)));
				return E_INVALIDARG;
			}
			const uint32_t depth = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? a_request.depthOrArraySize : 1;
			const uint32_t layers = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? 1 : a_request.depthOrArraySize;
			const uint32_t mips = a_request.MipCount();
			auto record = std::make_shared<NativeResource>();
			record->kind = NativeResource::Kind::Staging;
			record->name = a_request.name;
			NoteRequest(*record, a_request);
			record->shape = ShapeOf(a_request, dxgiFormat, format, mips, layers, depth);
			const auto& shape = record->shape;
			record->layout.resize(shape.Subresources());
			uint64_t offset = 0;
			for (uint32_t slice = 0; slice < layers; ++slice) {
				for (uint32_t mip = 0; mip < mips; ++mip) {
					auto& entry = record->layout[mip + slice * mips];
					entry.offset = offset;
					entry.rowPitch = (shape.RowBytes(shape.Width(mip)) + 255u) & ~255u;
					entry.depthPitch = entry.rowPitch * shape.Rows(shape.Height(mip));
					offset = (offset + uint64_t(entry.depthPitch) * shape.Depth(mip) + 511) & ~uint64_t(511);
				}
			}
			// Depth-stencil staging keeps room for the GPU's two planes after the CPU's texels. Copies to and from images go through them.
			if (StencilTexelBytes(shape)) {
				for (auto& entry : record->layout) {
					const uint32_t mip = static_cast<uint32_t>(&entry - record->layout.data()) % mips;
					entry.depthRowPitch = (shape.Width(mip) * 4u + 255u) & ~255u;
					entry.depthOffset = offset;
					offset = (offset + uint64_t(entry.depthRowPitch) * shape.Height(mip) + 511) & ~uint64_t(511);
					entry.stencilRowPitch = (shape.Width(mip) + 255u) & ~255u;
					entry.stencilOffset = offset;
					offset = (offset + uint64_t(entry.stencilRowPitch) * shape.Height(mip) + 511) & ~uint64_t(511);
				}
			}
			record->readback = !a_upload && (a_request.cpuAccess & D3D11_CPU_ACCESS_READ);
			if (!MakeBufferResource(*record, (std::max)(offset, uint64_t(1)), record->readback ? rhi::HeapType::Readback : rhi::HeapType::Upload, false))
				return E_OUTOFMEMORY;
			if (a_request.data) {
				void* mapped = nullptr;
				record->resource->Map(&mapped);
				if (!mapped)
					return E_FAIL;
				for (uint32_t sub = 0; sub < shape.Subresources(); ++sub)
					WriteSubresource(static_cast<std::byte*>(mapped), record->layout[sub], shape, sub % mips, a_request.data[sub]);
				record->resource->Unmap(0, record->size);
			}
			a_out = std::move(record);
			return S_OK;
		}

		void NativeState::WriteSubresource(std::byte* a_base, const SubresourceLayout& a_entry, const Shape& a_shape, uint32_t a_mip, const D3D11_SUBRESOURCE_DATA& a_data)
		{
			if (!a_data.pSysMem)
				return;
			const uint32_t rows = a_shape.Rows(a_shape.Height(a_mip));
			const uint32_t rowBytes = (std::min)(a_shape.RowBytes(a_shape.Width(a_mip)), a_entry.rowPitch);
			for (uint32_t z = 0; z < a_shape.Depth(a_mip); ++z)
				for (uint32_t row = 0; row < rows; ++row)
					std::memcpy(a_base + a_entry.offset + uint64_t(z) * a_entry.depthPitch + uint64_t(row) * a_entry.rowPitch,
						static_cast<const std::byte*>(a_data.pSysMem) + size_t(z) * a_data.SysMemSlicePitch + size_t(row) * a_data.SysMemPitch, rowBytes);
		}

		bool NativeState::MakeBufferResource(NativeResource& a_record, uint64_t a_size, rhi::HeapType a_heap, bool a_unorderedAccess)
		{
			rhi::ResourceDesc desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.type = rhi::ResourceType::Buffer;
			desc.heapType = a_heap;
			desc.resourceFlags = a_unorderedAccess ? rhi::RF_AllowUnorderedAccess : rhi::RF_None;
			desc.debugName = a_record.name.c_str();
			// Round up to whole words so a raw view reaches the last index of an odd-sized index list.
			desc.buffer.sizeBytes = Util::AlignUp<uint64_t>(a_size, 4);
			if (MakePlacedBuffer(a_record, desc)) {
				a_record.size = a_size;
				a_record.hostVisible = a_heap != rhi::HeapType::DeviceLocal;
				return true;
			}
			if (Rhi().CreateCommittedResource(desc, a_record.resource) != rhi::Result::Ok || !a_record.resource || !DescribeBuffer(a_record, a_record.resource.Get())) {
				LogOnce(loggedCreate, a_record.name, "BasicRHI could not create the buffer");
				return false;
			}
			a_record.size = a_size;
			a_record.hostVisible = a_heap != rhi::HeapType::DeviceLocal;
			return true;
		}

		bool NativeState::MakePlacedBuffer(NativeResource& a_record, const rhi::ResourceDesc& a_desc)
		{
			constexpr uint64_t kPlacedBufferMaxBytes = 1ull << 20;
			// Only engine buffers made with contents. A placed range is not zeroed as a new device allocation is, and a buffer made
			// empty can be drawn before the engine fills it (it would flicker at interior loads).
			if (!a_record.initialData || a_desc.heapType == rhi::HeapType::Readback || a_desc.buffer.sizeBytes > kPlacedBufferMaxBytes)
				return false;
			rhi::ma::AllocationDesc allocation{};
			allocation.heapType = a_desc.heapType;
			allocation.owner = "Native engine buffers";
			std::shared_ptr<org::memory::AllocatedResource> placed;
			const auto refused = [&](const char* a_why) {
				static Util::OnceFlag logged;
				if (logged.First())
					logger::warn("[ORG native] engine buffer '{}' ({} bytes) is not placed: {}; it and later refusals get committed buffers", a_record.name,
						a_desc.buffer.sizeBytes, a_why);
				return false;
			};
			if (org::memory::CreateAllocatedResource(a_desc, allocation, placed) != rhi::Result::Ok || !placed)
				return refused("the allocator could not place it");
			rhi::Resource resource = placed->Resource();
			auto* allocated = placed.get();
			std::shared_ptr<void> keep(allocated, [placed = std::move(placed)](void*) mutable { RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(placed)); });
			rhi::ResourcePtr handle(Rhi(), resource, nullptr, std::move(keep));
			if (!DescribeBuffer(a_record, handle.Get()))
				return refused("its placed range has no address");
			a_record.resource = std::move(handle);
			return true;
		}

		bool NativeState::MakePlacedImage(NativeResource& a_record, const rhi::ResourceDesc& a_desc)
		{
			// Streaming makes and drops engine textures all the time. An allocation of their own each is a driver allocation and a
			// driver free, and NVIDIA's free holds a lock that command recording on every thread waits for. Only images made with
			// contents: placed memory is not zeroed, and these are written whole by a copy before any read, which D3D12 also
			// accepts as a placed texture's first use when it is neither a render target nor a depth target.
			// They go in ORG's EngineTextures pool: blocks of their own (sampled textures only, which D3D12 resource heap tier 1
			// needs), so a placed texture without a relocation record never keeps a shared block from being drained. Up to 16 MB,
			// half a block (a 2k BC7 with mips is about 5.6 MB).
			constexpr uint64_t maxBytes = 16ull << 20;
			if (a_desc.resourceFlags & (rhi::RF_AllowRenderTarget | rhi::RF_AllowDepthStencil))
				return false;
			rhi::ResourceAllocationInfo info{};
			Rhi().GetResourceAllocationInfo(&a_desc, 1, &info);
			if (!info.sizeInBytes || info.sizeInBytes > maxBytes)
				return false;
			rhi::ma::AllocationDesc allocation{};
			allocation.heapType = a_desc.heapType;
			allocation.owner = "Native engine textures";
			if (a_desc.heapType == rhi::HeapType::DeviceLocal)
				allocation.customPool = org::memory::MemoryGroupPool(org::MemoryGroup::EngineTextures, rhi::HeapType::DeviceLocal);
			std::shared_ptr<org::memory::AllocatedResource> placed;
			if (org::memory::CreateAllocatedResource(a_desc, allocation, placed) != rhi::Result::Ok || !placed) {
				static Util::OnceFlag logged;
				if (logged.First())
					logger::warn("[ORG native] engine texture '{}' ({} bytes) is not placed: the allocator could not place it; it and later refusals get images of their own",
						a_record.name, info.sizeInBytes);
				return false;
			}
			rhi::Resource resource = placed->Resource();
			auto* allocated = placed.get();
			std::shared_ptr<void> keep(allocated, [placed = std::move(placed)](void*) mutable { RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(placed)); });
			a_record.resource = rhi::ResourcePtr(Rhi(), resource, nullptr, std::move(keep));
			return true;
		}

		bool NativeState::DescribeBuffer(NativeResource& a_record, const rhi::Resource& a_buffer)
		{
			if (OnD3D12()) {
				uint64_t offset = 0;
				void* resource = D3D12BufferRangeOf(a_buffer, offset);
				if (!resource)
					return false;
				a_record.vkBuffer = reinterpret_cast<VkBuffer>(resource);
				a_record.offset = offset;
				a_record.address =
					static_cast<VkDeviceAddress>(g_device ? g_device->Rhi().GetBufferDeviceAddress({ a_buffer.GetHandle(), 0 }) : D3D12AddressOf(resource) + offset);
				a_record.usage = 0;
				return true;
			}
			rhi::VulkanResourceInfo info{};
			if (!rhi::vulkan::get_resource_info(a_buffer, info) || !info.resource)
				return false;
			a_record.vkBuffer = rhi::vulkan::from_native_void<VkBuffer>(info.resource);
			a_record.offset = 0;
			a_record.address = static_cast<VkDeviceAddress>(info.deviceAddress);
			a_record.usage = static_cast<VkBufferUsageFlags>(info.usage);
			return true;
		}

		std::shared_ptr<NativeResource> NativeState::MakeBounce(uint64_t a_size)
		{
			auto record = std::make_shared<NativeResource>();
			record->name = "Native::Bounce";
			if (!MakeBufferResource(*record, (std::max)(a_size, uint64_t(1)), rhi::HeapType::DeviceLocal, false))
				return nullptr;
			return record;
		}

		std::shared_ptr<NativeResource> NativeState::MakeUpload(uint64_t a_size)
		{
			const uint64_t bytes = (std::max)(a_size, uint64_t(1));
			return UploadRecordPool::Get().Take(bytes, [&](NativeResource& a_record, uint64_t a_capacity) {
				a_record.name = "Native::Upload";
				return MakeBufferResource(a_record, a_capacity, rhi::HeapType::Upload, false);
			});
		}

		bool NativeState::StageInitialData(rhi::ResourceHandle a_texture, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers,
			uint32_t a_depth, std::shared_ptr<rhi::ResourcePtr>& a_upload, std::vector<InitialCopy>& a_copies, rhi::TextureSubresourceRange& a_all)
		{
			const rhi::ResourceHandle texture = a_texture;
			a_copies.clear();
			// D3D12 lays out stencil as a second plane with its own layout, so both planes must start defined.
			const bool twoPlanes = OnD3D12() && (a_format == rhi::Format::D24_UNorm_S8_UInt || a_format == rhi::Format::R24G8_Typeless ||
													a_format == rhi::Format::D32_Float_S8X24_UInt || a_format == rhi::Format::R32G8X24_Typeless);
			a_all = { 0, a_mips, 0, a_layers, 0, twoPlanes ? 2u : 1u };
			if (a_request.data) {
				uint64_t offset = 0;
				for (uint32_t slice = 0; slice < a_layers; ++slice) {
					for (uint32_t mip = 0; mip < a_mips; ++mip) {
						rhi::FootprintRangeDesc range{};
						range.texture = texture;
						range.firstMip = mip;
						range.firstArraySlice = slice;
						range.baseOffset = offset;
						rhi::CopyableFootprint footprint{};
						const auto placed = Rhi().GetCopyableFootprints(range, &footprint, 1);
						if (placed.count != 1)
							return false;
						a_copies.push_back({ mip, slice, footprint });
						// 512 is D3D12's placement alignment, which every backend accepts.
						offset = (placed.totalBytes + range.baseOffset + 511) & ~uint64_t(511);
					}
				}
				std::byte* mapped = nullptr;
				uint64_t at = 0;
				a_upload = TextureUploadPool::Get().Take(Rhi(), (std::max)(offset, uint64_t(1)), mapped, at);
				if (!a_upload || !mapped)
					return false;
				// The footprints were laid out from 0: they move to the range's place in the upload buffer.
				for (auto& copy : a_copies)
					copy.footprint.offset += at;
				const bool blocks = rhi::helpers::IsBlockCompressed(a_format);
				const uint32_t blockBytes = rhi::helpers::BytesPerBlock(a_format);
				for (const auto& copy : a_copies) {
					const auto& source = a_request.data[copy.mip + copy.slice * a_mips];
					if (!source.pSysMem)
						return false;
					const uint32_t width = (std::max)(a_request.width >> copy.mip, 1u);
					const uint32_t height = (std::max)(a_request.height >> copy.mip, 1u);
					const uint32_t depth = (std::max)(a_depth >> copy.mip, 1u);
					const uint32_t rows = blocks ? (height + 3) / 4 : height;
					const uint32_t rowBytes = blocks ? ((width + 3) / 4) * blockBytes : width * blockBytes;
					for (uint32_t z = 0; z < depth; ++z) {
						for (uint32_t row = 0; row < rows; ++row) {
							const auto* from = static_cast<const std::byte*>(source.pSysMem) + static_cast<size_t>(z) * source.SysMemSlicePitch +
							                   static_cast<size_t>(row) * source.SysMemPitch;
							auto* to = mapped + copy.footprint.offset + (static_cast<uint64_t>(z) * rows + row) * copy.footprint.rowPitch;
							std::memcpy(to, from, (std::min)(rowBytes, copy.footprint.rowPitch));
						}
					}
				}
			}

			return true;
		}

		void NativeState::RecordInitialize(rhi::CommandList& a_list, rhi::ResourceHandle a_texture, const rhi::TextureSubresourceRange& a_all,
			const rhi::ResourcePtr& a_upload, const std::vector<InitialCopy>& a_copies, rhi::ResourceLayout a_layout, rhi::ResourceAccessType a_access)
		{
			rhi::TextureBarrier toCopy{};
			toCopy.texture = a_texture;
			toCopy.range = a_all;
			toCopy.beforeLayout = rhi::ResourceLayout::Undefined;
			toCopy.discard = true;
			if (!a_copies.empty()) {
				toCopy.afterSync = rhi::ResourceSyncState::Copy;
				toCopy.afterAccess = rhi::ResourceAccessType::CopyDest;
				toCopy.afterLayout = rhi::ResourceLayout::CopyDest;
				a_list.Barriers({ { &toCopy, 1 }, {}, {} });
				for (const auto& copy : a_copies) {
					rhi::BufferTextureCopyFootprint region{};
					region.texture = a_texture;
					region.buffer = a_upload->GetHandle();
					region.mip = copy.mip;
					region.arraySlice = copy.slice;
					region.footprint = copy.footprint;
					a_list.CopyBufferToTexture(region);
				}
				toCopy.beforeSync = rhi::ResourceSyncState::Copy;
				toCopy.beforeAccess = rhi::ResourceAccessType::CopyDest;
				toCopy.beforeLayout = rhi::ResourceLayout::CopyDest;
				toCopy.discard = false;
			}
			toCopy.afterSync = rhi::ResourceSyncState::All;
			toCopy.afterAccess = a_access;
			toCopy.afterLayout = a_layout;
			a_list.Barriers({ { &toCopy, 1 }, {}, {} });
		}

		bool NativeState::Initialize(NativeResource& a_record, const rhi::Resource& a_texture, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips,
			uint32_t a_layers, uint32_t a_depth)
		{
			std::shared_ptr<rhi::ResourcePtr> upload;
			std::vector<InitialCopy> copies;
			rhi::TextureSubresourceRange all{};
			const rhi::ResourceHandle handle = a_texture.GetHandle();
			if (!StageInitialData(handle, a_request, a_format, a_mips, a_layers, a_depth, upload, copies, all))
				return false;
			// Without contents it is zeroed in the same submission.
			ZeroWork zero;
			if (!a_request.data && !PrepareZero(a_record, handle, zero))
				return false;
			const std::string label = (copies.empty() ? "initial zeros " : "initial contents ") + a_request.name;
			// Waited for, so a graph that imports it later on another queue finds it written.
			const uint64_t value = immediate.RunUntracked(
				label,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors) {
					const rhi::ResourcePtr none;
					RecordInitialize(a_list, handle, all, upload ? *upload : none, copies, rhi::ResourceLayout::Common, rhi::ResourceAccessType::Common);
					if (!a_request.data)
						RecordZero(a_list, a_descriptors, a_record, a_texture, zero, rhi::ResourceAccessType::Common, rhi::ResourceSyncState::All);
				},
				{ upload, zero.source }, {});
			if (!a_request.data)
				NoteZeroed(zero);
			return value && immediate.Wait(value);
		}

		bool NativeState::InitializeTracked(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth)
		{
			auto& texture = *a_record.graphOwned;
			if (a_request.data) {
				// Only the render owner takes queued uploads ahead of its own work. Contents another thread queued would be copied after a
				// write that thread makes next, so there the copy is submitted now.
				if (!::FrameAnchors::IsRenderOwner() && !(a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL))
					return CopyTracked(a_record, a_request, a_format, a_mips, a_layers, a_depth);
				return UploadTracked(a_record, a_request, a_format, a_mips, a_layers, a_depth);
			}
			const rhi::Resource& resource = texture.GetAPIResource();
			ZeroWork zero;
			if (!PrepareZero(a_record, resource.GetHandle(), zero))
				return false;
			const ::RenderGraph::ExternalWork::Access access{ &texture, {},
				{ rhi::ResourceAccessType::CopyDest, rhi::ResourceLayout::Common, rhi::ResourceSyncState::Copy } };
			NativeResource* const used[] = { &a_record };
			Immediate::Work work;
			work.accesses = { &access, 1 };
			work.used = used;
			const uint64_t value = immediate.Run(
				"initial zeros " + a_request.name, work,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors) {
					RecordZero(a_list, a_descriptors, a_record, resource, zero, rhi::ResourceAccessType::CopyDest, rhi::ResourceSyncState::Copy);
				},
				{ zero.source });
			NoteZeroed(zero);
			return value != 0;
		}

		bool NativeState::PrepareZero(const NativeResource& a_record, rhi::ResourceHandle a_texture, ZeroWork& a_out)
		{
			const auto& shape = a_record.shape;
			for (uint32_t mip = 0; mip < shape.mips; ++mip)
				a_out.bytes += uint64_t{ shape.RowBytes(shape.Width(mip)) } * shape.Rows(shape.Height(mip)) * shape.Depth(mip) * shape.layers;
			if (a_record.bindFlags & D3D11_BIND_DEPTH_STENCIL)
				a_out.way = ZeroWay::Depth;
			else if (shape.blocks || shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
				a_out.way = ZeroWay::Copy;
			else if (a_record.bindFlags & D3D11_BIND_RENDER_TARGET)
				a_out.way = ZeroWay::Color;
			else if (a_record.bindFlags & D3D11_BIND_UNORDERED_ACCESS)
				a_out.way = ZeroWay::Unordered;
			else
				a_out.way = ZeroWay::Copy;
			if (a_out.way != ZeroWay::Copy)
				return true;
			a_out.source = ZeroSource();
			if (!a_out.source)
				return false;
			const rhi::ResourceHandle zero = a_out.source->resource->GetHandle();
			for (uint32_t slice = 0; slice < shape.layers; ++slice) {
				for (uint32_t mip = 0; mip < shape.mips; ++mip) {
					rhi::FootprintRangeDesc range{};
					range.texture = a_texture;
					range.firstMip = mip;
					range.firstArraySlice = slice;
					rhi::CopyableFootprint footprint{};
					if (Rhi().GetCopyableFootprints(range, &footprint, 1).count != 1 || !footprint.rowPitch || !footprint.height || !footprint.depth)
						return false;
					rhi::BufferTextureCopyFootprint copy{};
					copy.texture = a_texture;
					copy.buffer = zero;
					copy.mip = mip;
					copy.arraySlice = slice;
					copy.footprint = { 0, footprint.rowPitch, footprint.width, footprint.height, 1 };
					// Whole depth slices when one fits, else bands of rows (whole blocks for compressed formats).
					const uint64_t sliceBytes = uint64_t{ footprint.rowPitch } * footprint.height;
					if (sliceBytes <= kZeroBytes) {
						const uint32_t perCopy = static_cast<uint32_t>((std::min<uint64_t>)(footprint.depth, kZeroBytes / sliceBytes));
						for (uint32_t z = 0; z < footprint.depth; z += perCopy) {
							copy.z = z;
							copy.footprint.depth = (std::min)(perCopy, footprint.depth - z);
							a_out.copies.push_back(copy);
						}
						continue;
					}
					const uint32_t band = static_cast<uint32_t>((kZeroBytes / footprint.rowPitch) & ~uint64_t{ 3 });
					for (uint32_t z = 0; z < footprint.depth; ++z) {
						for (uint32_t y = 0; y < footprint.height; y += band) {
							copy.z = z;
							copy.y = y;
							copy.footprint.height = (std::min)(band, footprint.height - y);
							a_out.copies.push_back(copy);
						}
					}
				}
			}
			return true;
		}

		std::shared_ptr<NativeResource> NativeState::ZeroSource()
		{
			std::lock_guard guard(zeroLock);
			if (zeroSource)
				return zeroSource;
			auto record = MakeUpload(kZeroBytes);
			if (!record)
				return nullptr;
			record->name = "Native::Zeros";
			void* mapped = nullptr;
			record->resource->Map(&mapped);
			if (!mapped)
				return nullptr;
			std::memset(mapped, 0, kZeroBytes);
			record->resource->Unmap(0, kZeroBytes);
			zeroSource = std::move(record);
			return zeroSource;
		}

		void NativeState::NoteZeroed(const ZeroWork& a_work)
		{
			auto& counts = zeroCounts;
			counts.ways[static_cast<size_t>(a_work.way)].fetch_add(1, std::memory_order_relaxed);
			counts.copies.fetch_add(a_work.copies.size(), std::memory_order_relaxed);
			const uint64_t bytes = counts.bytes.fetch_add(a_work.bytes, std::memory_order_relaxed) + a_work.bytes;
			const uint64_t total = counts.textures.fetch_add(1, std::memory_order_relaxed) + 1;
			if (total < 64 || (total & (total - 1)) != 0)
				return;
			logger::info("[ORG native] zeroed {} textures made without contents ({} depth, {} colour and {} UAV clears, {} by {} copies), {:.1f} MB", total,
				counts.ways[0].load(std::memory_order_relaxed), counts.ways[1].load(std::memory_order_relaxed), counts.ways[2].load(std::memory_order_relaxed),
				counts.ways[3].load(std::memory_order_relaxed), counts.copies.load(std::memory_order_relaxed), static_cast<double>(bytes) / (1024.0 * 1024.0));
		}

		bool NativeState::UploadTracked(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth)
		{
			static std::atomic<bool> loggedService = false, loggedDepth = false;
			// A depth texture's stencil is a plane of its own, which the service's layout does not cover. D3D11 hardly makes one with contents.
			if (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) {
				LogOnce(loggedDepth, a_request.name, "a depth texture with contents is not graph-owned");
				return false;
			}
			auto* host = RenderGraphRuntime::Get().Host();
			auto* uploads = host ? org::host::GetRuntime(*host).Uploads().get() : nullptr;
			if (!uploads) {
				LogOnce(loggedService, a_request.name, "the graphs have no upload service");
				return false;
			}
			// D3D11's subresource order, mip-major within each slice, as the service takes it.
			std::vector<rhi::helpers::SubresourceData> sources;
			sources.reserve(size_t(a_mips) * a_layers);
			for (uint32_t i = 0; i < a_mips * a_layers; ++i) {
				const auto& source = a_request.data[i];
				if (!source.pSysMem)
					return false;
				sources.push_back({ source.pSysMem, source.SysMemPitch, source.SysMemSlicePitch });
			}
			uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(a_record.graphOwned), a_format,
				a_request.width, a_request.height, a_depth > 1 ? a_depth : 1, a_mips, a_layers, sources.data(), static_cast<uint32_t>(sources.size()),
				__FILE__, __LINE__);
			return true;
		}

		bool NativeState::CopyTracked(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers, uint32_t a_depth)
		{
			auto& texture = *a_record.graphOwned;
			const rhi::ResourceHandle handle = texture.GetAPIResource().GetHandle();
			std::shared_ptr<rhi::ResourcePtr> upload;
			std::vector<InitialCopy> copies;
			rhi::TextureSubresourceRange all{};
			if (!StageInitialData(handle, a_request, a_format, a_mips, a_layers, a_depth, upload, copies, all) || copies.empty())
				return false;
			// The layouts the context's copies use (RunOp).
			const ::RenderGraph::ExternalWork::Access access{ &texture, {},
				{ rhi::ResourceAccessType::CopyDest, OnD3D12() ? rhi::ResourceLayout::Common : rhi::ResourceLayout::CopyDest, rhi::ResourceSyncState::Copy } };
			NativeResource* const used[] = { &a_record };
			Immediate::Work work;
			work.accesses = { &access, 1 };
			work.used = used;
			return immediate.Run(
				"initial contents " + a_request.name, work,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
					for (const auto& copy : copies) {
						rhi::BufferTextureCopyFootprint region{};
						region.texture = handle;
						region.buffer = (*upload)->GetHandle();
						region.mip = copy.mip;
						region.arraySlice = copy.slice;
						region.footprint = copy.footprint;
						a_list.CopyBufferToTexture(region);
					}
				},
				{ upload }) != 0;
		}

		uint64_t NativeState::InitializeShaderRead(NativeResource& a_record, const TextureRequest& a_request, rhi::Format a_format, uint32_t a_mips, uint32_t a_layers,
			uint32_t a_depth)
		{
			const rhi::ResourceHandle texture = a_record.resource->GetHandle();
			std::shared_ptr<rhi::ResourcePtr> upload;
			std::vector<InitialCopy> copies;
			rhi::TextureSubresourceRange all{};
			if (!StageInitialData(texture, a_request, a_format, a_mips, a_layers, a_depth, upload, copies, all) || copies.empty())
				return 0;
			NativeResource* const used[] = { &a_record };
			return immediate.RunUntracked(
				"exempt transfer " + a_request.name,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
					RecordInitialize(a_list, texture, all, *upload, copies, rhi::ResourceLayout::ShaderResource, rhi::ResourceAccessType::ShaderResource);
				},
				{ upload }, used);
		}

		HRESULT NativeState::MakeBuffer(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, std::shared_ptr<NativeResource>& a_out)
		{
			const bool contents = a_data && a_data->pSysMem;
			// A buffer shaders write lives in device memory, whatever it starts with: upload memory takes no unordered access.
			const bool shaderWritten = a_desc.Usage == D3D11_USAGE_DEFAULT && !a_desc.CPUAccessFlags && (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS);
			const bool hostVisible = a_desc.Usage != D3D11_USAGE_DEFAULT || a_desc.CPUAccessFlags || (contents && !shaderWritten);
			auto record = std::make_shared<NativeResource>();
			record->name = "Native::Buffer";
			record->bufferDesc = a_desc;
			record->bindFlags = a_desc.BindFlags;
			record->d3dUsage = a_desc.Usage;
			record->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
			record->initialData = contents && hostVisible;
			record->readback = (a_desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) != 0;
			const auto heap = record->readback ? rhi::HeapType::Readback : hostVisible ? rhi::HeapType::Upload : rhi::HeapType::DeviceLocal;
			if (!MakeBufferResource(*record, (std::max)(a_desc.ByteWidth, 1u), heap, (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0))
				return E_OUTOFMEMORY;
			if (contents && !hostVisible) {
				record->initialData = true;
				const auto upload = MakeUpload(a_desc.ByteWidth);
				void* mapped = nullptr;
				if (upload)
					upload->resource->Map(&mapped);
				if (!mapped)
					return E_OUTOFMEMORY;
				std::memcpy(mapped, a_data->pSysMem, a_desc.ByteWidth);
				upload->resource->Unmap(0, a_desc.ByteWidth);
				const auto barrier = [](const NativeResource& a_buffer, rhi::ResourceAccessType a_access, bool a_leave) {
					rhi::BufferBarrier result{};
					result.buffer = a_buffer.resource->GetHandle();
					result.beforeSync = a_leave ? rhi::ResourceSyncState::Copy : rhi::ResourceSyncState::All;
					result.afterSync = a_leave ? rhi::ResourceSyncState::All : rhi::ResourceSyncState::Copy;
					result.beforeAccess = a_leave ? a_access : rhi::ResourceAccessType::Common;
					result.afterAccess = a_leave ? rhi::ResourceAccessType::Common : a_access;
					return result;
				};
				const auto barriers = [&](rhi::CommandList& a_list, bool a_leave) {
					const std::array both{ barrier(*upload, rhi::ResourceAccessType::CopySource, a_leave), barrier(*record, rhi::ResourceAccessType::CopyDest, a_leave) };
					a_list.Barriers({ {}, { both.data(), static_cast<uint32_t>(both.size()) }, {} });
				};
				NativeResource* const used[] = { upload.get(), record.get() };
				const uint64_t value = immediate.RunUntracked(
					"initial contents " + record->name,
					[&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
						barriers(a_list, false);
						a_list.CopyBufferRegion(record->resource->GetHandle(), 0, upload->resource->GetHandle(), 0, a_desc.ByteWidth);
						barriers(a_list, true);
					},
					{ upload, record }, used);
				// Waited for, as an image's contents are: a graph may read it on another queue.
				if (!value || !immediate.Wait(value))
					return E_FAIL;
			}
			if (contents && hostVisible) {
				void* mapped = nullptr;
				record->resource->Map(&mapped);
				if (!mapped)
					return E_FAIL;
				std::memcpy(mapped, a_data->pSysMem, a_desc.ByteWidth);
				record->resource->Unmap(0, a_desc.ByteWidth);
			}
			a_out = std::move(record);
			return S_OK;
		}

		HRESULT CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out)
		{
			const TextureRequest request{ ::RenderGraph::TextureShape::Of(a_desc), a_data, "Native::Texture1D" };
			return MakeTextureHandle(request, a_desc, a_out, &Tripwire::CreateTexture1D);
		}

		HRESULT CreateTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out)
		{
			const TextureRequest request{ ::RenderGraph::TextureShape::Of(a_desc), a_data, "Native::Texture2D" };
			return MakeTextureHandle(request, a_desc, a_out, &Tripwire::CreateTexture2D);
		}

		HRESULT CreateTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture3D** a_out)
		{
			const TextureRequest request{ ::RenderGraph::TextureShape::Of(a_desc), a_data, "Native::Texture3D" };
			return MakeTextureHandle(request, a_desc, a_out, &Tripwire::CreateTexture3D);
		}

		void NameResource(const void* a_owner, const std::string& a_name)
		{
			// A graph-owned texture keeps its serial name until its first debug name. Features name a texture right after they
			// make it, before any graph uses it, so the rename does not race a reader of the name.
			std::shared_ptr<org::PixelBuffer> texture;
			{
				auto& registry = GetRegistry();
				std::lock_guard guard(registry.lock);
				if (!registry.live.contains(a_owner))
					return;
				auto* record = static_cast<NativeResource*>(const_cast<void*>(a_owner));
				record->debugName = a_name;
				texture = record->graphOwned;
			}
			if (texture && texture->GetName().starts_with("cs.native."))
				texture->SetName(fmt::format("{} ({})", a_name, texture->GetName()));
		}

		HRESULT CreateBuffer(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Buffer** a_out)
		{
			*a_out = nullptr;
			std::shared_ptr<NativeResource> record;
			if (const HRESULT hr = g_device->MakeBuffer(a_desc, a_data, record); FAILED(hr))
				return hr;
			Tripwire::Options options;
			options.name = "Native::Buffer";
			options.owner = std::move(record);
			*a_out = Tripwire::CreateBuffer(a_desc, std::move(options)).detach();
			return S_OK;
		}

		/**
		 * @brief Points a tracked record at its texture's current image, when the texture's backing moved. The ORG texture keeps
		 * its identity and its bindless indices. Only the native image and the context's import of it change. False when nothing
		 * changed.
		 */
		bool FollowMovedImage(NativeResource& a_record, std::vector<std::pair<std::uint64_t, std::uint64_t>>* a_rekeys)
		{
			const auto texture = a_record.graphOwned;
			if (!texture)
				return false;
			const VkImage current = NativeImageOf(texture->GetAPIResource());
			const VkImage previous = a_record.image.image;
			if (!current || current == previous)
				return false;
			DxvkOrgInteropImageInfo image = a_record.image;
			image.image = current;
			auto import = ::RenderGraph::ImportDxvkImage(g_device->Rhi(), image, a_record.name.c_str());
			if (!import) {
				logger::error("[ORG native] {}: its texture moved, and the new image could not be imported for the context", a_record.name);
				return false;
			}
			auto old = a_record.Rebind(std::move(import), image);
			// A batch rekeys together, since one record may move into an image another record of the batch left.
			if (a_rekeys)
				a_rekeys->emplace_back(reinterpret_cast<std::uint64_t>(previous), reinterpret_cast<std::uint64_t>(current));
			else
				::RenderGraph::ImageRegistry::Rekey(reinterpret_cast<std::uint64_t>(previous), reinterpret_cast<std::uint64_t>(current));
			// Work recorded before the switch may still name the old import.
			if (old)
				RenderGraphRuntime::Get().ReleaseAfterD3D11(std::make_shared<rhi::ResourcePtr>(std::move(old)));
			return true;
		}

		GraphTextureRecords& GraphTextures()
		{
			// Never destroyed, since records can go during static destruction.
			static auto* records = new GraphTextureRecords;
			return *records;
		}
	}

	namespace
	{
		/**
		 * @brief Points the live WrapGraphTexture records of the moved textures (all of them when a_moved is null) at their textures'
		 * current images. Render thread.
		 */
		void FollowGraphTextures(const std::unordered_set<std::uint64_t>* a_moved, std::vector<std::pair<std::uint64_t, std::uint64_t>>& a_rekeys)
		{
			std::vector<std::shared_ptr<NativeResource>> live;
			{
				auto& textures = GraphTextures();
				std::lock_guard guard(textures.lock);
				live.reserve(textures.records.size());
				std::erase_if(textures.records, [&](const std::weak_ptr<NativeResource>& a_weak) {
					auto record = a_weak.lock();
					if (!record)
						return true;
					if (!a_moved || (record->graphOwned && a_moved->contains(record->graphOwned->GetGlobalResourceID())))
						live.push_back(std::move(record));
					return false;
				});
			}
			std::size_t followed = 0;
			for (const auto& record : live)
				if (FollowMovedImage(*record, &a_rekeys))
					++followed;
			if (followed) {
				static std::uint32_t logged = 0;
				if (logged < 32) {
					++logged;
					logger::info("[ORG native] graph textures: {} engine target versions have new images (a frame placement or a move)", followed);
				}
			}
		}
	}

	void FollowRelocations()
	{
		if (!g_device)
			return;
		const auto& journal = org::relocation::Service::Get().Journal();
		// From 0, so the first read covers every move before it.
		static std::uint64_t cursor = 0;
		if (!journal.MovedInPlace(cursor))
			return;
		std::vector<org::relocation::JournalEntry> entries;
		const bool complete = journal.Read(cursor, entries);
		std::unordered_set<std::uint64_t> moved;
		for (const auto& entry : entries)
			if (!entry.replacementID)  // a replaced texture keeps its image
				moved.insert(entry.resourceID);
		// Every record rekeys in one batch.
		std::vector<std::pair<std::uint64_t, std::uint64_t>> rekeys;
		FollowGraphTextures(complete ? &moved : nullptr, rekeys);
		// The tracked records whose texture moved. Without a complete journal, every tracked record is checked.
		std::vector<std::shared_ptr<NativeResource>> records;
		{
			auto& registry = GetRegistry();
			std::lock_guard guard(registry.lock);
			for (const void* live : registry.live) {
				auto* record = static_cast<NativeResource*>(const_cast<void*>(live));
				// ownership is set to Tracked only after graphOwned holds its final value (FinishGraphOwned).
				if (record->ownership != NativeResource::Ownership::Tracked)
					continue;
				const auto* texture = record->graphOwned.get();
				if (!texture || (complete && !moved.contains(texture->GetGlobalResourceID())))
					continue;
				// A record whose last reference is going is skipped. Its destructor waits for this lock.
				if (auto owned = record->weak_from_this().lock())
					records.push_back(std::move(owned));
			}
		}
		std::size_t followed = 0;
		for (const auto& record : records)
			if (FollowMovedImage(*record, &rekeys))
				++followed;
		::RenderGraph::ImageRegistry::RekeyAll(rekeys);
		if (followed) {
			static std::uint32_t logged = 0;
			if (logged < 32 || !complete) {
				++logged;
				logger::info("[ORG native] relocations: {} graph-owned textures moved to new images ({} journal entries{})", followed, entries.size(),
					complete ? "" : ", entries were lost so every tracked texture was checked");
			}
		}
	}

	std::vector<Vram::OwnImage> OwnImages()
	{
		std::vector<Vram::OwnImage> images;
		auto& registry = GetRegistry();
		std::lock_guard guard(registry.lock);
		for (const void* live : registry.live) {
			const auto& record = *static_cast<const NativeResource*>(live);
			const auto bytes = record.committedBytes.load(std::memory_order_acquire);
			if (!bytes)
				continue;
			const auto& shape = record.shape;
			images.push_back({ record.debugName.empty() && record.name.starts_with("Native::") ? std::string() : record.debugName.empty() ? record.name :
																																			record.debugName,
				fmt::format("{}x{}x{} mips {} layers {} format {}", shape.width, shape.height, shape.depth, shape.mips, shape.layers, static_cast<int>(shape.format)),
				bytes });
		}
		return images;
	}
}
