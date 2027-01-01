// The native device's resource records: making textures and buffers with their first contents, and following textures to new images.

#include "RenderGraph/Native/NativeDeviceInternal.h"

#include <OpenRenderGraph/DeviceMemory.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>

#include <map>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		void* D3D12ResourceOf(const rhi::Resource& a_resource)
		{
			rhi::D3D12ResourceInfo info{};
			return rhi::QueryNativeResource(a_resource, rhi::RHI_IID_D3D12_RESOURCE, &info, sizeof(info)) ? info.resource : nullptr;
		}

		/** @brief A D3D12 buffer's resource and where the buffer starts in it, since a small buffer may be a range of a shared one. */
		void* D3D12BufferRangeOf(const rhi::Resource& a_buffer, uint64_t& a_offset)
		{
			rhi::D3D12BufferRangeInfo info{};
			a_offset = 0;
			if (!rhi::QueryNativeResource(a_buffer, rhi::RHI_IID_D3D12_BUFFER_RANGE, &info, sizeof(info)))
				return nullptr;
			a_offset = info.offset;
			return info.resource;
		}

		/** @brief 0 for a texture or off D3D12. */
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

		/** @brief The VkImage, or on D3D12 the ID3D12Resource. Null on failure. */
		VkImage NativeImageOf(const rhi::Resource& a_resource)
		{
			if (OnD3D12())
				return reinterpret_cast<VkImage>(D3D12ResourceOf(a_resource));
			rhi::VulkanResourceInfo info{};
			if (!rhi::vulkan::get_resource_info(a_resource, info) || !info.resource)
				return VK_NULL_HANDLE;
			return rhi::vulkan::from_native_void<VkImage>(info.resource);
		}

		DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT a_format)
		{
			const auto srv = ::RenderGraph::DxgiFormats::DepthFormatsOf(a_format).srv;
			return srv != DXGI_FORMAT_UNKNOWN ? srv : a_format;
		}

		/** @brief A BasicRHI swizzle has D3D12's 3 bits per channel. */
		VkComponentMapping ComponentsOf(rhi::ComponentMapping a_mapping)
		{
			if (!a_mapping)
				return {};  // the identity
			static constexpr VkComponentSwizzle kChannels[] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A,
				VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE };
			const auto channel = [&](uint32_t a_index) { return kChannels[(a_mapping >> (a_index * 3)) & 7u]; };
			return { channel(0), channel(1), channel(2), channel(3) };
		}

		/** @brief Whether a texture is exempt from tracking. Only one such texture is written later, the loading screen's, which NoteWrite
		*  promotes. */
		bool IsExemptRequest(const TextureRequest& a_request)
		{
			return (a_request.bindFlags & ~UINT(D3D11_BIND_SHADER_RESOURCE)) == 0 && (a_request.bindFlags & D3D11_BIND_SHADER_RESOURCE) &&
			       !a_request.cpuAccess && a_request.samples <= 1 && a_request.data && a_request.data->pSysMem;
		}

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
			logger::error(
				"[ORG native] {} refused: {}. Request: dimension {}, {}x{}, depth or array {}, mips {}, samples {}, DXGI format {}, usage {}, bind {:#x}, "
				"CPU access {:#x}, misc {:#x}{}",
				a_request.name, a_why, static_cast<int>(a_request.dimension), a_request.width, a_request.height, a_request.depthOrArraySize, a_request.mips,
				a_request.samples, static_cast<int>(a_request.format), static_cast<int>(a_request.usage), a_request.bindFlags, a_request.cpuAccess,
				a_request.miscFlags, a_request.data ? ", with data" : "");
		}

		template <class Desc, class Out>
		HRESULT MakeTextureHandle(const TextureRequest& a_request, const Desc& a_desc, Out** a_out,
			std::type_identity_t<winrt::com_ptr<Out> (*)(const Desc&, Tripwire::Options, Out*)> a_factory)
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
		 * @brief Upload memory for new textures' contents, kept mapped and reused. While textures stream, a buffer each would be a driver
		 * allocation and a free, whose locks stall the render thread's recording. Ranges come first fit from 64 MB segments, and go back when
		 * their last holder drops them, after the GPU copy. Larger requests get a buffer of their own.
		 */
		class TextureUploadPool
		{
		public:
			static TextureUploadPool& Get()
			{
				// Never destroyed: the native device is not either, and holders may return buffers after exit.
				static auto* pool = new TextureUploadPool();
				return *pool;
			}

			/** @brief Memory at a_offset in the returned buffer. a_mapped is the buffer's first byte. Any thread. */
			std::shared_ptr<rhi::ResourcePtr> Take(rhi::Device a_device, uint64_t a_bytes, std::byte*& a_mapped, uint64_t& a_offset)
			{
				a_mapped = nullptr;
				a_offset = 0;
				if (a_bytes <= kSegmentBytes / 2)
					return TakeRange(a_device, a_bytes, a_mapped, a_offset);
				auto buffer = std::make_shared<rhi::ResourcePtr>();
				return MakeBuffer(a_device, a_bytes, "CS native texture upload", *buffer, a_mapped) ? buffer : nullptr;
			}

		private:
			static constexpr uint64_t kSegmentBytes = 64ull << 20;
			// D3D12's placement alignment, which every backend accepts.
			static constexpr uint64_t kRangeAlignment = 512;

			struct Segment
			{
				rhi::ResourcePtr buffer;
				std::byte* mapped = nullptr;
				std::map<uint64_t, uint64_t> free;  // offset -> bytes, neighbours merged
				uint64_t used = 0;                  // bytes in ranges handed out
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
				if (org::memory::CreateCommittedResource(a_device, desc, a_buffer) != rhi::Result::Ok || !a_buffer)
					return false;
				void* mapped = nullptr;
				a_buffer->Map(&mapped);
				a_mapped = static_cast<std::byte*>(mapped);
				return a_mapped != nullptr;
			}

			/** @brief First fit. False when no range is free. */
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
					// Newest first, so an older segment empties and can go.
					for (auto it = segments.rbegin(); it != segments.rend(); ++it) {
						uint64_t offset = 0;
						if (AllocateLocked(**it, bytes, offset))
							return Lease(it->get(), offset, bytes, a_mapped, a_offset);
					}
				}
				// Without the lock, so other loader threads don't wait for the driver allocation.
				auto segment = std::make_unique<Segment>();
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
					// One empty segment stays for the next burst.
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

			std::mutex mutex;
			std::vector<std::unique_ptr<Segment>> segments;  // oldest first
			std::size_t peakSegments = 0;
		};
	}

	namespace detail
	{
		/** @brief Upload records for context writes (UpdateSubresource), reused for the same reason. A record's buffer may be larger than its
		*  size. */
		class UploadRecordPool
		{
		public:
			static UploadRecordPool& Get()
			{
				// Never destroyed, as TextureUploadPool.
				static auto* pool = new UploadRecordPool();
				return *pool;
			}

			/** @brief a_make(record, capacity) makes a new record's buffer. Any thread. */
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
			static constexpr uint32_t kClasses = 14;  // 4 KB to 32 MB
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

		rhi::ResourcePtr NativeResource::Rebind(rhi::ResourcePtr a_next, const NativeImageInfo& a_image)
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
			// The exempt import does not own the image, so no lookup may find it after this record goes.
			::RenderGraph::ImageRegistry::Retire(exemptResource.get());
			if (ownership == Ownership::Tracked)
				::RenderGraph::ImageRegistry::Retire(graphOwned.get());
			auto& registry = GetRegistry();
			std::lock_guard guard(registry.lock);
			registry.live.erase(this);
		}

		/** @brief An exempt texture registers on its first lookup instead (ImmutableTextureOf). */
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

		DXGI_FORMAT ResolveTypeless(DXGI_FORMAT a_format, UINT a_bindFlags)
		{
			const auto depth = ::RenderGraph::DxgiFormats::DepthFormatsOf(a_format);
			if (depth.dsv != DXGI_FORMAT_UNKNOWN && ((a_bindFlags & D3D11_BIND_DEPTH_STENCIL) || ::RenderGraph::DxgiFormats::HasStencil(depth.dsv)))
				return depth.dsv;
			static constexpr std::pair<DXGI_FORMAT, DXGI_FORMAT> kTyped[] = {
				{ DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT },
				{ DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM },
				{ DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM },
				{ DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM },
				{ DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM },
				{ DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT },
				{ DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT },
				{ DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT },
				{ DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT },
				{ DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT },
				{ DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM },
				{ DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM },
				{ DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM },
				{ DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM },
				{ DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM },
				{ DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM },
				{ DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM },
				{ DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16 },
				{ DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM },
			};
			for (const auto& [typeless, typed] : kTyped)
				if (typeless == a_format)
					return typed;
			return a_format;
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
			// The engine's DYNAMIC textures feed only passes that Community Shaders replaced: the volumetric lighting's 1D colours and the movies'
			// tiles. The engine still maps them, so they get memory, but no image.
			if (a_request.usage == D3D11_USAGE_STAGING || a_request.usage == D3D11_USAGE_DYNAMIC)
				return MakeStaging(a_request, a_out);
			// A broken file's description, which D3D11 refuses too.
			if (a_request.mips > DxgiFormats::FullMipCount(a_request.width, a_request.height, a_request.Depth())) {
				LogRefused(a_request, "it has more mips than its size has");
				return E_INVALIDARG;
			}
			if (a_request.samples > 1) {
				LogOnce(loggedMultisample, a_request.name, "native multisampled textures are not built");
				return E_NOTIMPL;
			}
			const DXGI_FORMAT dxgiFormat = ResolveTypeless(a_request.format, a_request.bindFlags);
			// A typed D24 or D32 resource cannot have an SRV on D3D12, so depth stays typeless there. Vulkan views can reinterpret the aspect.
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
				// D3D12's resource creation checks every binding.
				if (OnD3D12() && (a_request.bindFlags & D3D11_BIND_RENDER_TARGET))
					needed |= rhi::FU_RenderTarget;
				if (OnD3D12() && (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL))
					needed |= rhi::FU_DepthStencil;
				if (format == rhi::Format::Unknown)
					refused = fmt::format("DXGI format {} has no BasicRHI format", static_cast<int>(dxgiFormat));
				else if (Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok || (support.usage & needed) != needed)
					refused = fmt::format(
						"the device's support for DXGI format {} is {:#x}, and the bind flags need {:#x} (1 shader resource, 2 render target, "
						"4 depth-stencil, 8 unordered access)",
						static_cast<int>(dxgiFormat), support.usage, needed);
			}
			if (!refused.empty()) {
				LogRefused(a_request, refused);
				return E_INVALIDARG;
			}

			const bool exempt = IsExemptRequest(a_request);
			if (!exempt) {
				if (auto owned = MakeGraphOwned(a_request, dxgiFormat, format, viewFormat, support, typelessDepth)) {
					a_out = std::move(owned);
					return S_OK;
				}
			}

			const auto desc = ::RenderGraph::ImageDescOf(rhi::ContentLifetime::Persistent, a_request, format, a_request.name.c_str());

			auto record = std::make_shared<NativeResource>();
			record->name = a_request.name;
			NoteRequest(*record, a_request);
			const bool placed = exempt && MakePlacedImage(*record, desc);
			if (!placed &&
				(org::memory::CreateCommittedResource(Rhi(), desc, record->resource) != rhi::Result::Ok || !record->resource)) {
				LogRefused(a_request, fmt::format("BasicRHI could not create the image (resource format {}, flags {:#x})", static_cast<int>(format),
										  static_cast<uint32_t>(desc.resourceFlags)));
				return E_OUTOFMEMORY;
			}

			if (!FillImage(*record, record->resource.Get(), a_request, dxgiFormat, format, support,
					exempt ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL)) {
				LogRefused(a_request, "BasicRHI did not describe the image it made");
				return E_FAIL;
			}
			record->shape.viewFormat = viewFormat;
			// The allocator reports a placed image itself.
			if (!placed) {
				rhi::ResourceAllocationInfo allocation{};
				Rhi().GetResourceAllocationInfo(&desc, 1, &allocation);
				record->committedBytes.store(allocation.sizeInBytes, std::memory_order_release);
			}

			if (exempt) {
				record->readyValue = InitializeShaderRead(*record, a_request);
				if (!record->readyValue) {
					LogOnce(loggedUpload, a_request.name, "its contents could not be transferred");
					return E_FAIL;
				}
				record->ownership = NativeResource::Ownership::Exempt;
				record->restsShaderRead.store(true, std::memory_order_release);
				a_out = std::move(record);
				return S_OK;
			}
			if (!Initialize(*record, record->resource.Get(), a_request)) {
				LogOnce(loggedUpload, a_request.name, "its initial layout or contents could not be written");
				return E_FAIL;
			}
			a_out = std::move(record);
			return S_OK;
		}

		std::shared_ptr<NativeResource> NativeState::MakeGraphOwned(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
			rhi::Format a_viewFormat, const rhi::FormatSupport& a_support, bool a_typelessDepth)
		{
			// The engine's startup textures stay host-made until the graph is up, all but the back buffer.
			if (!a_request.beforeGraph && !RenderGraphRuntime::Get().IsActive())
				return nullptr;
			const bool depthStencil = (a_request.bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
			const bool renderTarget = (a_request.bindFlags & D3D11_BIND_RENDER_TARGET) != 0;
			const bool unordered = (a_request.bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
			const char* kept = nullptr;
			if (a_request.Is1D())
				kept = "a 1D texture";
			else if (a_request.miscFlags & ~UINT(D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS))
				kept = "misc flags other than a cube or mip generation";
			else if (a_support.srvSwizzle)
				kept = "a format BasicRHI stores as another (read through a swizzle)";
			else if (a_typelessDepth)
				kept = "a typeless D3D12 depth texture";
			else if (depthStencil && (a_request.Is3D() || a_request.Slices() > 1 || renderTarget || unordered))
				kept = "a depth texture that is not one 2D slice without RTVs or UAVs";
			else if (unordered && rhi::helpers::IsSRGB(a_format))
				kept = "an sRGB texture with a UAV";
			if (kept) {
				LogHostMade(kept, a_request.name);
				return nullptr;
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
				auto texture = org::PixelBuffer::CreateShared(desc);
				texture->SetName(fmt::format("cs.native.texture.{}", record->serial));
				if (!FillImage(*record, texture->GetAPIResource(), a_request, a_dxgiFormat, a_format, a_support, VK_IMAGE_LAYOUT_GENERAL)) {
					LogHostMade("BasicRHI did not describe the image ORG made", a_request.name);
					return nullptr;
				}
				record->shape.viewFormat = a_viewFormat;
				record->resource = ::RenderGraph::ImportRawImage(Rhi(), record->image, a_request.name.c_str());
				if (!record->resource) {
					LogHostMade("the image ORG made could not be imported for the context", a_request.name);
					return nullptr;
				}
				record->graphOwned = std::move(texture);
			} catch (const std::exception& e) {
				LogHostMade(fmt::format("ORG could not make it ({})", e.what()), a_request.name);
				return nullptr;
			}
			// Through the external client, so the ledger moves it out of Undefined and tracks it after.
			if (!InitializeTracked(*record, a_request)) {
				LogOnce(loggedUpload, a_request.name, "its initial layout or contents could not be written");
				return nullptr;
			}
			record->ownership = NativeResource::Ownership::Tracked;
			NoteOwnedImage(*record);
			return record;
		}

		bool NativeState::FillImage(NativeResource& a_record, const rhi::Resource& a_resource, const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format,
			const rhi::FormatSupport& a_support, VkImageLayout a_resting)
		{
			// On D3D12 the VkImage field carries the ID3D12Resource.
			rhi::VulkanResourceInfo info{};
			void* d3d12 = nullptr;
			if (OnD3D12()) {
				d3d12 = D3D12ResourceOf(a_resource);
				if (!d3d12)
					return false;
			} else if (!rhi::vulkan::get_resource_info(a_resource, info) || !info.resource) {
				return false;
			}
			a_record.kind = NativeResource::Kind::Image;
			a_record.shape = ShapeOf(a_request, a_dxgiFormat, a_format);
			const auto& shape = a_record.shape;
			auto& image = a_record.image;
			image.image = d3d12 ? reinterpret_cast<VkImage>(d3d12) : rhi::vulkan::from_native_void<VkImage>(info.resource);
			image.type = a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? VK_IMAGE_TYPE_3D :
			             a_request.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? VK_IMAGE_TYPE_1D :
			                                                                         VK_IMAGE_TYPE_2D;
			image.format = static_cast<VkFormat>(info.nativeFormat);
			image.flags = static_cast<VkImageCreateFlags>(info.flags);
			image.extent = { shape.width, shape.height, shape.depth };
			image.mipLevels = shape.mips;
			image.arrayLayers = shape.layers;
			image.samples = VK_SAMPLE_COUNT_1_BIT;
			image.usage = static_cast<VkImageUsageFlags>(info.usage);
			image.layout = a_resting;
			image.viewType = image.type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D :
			                 a_request.IsCube()             ? (shape.layers > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) :
			                 image.type == VK_IMAGE_TYPE_1D ? (shape.layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) :
			                                                  (shape.layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
			image.viewFormat = image.format;
			// BasicRHI stores some formats as others, such as A8 as R8.
			image.components = ComponentsOf(a_support.srvSwizzle);
			image.subresourceRange = { static_cast<VkImageAspectFlags>(a_request.IsDepth() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, shape.mips, 0,
				shape.layers };
			return true;
		}

		Shape NativeState::ShapeOf(const TextureRequest& a_request, DXGI_FORMAT a_dxgiFormat, rhi::Format a_format)
		{
			Shape shape;
			shape.dimension = a_request.dimension;
			shape.format = a_format;
			shape.width = a_request.width;
			shape.height = a_request.height;
			shape.depth = a_request.Depth();
			shape.mips = a_request.MipCount();
			shape.layers = a_request.Slices();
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

		HRESULT NativeState::MakeStaging(const TextureRequest& a_request, std::shared_ptr<NativeResource>& a_out)
		{
			const DXGI_FORMAT dxgiFormat = ResolveTypeless(a_request.format, a_request.bindFlags);
			const rhi::Format format = rhi::helpers::ToRHI(dxgiFormat);
			if (format == rhi::Format::Unknown) {
				LogOnce(loggedFormat, a_request.name, fmt::format("native staging textures of DXGI format {} are not built", static_cast<int>(a_request.format)));
				return E_INVALIDARG;
			}
			auto record = std::make_shared<NativeResource>();
			record->kind = NativeResource::Kind::Staging;
			record->name = a_request.name;
			NoteRequest(*record, a_request);
			record->shape = ShapeOf(a_request, dxgiFormat, format);
			const auto& shape = record->shape;
			const uint32_t mips = shape.mips;
			record->layout.resize(shape.Subresources());
			uint64_t offset = 0;
			for (uint32_t slice = 0; slice < shape.layers; ++slice) {
				for (uint32_t mip = 0; mip < mips; ++mip) {
					auto& entry = record->layout[mip + slice * mips];
					entry.offset = offset;
					entry.rowPitch = (shape.RowBytes(shape.Width(mip)) + 255u) & ~255u;
					entry.depthPitch = entry.rowPitch * shape.Rows(shape.Height(mip));
					offset = (offset + uint64_t(entry.depthPitch) * shape.Depth(mip) + 511) & ~uint64_t(511);
				}
			}
			record->readback = (a_request.cpuAccess & D3D11_CPU_ACCESS_READ) != 0;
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
			// Whole words, so a raw view reaches the last index of an odd-sized index list.
			desc.buffer.sizeBytes = Util::AlignUp<uint64_t>(a_size, 4);
			if (!MakePlacedBuffer(a_record, desc) && (org::memory::CreateCommittedResource(Rhi(), desc, a_record.resource) != rhi::Result::Ok ||
														 !a_record.resource || !DescribeBuffer(a_record, a_record.resource.Get()))) {
				LogOnce(loggedCreate, a_record.name, "BasicRHI could not create the buffer");
				return false;
			}
			a_record.size = a_size;
			a_record.hostVisible = a_heap != rhi::HeapType::DeviceLocal;
			return true;
		}

		/** @brief A handle that keeps the placed memory, and gives it back at the end of the frame that drops it. */
		static rhi::ResourcePtr HandleOfPlaced(rhi::Device a_device, std::shared_ptr<org::memory::AllocatedResource> a_placed)
		{
			const rhi::Resource resource = a_placed->Resource();
			auto* allocated = a_placed.get();
			std::shared_ptr<void> keep(allocated, [placed = std::move(a_placed)](void*) mutable { RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(placed)); });
			return rhi::ResourcePtr(a_device, resource, nullptr, std::move(keep));
		}

		bool NativeState::MakePlacedBuffer(NativeResource& a_record, const rhi::ResourceDesc& a_desc)
		{
			constexpr uint64_t kPlacedBufferMaxBytes = 1ull << 20;
			// Only buffers with contents: a placed range is not zeroed, and the engine may draw a buffer before it fills it.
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
			auto handle = HandleOfPlaced(Rhi(), std::move(placed));
			if (!DescribeBuffer(a_record, handle.Get()))
				return refused("its placed range has no address");
			a_record.resource = std::move(handle);
			return true;
		}

		bool NativeState::MakePlacedImage(NativeResource& a_record, const rhi::ResourceDesc& a_desc)
		{
			// Streaming makes and drops engine textures all the time, and NVIDIA's driver free holds a lock that recording on every thread
			// waits for. Only images with contents, since placed memory is not zeroed. A whole copy is also a valid first use on D3D12 for
			// a texture that is neither a render nor a depth target. The pool is their own: they cannot move, so they would keep a shared block
			// from being drained. The limit is half a block.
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
			a_record.resource = HandleOfPlaced(Rhi(), std::move(placed));
			return true;
		}

		bool NativeState::DescribeBuffer(NativeResource& a_record, const rhi::Resource& a_buffer)
		{
			if (OnD3D12()) {
				uint64_t offset = 0;
				void* resource = D3D12BufferRangeOf(a_buffer, offset);
				if (!resource)
					return false;
				a_record.nativeBuffer = reinterpret_cast<std::uint64_t>(resource);
				a_record.offset = offset;
				a_record.address =
					static_cast<VkDeviceAddress>(g_device ? g_device->Rhi().GetBufferDeviceAddress({ a_buffer.GetHandle(), 0 }) : D3D12AddressOf(resource) + offset);
				a_record.usage = 0;
				return true;
			}
			rhi::VulkanResourceInfo info{};
			if (!rhi::vulkan::get_resource_info(a_buffer, info) || !info.resource)
				return false;
			a_record.nativeBuffer = reinterpret_cast<std::uint64_t>(rhi::vulkan::from_native_void<VkBuffer>(info.resource));
			a_record.offset = 0;
			a_record.address = static_cast<VkDeviceAddress>(info.deviceAddress);
			a_record.usage = static_cast<VkBufferUsageFlags>(info.usage);
			return true;
		}

		std::shared_ptr<NativeResource> NativeState::MakeUpload(uint64_t a_size)
		{
			const uint64_t bytes = (std::max)(a_size, uint64_t(1));
			return UploadRecordPool::Get().Take(bytes, [&](NativeResource& a_record, uint64_t a_capacity) {
				a_record.name = "Native::Upload";
				return MakeBufferResource(a_record, a_capacity, rhi::HeapType::Upload, false);
			});
		}

		bool Creations::Init(rhi::Device a_device, rhi::Queue a_queue)
		{
			device = a_device;
			queue = a_queue;
			lists = std::make_unique<org::CommandListPool>(device, rhi::QueueKind::Graphics);
			return device.CreateTimeline(timeline, 0, "CS native creations") == rhi::Result::Ok && timeline;
		}

		std::unique_ptr<Creations::ClearHeaps> Creations::TakeHeaps()
		{
			{
				std::lock_guard guard(lock);
				if (!freeHeaps.empty()) {
					auto heaps = std::move(freeHeaps.back());
					freeHeaps.pop_back();
					return heaps;
				}
			}
			auto heaps = std::make_unique<ClearHeaps>();
			const auto make = [&](rhi::DescriptorHeapType a_type, uint32_t a_capacity, bool a_shaderVisible, const char* a_name, rhi::DescriptorHeapPtr& a_out) {
				return device.CreateDescriptorHeap(rhi::DescriptorHeapDesc{ a_type, a_capacity, a_shaderVisible, a_name }, a_out) == rhi::Result::Ok && a_out;
			};
			const bool made = make(rhi::DescriptorHeapType::RTV, 1, false, "CS native creation RTV", heaps->rtv) &&
			                  make(rhi::DescriptorHeapType::DSV, 1, false, "CS native creation DSV", heaps->dsv) &&
			                  make(rhi::DescriptorHeapType::CbvSrvUav, Immediate::kUavsPerSlot, true, "CS native creation UAVs", heaps->uav) &&
			                  make(rhi::DescriptorHeapType::CbvSrvUav, Immediate::kUavsPerSlot, false, "CS native creation UAVs (CPU)", heaps->uavCpu);
			return made ? std::move(heaps) : nullptr;
		}

		uint64_t Creations::Submit(const std::string& a_label, bool a_clears,
			const std::function<void(rhi::CommandList&, const Immediate::Descriptors&)>& a_record, std::vector<std::shared_ptr<const void>> a_keep)
		{
			ReleaseDone();
			Submitted work;
			Immediate::Descriptors descriptors{};
			if (a_clears) {
				work.heaps = TakeHeaps();
				if (!work.heaps) {
					logger::error("[ORG native] {}: no descriptor heaps for its clear", a_label);
					return 0;
				}
				descriptors.rtv = { work.heaps->rtv->GetHandle(), 0 };
				descriptors.dsv = { work.heaps->dsv->GetHandle(), 0 };
				descriptors.uavShaderVisible = { work.heaps->uav->GetHandle(), 0 };
				descriptors.uavCpu = { work.heaps->uavCpu->GetHandle(), 0 };
			}
			work.keep = std::move(a_keep);
			work.list = lists->Request();
			auto list = work.list.list.Get();
			AnnotateUpload(list, a_label);
			BeginLabel(list, a_label);
			if (work.heaps)
				list.SetDescriptorHeaps(work.heaps->uav->GetHandle(), std::nullopt);
			a_record(list, descriptors);
			EndLabel(list);
			const bool closed = list.EndChecked() == rhi::Result::Ok;
			work.list.EndRecording();
			if (!closed) {
				logger::error("[ORG native] {}: its command list could not be closed", a_label);
				return 0;
			}
			std::lock_guard guard(lock);
			const rhi::TimelinePoint signal{ timeline->GetHandle(), value + 1 };
			rhi::SubmitDesc submit{};
			submit.signals = { &signal, 1u };
			if (const auto result = queue.Submit({ &list, 1u }, submit); result != rhi::Result::Ok) {
				logger::error("[ORG native] {}: the queue refused it ({})", a_label, rhi::ResultName(result));
				return 0;
			}
			work.value = ++value;
			submitted.push_back(std::move(work));
			return value;
		}

		bool Creations::Wait(uint64_t a_value)
		{
			if (Done(a_value))
				return true;
			org::runtime::NoteLateWait("the GPU (a new resource's contents)");
			return timeline->HostWait(a_value) == rhi::Result::Ok;
		}

		void Creations::ReleaseDone()
		{
			std::vector<Submitted> done;
			{
				std::lock_guard guard(lock);
				const uint64_t completed = timeline->GetCompletedValue();
				while (!submitted.empty() && submitted.front().value <= completed) {
					done.push_back(std::move(submitted.front()));
					submitted.pop_front();
					if (done.back().heaps)
						freeHeaps.push_back(std::move(done.back().heaps));
				}
			}
			if (done.empty())
				return;
			std::vector<std::shared_ptr<const void>> kept;
			for (auto& work : done) {
				lists->Recycle(std::move(work.list), 0);
				std::move(work.keep.begin(), work.keep.end(), std::back_inserter(kept));
			}
			// Driver frees run on the runtime's deleter thread.
			if (auto* runtime = org::Runtime::Current())
				runtime->DestroyDetached(std::make_shared<std::vector<std::shared_ptr<const void>>>(std::move(kept)), "native creations");
		}

		std::optional<NativeState::InitialData> NativeState::StageInitialData(rhi::ResourceHandle a_texture, const Shape& a_shape, const D3D11_SUBRESOURCE_DATA* a_data)
		{
			// D3D12 gives stencil a plane with its own layout, and both must start defined.
			const bool twoPlanes = OnD3D12() && (a_shape.format == rhi::Format::D24_UNorm_S8_UInt || a_shape.format == rhi::Format::R24G8_Typeless ||
													a_shape.format == rhi::Format::D32_Float_S8X24_UInt || a_shape.format == rhi::Format::R32G8X24_Typeless);
			InitialData result{ .all = { 0, a_shape.mips, 0, a_shape.layers, 0, twoPlanes ? 2u : 1u } };
			if (!a_data)
				return result;
			uint64_t offset = 0;
			for (uint32_t slice = 0; slice < a_shape.layers; ++slice) {
				for (uint32_t mip = 0; mip < a_shape.mips; ++mip) {
					rhi::FootprintRangeDesc range{};
					range.texture = a_texture;
					range.firstMip = mip;
					range.firstArraySlice = slice;
					range.baseOffset = offset;
					rhi::BufferTextureCopyFootprint copy{};
					copy.texture = a_texture;
					copy.mip = mip;
					copy.arraySlice = slice;
					const auto placed = Rhi().GetCopyableFootprints(range, &copy.footprint, 1);
					if (placed.count != 1)
						return std::nullopt;
					result.copies.push_back(copy);
					// D3D12's placement alignment.
					offset = (placed.totalBytes + range.baseOffset + 511) & ~uint64_t(511);
				}
			}
			std::byte* mapped = nullptr;
			uint64_t at = 0;
			result.upload = TextureUploadPool::Get().Take(Rhi(), (std::max)(offset, uint64_t(1)), mapped, at);
			if (!result.upload || !mapped)
				return std::nullopt;
			for (auto& copy : result.copies) {
				const auto& source = a_data[copy.mip + copy.arraySlice * a_shape.mips];
				if (!source.pSysMem)
					return std::nullopt;
				copy.buffer = (*result.upload)->GetHandle();
				copy.footprint.offset += at;
				const uint32_t rowPitch = copy.footprint.rowPitch;
				WriteSubresource(mapped, { copy.footprint.offset, rowPitch, rowPitch * a_shape.Rows(a_shape.Height(copy.mip)) }, a_shape, copy.mip, source);
			}
			return result;
		}

		void NativeState::RecordInitialize(rhi::CommandList& a_list, rhi::ResourceHandle a_texture, const InitialData& a_data, rhi::ResourceLayout a_layout,
			rhi::ResourceAccessType a_access)
		{
			rhi::TextureBarrier toCopy{};
			toCopy.texture = a_texture;
			toCopy.range = a_data.all;
			toCopy.beforeLayout = rhi::ResourceLayout::Undefined;
			toCopy.discard = true;
			if (!a_data.copies.empty()) {
				toCopy.afterSync = rhi::ResourceSyncState::Copy;
				toCopy.afterAccess = rhi::ResourceAccessType::CopyDest;
				toCopy.afterLayout = rhi::ResourceLayout::CopyDest;
				a_list.Barriers({ { &toCopy, 1 }, {}, {} });
				for (const auto& copy : a_data.copies)
					a_list.CopyBufferToTexture(copy);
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

		bool NativeState::Initialize(NativeResource& a_record, const rhi::Resource& a_texture, const TextureRequest& a_request)
		{
			const rhi::ResourceHandle handle = a_texture.GetHandle();
			const auto data = StageInitialData(handle, a_record.shape, a_request.data);
			if (!data)
				return false;
			ZeroWork zero;
			if (!a_request.data && !PrepareZero(a_record, handle, zero))
				return false;
			const std::string label = (a_request.data ? "initial contents " : "initial zeros ") + a_request.name;
			a_record.readyValue = creations.Submit(
				label, !a_request.data,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors) {
					RecordInitialize(a_list, handle, *data, rhi::ResourceLayout::Common, rhi::ResourceAccessType::Common);
					if (!a_request.data)
						RecordZero(a_list, a_descriptors, a_record, a_texture, zero, rhi::ResourceAccessType::Common, rhi::ResourceSyncState::All);
				},
				{ data->upload, zero.source });
			if (!a_request.data)
				NoteZeroed(zero);
			return a_record.readyValue != 0;
		}

		bool NativeState::InitializeTracked(NativeResource& a_record, const TextureRequest& a_request)
		{
			// Queued uploads run before the render owner's own work only. Another thread's would land after a write it makes next, so it
			// copies now.
			if (a_request.data)
				return ::FrameAnchors::IsRenderOwner() || a_request.IsDepth() ? UploadTracked(a_record, a_request) : CopyTracked(a_record, a_request);
			auto& texture = *a_record.graphOwned;
			const rhi::Resource& resource = texture.GetAPIResource();
			ZeroWork zero;
			if (!PrepareZero(a_record, resource.GetHandle(), zero))
				return false;
			const ::RenderGraph::ExternalWork::Access access{ &texture, {},
				{ rhi::ResourceAccessType::CopyDest, rhi::ResourceLayout::Common, rhi::ResourceSyncState::Copy } };
			NativeResource* const used[] = { &a_record };
			const uint64_t value = immediate.Run(
				"initial zeros " + a_request.name, { .accesses = { &access, 1 }, .used = used },
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors) {
					RecordZero(a_list, a_descriptors, a_record, resource, zero, rhi::ResourceAccessType::CopyDest, rhi::ResourceSyncState::Copy);
				},
				{ zero.source });
			NoteZeroed(zero);
			if (!value || OnD3D12() || !a_record.OnlyShadersRead())
				return value != 0;
			// No commands: the client's barrier moves the image to where its raw views expect it.
			const ::RenderGraph::ExternalWork::Access rest{ &texture, {},
				{ rhi::ResourceAccessType::ShaderResource, rhi::ResourceLayout::ShaderResource, rhi::ResourceSyncState::All } };
			return immediate.Run("initial zeros " + a_request.name + " (to shader-read)", { .accesses = { &rest, 1 }, .used = used, .bindHeaps = false },
					   [](rhi::CommandList&, const Immediate::Descriptors&) {}, {}) != 0;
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
					// Whole depth slices when one fits, else bands of whole block rows.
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

		bool NativeState::UploadTracked(NativeResource& a_record, const TextureRequest& a_request)
		{
			static std::atomic<bool> loggedService = false, loggedDepth = false;
			// The upload service's layout does not cover the stencil plane.
			if (a_request.IsDepth()) {
				LogOnce(loggedDepth, a_request.name, "a depth texture with contents is not graph-owned");
				return false;
			}
			auto* host = RenderGraphRuntime::Get().Host();
			auto* uploads = host ? org::host::GetRuntime(*host).Uploads().get() : nullptr;
			if (!uploads) {
				LogOnce(loggedService, a_request.name, "the graphs have no upload service");
				return false;
			}
			const auto& shape = a_record.shape;
			std::vector<rhi::helpers::SubresourceData> sources;
			sources.reserve(shape.Subresources());
			for (uint32_t i = 0; i < shape.Subresources(); ++i) {
				const auto& source = a_request.data[i];
				if (!source.pSysMem)
					return false;
				sources.push_back({ source.pSysMem, source.SysMemPitch, source.SysMemSlicePitch });
			}
			uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(a_record.graphOwned), shape.format, shape.width, shape.height, shape.depth,
				shape.mips, shape.layers, sources.data(), static_cast<uint32_t>(sources.size()), __FILE__, __LINE__);
			return true;
		}

		bool NativeState::CopyTracked(NativeResource& a_record, const TextureRequest& a_request)
		{
			auto& texture = *a_record.graphOwned;
			const auto data = StageInitialData(texture.GetAPIResource().GetHandle(), a_record.shape, a_request.data);
			if (!data)
				return false;
			// The layout the context's copies use (RunOp).
			const ::RenderGraph::ExternalWork::Access access{ &texture, {},
				{ rhi::ResourceAccessType::CopyDest, OnD3D12() ? rhi::ResourceLayout::Common : rhi::ResourceLayout::CopyDest, rhi::ResourceSyncState::Copy } };
			NativeResource* const used[] = { &a_record };
			const auto record = [&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
				for (const auto& copy : data->copies)
					a_list.CopyBufferToTexture(copy);
			};
			return immediate.Run("initial contents " + a_request.name, { .accesses = { &access, 1 }, .used = used }, record, { data->upload }) != 0;
		}

		uint64_t NativeState::InitializeShaderRead(NativeResource& a_record, const TextureRequest& a_request)
		{
			const rhi::ResourceHandle texture = a_record.resource->GetHandle();
			const auto data = StageInitialData(texture, a_record.shape, a_request.data);
			if (!data)
				return 0;
			return creations.Submit(
				"exempt transfer " + a_request.name, false,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
					RecordInitialize(a_list, texture, *data, rhi::ResourceLayout::ShaderResource, rhi::ResourceAccessType::ShaderResource);
				},
				{ data->upload });
		}

		/** @brief False when the buffer can't be mapped. */
		static bool WriteMapped(rhi::ResourcePtr& a_buffer, const void* a_data, uint32_t a_bytes)
		{
			void* mapped = nullptr;
			a_buffer->Map(&mapped);
			if (!mapped)
				return false;
			std::memcpy(mapped, a_data, a_bytes);
			a_buffer->Unmap(0, a_bytes);
			return true;
		}

		HRESULT NativeState::MakeBuffer(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, std::shared_ptr<NativeResource>& a_out)
		{
			const bool contents = a_data && a_data->pSysMem;
			// Upload memory takes no unordered access.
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
			const auto heap = record->readback ? rhi::HeapType::Readback : hostVisible ? rhi::HeapType::Upload :
			                                                                             rhi::HeapType::DeviceLocal;
			if (!MakeBufferResource(*record, (std::max)(a_desc.ByteWidth, 1u), heap, (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0))
				return E_OUTOFMEMORY;
			if (contents && !hostVisible) {
				record->initialData = true;
				const auto upload = MakeUpload(a_desc.ByteWidth);
				if (!upload || !WriteMapped(upload->resource, a_data->pSysMem, a_desc.ByteWidth))
					return E_OUTOFMEMORY;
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
				record->readyValue = creations.Submit(
					"initial contents " + record->name, false,
					[&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
						barriers(a_list, false);
						a_list.CopyBufferRegion(record->resource->GetHandle(), 0, upload->resource->GetHandle(), 0, a_desc.ByteWidth);
						barriers(a_list, true);
					},
					{ upload, record });
				if (!record->readyValue)
					return E_FAIL;
			}
			if (contents && hostVisible && !WriteMapped(record->resource, a_data->pSysMem, a_desc.ByteWidth))
				return E_FAIL;
			a_out = std::move(record);
			return S_OK;
		}

		HRESULT CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out)
		{
			const TextureRequest request{ ::RenderGraph::TextureShape::Of(a_desc), a_data, "Native::Texture1D" };
			return MakeTextureHandle(request, a_desc, a_out, [](const D3D11_TEXTURE1D_DESC& a_shape, Tripwire::Options a_options, ID3D11Texture1D*) { return Tripwire::CreateTexture1D(a_shape, a_options); });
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
			// Features name a texture right after they make it, before a graph can read the name.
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

		/** @brief Points a record at its texture's current image after a move. The texture keeps its identity and bindless indices. False
		*  when nothing changed. */
		bool FollowMovedImage(NativeResource& a_record, std::vector<std::pair<std::uint64_t, std::uint64_t>>* a_rekeys)
		{
			const auto texture = a_record.graphOwned;
			if (!texture)
				return false;
			const VkImage current = NativeImageOf(texture->GetAPIResource());
			const VkImage previous = a_record.image.image;
			if (!current || current == previous)
				return false;
			NativeImageInfo image = a_record.image;
			image.image = current;
			auto import = ::RenderGraph::ImportRawImage(g_device->Rhi(), image, a_record.name.c_str());
			// An import only wraps an image that exists, so this is no memory shortage. Going on would draw with an image about to be freed.
			if (!import)
				::RenderGraph::Fatal("native textures", fmt::format("{}: its texture moved, and the new image could not be imported for the context", a_record.name));
			auto old = a_record.Rebind(std::move(import), image);
			// A batch rekeys together: a record may move into an image another one left.
			if (a_rekeys)
				a_rekeys->emplace_back(reinterpret_cast<std::uint64_t>(previous), reinterpret_cast<std::uint64_t>(current));
			else
				::RenderGraph::ImageRegistry::Rekey(reinterpret_cast<std::uint64_t>(previous), reinterpret_cast<std::uint64_t>(current));
			// Work recorded before the switch may still name the old import.
			if (old)
				RenderGraphRuntime::Get().ReleaseAfterGpu(std::make_shared<rhi::ResourcePtr>(std::move(old)));
			return true;
		}
	}

	void FollowRelocations()
	{
		if (!g_device)
			return;
		const auto& journal = org::relocation::Service::Get().Journal();
		// From 0, to cover every move before the first read.
		static std::uint64_t cursor = 0;
		if (!journal.MovedInPlace(cursor))
			return;
		std::vector<org::relocation::JournalEntry> entries;
		const bool complete = journal.Read(cursor, entries);
		std::unordered_set<std::uint64_t> moved;
		for (const auto& entry : entries)
			if (!entry.replacementID)  // a replaced texture keeps its image
				moved.insert(entry.resourceID);
		std::vector<std::pair<std::uint64_t, std::uint64_t>> rekeys;
		std::vector<std::shared_ptr<NativeResource>> records;
		{
			auto& registry = GetRegistry();
			std::lock_guard guard(registry.lock);
			for (const void* live : registry.live) {
				auto* record = static_cast<NativeResource*>(const_cast<void*>(live));
				if (record->ownership != NativeResource::Ownership::Tracked)
					continue;
				const auto* texture = record->graphOwned.get();
				if (!texture || (complete && !moved.contains(texture->GetGlobalResourceID())))
					continue;
				// A record whose last reference is going waits for this lock in its destructor.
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

	std::vector<OwnImage> OwnImages()
	{
		std::vector<OwnImage> images;
		auto& registry = GetRegistry();
		std::lock_guard guard(registry.lock);
		for (const void* live : registry.live) {
			const auto& record = *static_cast<const NativeResource*>(live);
			const auto bytes = record.committedBytes.load(std::memory_order_acquire);
			if (!bytes)
				continue;
			const auto& shape = record.shape;
			// Native:: names say nothing about the image.
			const std::string name = record.debugName.empty() && !record.name.starts_with("Native::") ? record.name : record.debugName;
			images.push_back({ name,
				fmt::format("{}x{}x{} mips {} layers {} format {}", shape.width, shape.height, shape.depth, shape.mips, shape.layers, static_cast<int>(shape.format)),
				bytes });
		}
		return images;
	}
}
