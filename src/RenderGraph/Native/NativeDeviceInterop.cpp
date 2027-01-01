// Native resources handed to graphs, ports' resources and ORG textures wrapped in D3D11 handles, and texture streaming shells.

#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "Utils/D3D.h"
#include "Utils/PrivateData.h"

#include "EnginePorts/CodeCheck.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/RangePool.h>

#include <optional>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		using ::RenderGraph::DxgiFormats::FullMipCount;

		/** @brief A record that only describes an image or buffer the port keeps alive. */
		std::shared_ptr<NativeResource> MakeWrapRecord(const char* a_name)
		{
			auto record = std::make_shared<NativeResource>();
			record->name = a_name ? a_name : "Native::Wrapped";
			return record;
		}

		std::shared_ptr<NativeResource> MakeWrapRecord(const char* a_name, const D3D11_BUFFER_DESC& a_desc)
		{
			auto record = MakeWrapRecord(a_name);
			record->kind = NativeResource::Kind::Buffer;
			record->size = a_desc.ByteWidth;
			record->bufferDesc = a_desc;
			record->bindFlags = a_desc.BindFlags;
			record->d3dUsage = a_desc.Usage;
			record->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
			return record;
		}

		/** @brief Logs once each module that asks for a static buffer's memory: the first on the stack that is not Community Shaders'. */
		void NoteGeometryAsked(const NativeResource& a_record)
		{
			void* frames[32]{};
			const auto count = RtlCaptureStackBackTrace(1, static_cast<ULONG>(std::size(frames)), frames, nullptr);
			std::uintptr_t caller = 0;
			for (USHORT i = 0; i < count && !caller; ++i)
				if (const auto at = reinterpret_cast<std::uintptr_t>(frames[i]); !CodeCheck::IsOwnCode(at))
					caller = at;
			static std::mutex lock;
			static std::set<HMODULE> seen;
			const HMODULE module = CodeCheck::ModuleAt(caller);
			{
				std::lock_guard guard(lock);
				if (!seen.insert(module).second)
					return;
			}
			logger::info("[ORG native] {} asked for the memory of static geometry (first '{}', {} bytes); what it was given stays where it is while its buffer lives",
				CodeCheck::ModuleName(caller), a_record.name, a_record.size);
		}

		/** @brief Fills a static buffer's description from its range, once. */
		bool DescribeGeometry(NativeResource& a_record)
		{
			NoteGeometryAsked(a_record);
			std::lock_guard guard(a_record.graphLock);
			if (a_record.described)
				return true;
			auto range = a_record.geometry->HandOut();
			if (!NativeState::DescribeBuffer(a_record, range->Resource()->GetAPIResource()))
				return false;
			a_record.offset += range->Offset();
			a_record.address = range->Address();
			a_record.described = std::move(range);
			return true;
		}

		/** @brief The image record behind a_object. A shell gives its window's. */
		std::shared_ptr<NativeResource> ImageRecordOf(const void* a_object)
		{
			auto record = a_object ? Resolve(a_object) : nullptr;
			if (record && record->kind == NativeResource::Kind::Shell)
				record = WindowOf(*record);
			return record && record->kind == NativeResource::Kind::Image ? record : nullptr;
		}

		/** @brief The texture handle over a wrap record, which it keeps. */
		winrt::com_ptr<ID3D11Resource> WrapHandle(const std::shared_ptr<NativeResource>& a_record, const TextureRequest& a_request)
		{
			Tripwire::Options options{ .name = a_request.name, .owner = a_record };
			if (a_request.Is3D())
				return Tripwire::CreateTexture3D({ a_request.width, a_request.height, a_request.Depth(), a_request.mips, a_request.format, D3D11_USAGE_DEFAULT,
													 a_request.bindFlags, 0, a_request.miscFlags },
					std::move(options));
			if (a_request.Is1D())
				return Tripwire::CreateTexture1D({ a_request.width, a_request.mips, a_request.Slices(), a_request.format, D3D11_USAGE_DEFAULT, a_request.bindFlags, 0,
													 a_request.miscFlags },
					std::move(options));
			return Tripwire::CreateTexture2D({ a_request.width, a_request.height, a_request.mips, a_request.Slices(), a_request.format, { a_request.samples, 0 },
												 D3D11_USAGE_DEFAULT, a_request.bindFlags, 0, a_request.miscFlags },
				std::move(options));
		}

		struct Wrapped
		{
			TextureRequest request;
			std::shared_ptr<NativeResource> record;
		};

		/** @brief The record of an image to wrap (a_graph: an ORG texture's). Nothing, logged once for each of the two, when BasicRHI can't
		*  describe it. */
		std::optional<Wrapped> DescribeWrapped(const rhi::Resource& a_image, const NativeTextureWrap& a_wrap, const D3D11_SUBRESOURCE_DATA* a_data,
			const char* a_name, bool a_graph)
		{
			static std::atomic<bool> loggedFormat[2]{}, loggedDescribe[2]{};
			const char* what = a_graph ? "the ORG texture" : "the image";
			Wrapped wrapped;
			wrapped.record = MakeWrapRecord(a_name);
			wrapped.request = { ::RenderGraph::TextureShape::Of(a_wrap), a_data, wrapped.record->name };
			const auto& request = wrapped.request;
			NoteRequest(*wrapped.record, request);
			const DXGI_FORMAT dxgiFormat = ResolveTypeless(request.format, request.bindFlags);
			const rhi::Format format = rhi::helpers::ToRHI(dxgiFormat);
			rhi::FormatSupport support{};
			if (g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok) {
				LogOnce(loggedFormat[a_graph], request.name, fmt::format("BasicRHI does not know the format of {} to wrap", what));
				return std::nullopt;
			}
			if (!NativeState::FillImage(*wrapped.record, a_image, request, dxgiFormat, format, support, VK_IMAGE_LAYOUT_GENERAL)) {
				LogOnce(loggedDescribe[a_graph], request.name, fmt::format("BasicRHI did not describe {} to wrap", what));
				return std::nullopt;
			}
			return wrapped;
		}

		constexpr GUID kStreamGoneGuid = { 0x7d1e2c44, 0x9b3a, 0x4f61, { 0x8e, 0x25, 0x3c, 0x6a, 0x0b, 0x9d, 0x4f, 0x12 } };

		/** @brief Held as a shell SRV's private data, so releasing the view runs the streamer's gone callback. */
		struct StreamGoneTag
		{
			void (*gone)(std::uint64_t);
			std::uint64_t user;
			~StreamGoneTag() { gone(user); }
		};

		/** @brief Vulkan views for external commands. */
		struct ImageViews
		{
			VkDevice device = VK_NULL_HANDLE;
			PFN_vkDestroyImageView destroy = nullptr;
			std::vector<VkImageView> views;
			~ImageViews()
			{
				for (auto view : views)
					destroy(device, view, nullptr);
			}
		};

		/** @brief The native list and each image's handle, view and state. False with a_why when one is missing. */
		bool DescribeImages(rhi::CommandList& a_list, std::span<const rhi::Resource> a_handles, void*& a_nativeList, std::vector<ExternalImageInfo>& a_infos,
			ImageViews& a_views, std::string& a_why)
		{
			const bool d3d12 = OnD3D12();
			a_infos.assign(a_handles.size(), {});
			a_nativeList = nullptr;
#if defined(CS_ORG_HAS_D3D12)
			if (d3d12) {
				// Through rhi_interop.h, whose d3d12.h is not this file's.
				rhi::D3D12CmdListInfo list{};
				if (rhi::QueryNativeCmdList(a_list, rhi::RHI_IID_D3D12_STREAMLINE_CMD_LIST, &list, sizeof(list)) && list.cmdList)
					a_nativeList = list.cmdList;
				else if (rhi::QueryNativeCmdList(a_list, rhi::RHI_IID_D3D12_CMD_LIST, &list, sizeof(list)))
					a_nativeList = list.cmdList;
				for (std::size_t i = 0; i < a_infos.size(); ++i) {
					rhi::D3D12ResourceInfo native{};
					if (!rhi::QueryNativeResource(a_handles[i], rhi::RHI_IID_D3D12_RESOURCE, &native, sizeof(native)) || !native.resource) {
						a_why = fmt::format("image {} has no D3D12 resource", i);
						return false;
					}
					auto* resource = static_cast<ID3D12Resource*>(native.resource);
					const auto desc = resource->GetDesc();
					a_infos[i] = { resource, 0, 0, static_cast<std::uint32_t>(desc.Format), static_cast<std::uint32_t>(desc.Width), desc.Height, desc.MipLevels,
						desc.DepthOrArraySize, 0 };
				}
			}
#endif
			if (!d3d12) {
				const VkDevice device = rhi::vulkan::get_device(org::host::Device(*RenderGraphRuntime::Get().Host()));
				const auto getDeviceProc = rhi::vulkan::get_device_proc_addr();
				auto create = getDeviceProc ? reinterpret_cast<PFN_vkCreateImageView>(getDeviceProc(device, "vkCreateImageView")) : nullptr;
				a_views.device = device;
				a_views.destroy = getDeviceProc ? reinterpret_cast<PFN_vkDestroyImageView>(getDeviceProc(device, "vkDestroyImageView")) : nullptr;
				a_nativeList = rhi::vulkan::get_cmd_list(a_list);
				if (!create || !a_views.destroy || !a_nativeList) {
					a_why = a_nativeList ? "no vkCreateImageView" : "no native command buffer";
					return false;
				}
				for (std::size_t i = 0; i < a_infos.size(); ++i) {
					rhi::VulkanResourceInfo info{};
					if (!rhi::vulkan::get_resource_info(a_handles[i], info) || !info.resource) {
						a_why = fmt::format("image {}: its graph resource has no Vulkan image (handle valid {})", i, a_handles[i].IsValid());
						return false;
					}
					const auto format = static_cast<VkFormat>(info.nativeFormat);
					VkImageViewCreateInfo viewInfo{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
					viewInfo.image = static_cast<VkImage>(info.resource);
					viewInfo.viewType = info.arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
					viewInfo.format = format;
					const bool depth = format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
					                   format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_X8_D24_UNORM_PACK32 || format == VK_FORMAT_D16_UNORM_S8_UINT;
					viewInfo.subresourceRange = { static_cast<VkImageAspectFlags>(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, info.mipLevels, 0,
						info.arrayLayers };
					VkImageView view = VK_NULL_HANDLE;
					if (const VkResult made = create(device, &viewInfo, nullptr, &view); made != VK_SUCCESS) {
						a_why = fmt::format("image {} (VkFormat {}): vkCreateImageView failed ({})", i, static_cast<int>(format), static_cast<int>(made));
						return false;
					}
					a_views.views.push_back(view);
					a_infos[i] = { info.resource, reinterpret_cast<std::uint64_t>(view), VK_IMAGE_LAYOUT_GENERAL, info.nativeFormat, info.width, info.height, info.mipLevels,
						info.arrayLayers, info.usage };
				}
			}
			if (!a_nativeList) {
				a_why = "no native command list";
				return false;
			}
			return true;
		}
	}

	std::shared_ptr<org::ExternalTextureResource> ImmutableTextureOf(const IUnknown* a_texture, DXGI_FORMAT a_srvFormat)
	{
		const auto record = g_device ? ImageRecordOf(a_texture) : nullptr;
		if (!record || record->ownership != NativeResource::Ownership::Exempt)
			return nullptr;
		const rhi::Format asked = a_srvFormat != DXGI_FORMAT_UNKNOWN ? rhi::helpers::ToRHI(a_srvFormat) : rhi::Format::Unknown;
		std::lock_guard guard(record->graphLock);
		std::shared_ptr<org::ExternalTextureResource> made;
		if (const auto entry = ::RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(record->image.image)))
			made = std::dynamic_pointer_cast<org::ExternalTextureResource>(entry->resource);
		if (made) {
			if (asked == rhi::Format::Unknown || made->GetDescription().srvFormat == asked)
				return made;
			// Its view reads another format. No ledger follows an exempt texture, so it can have a resource per format.
			for (const auto& [format, resource] : record->exemptFormats)
				if (format == asked)
					return resource;
			// A written one is followed by its one resource's ledger.
			if (record->promoted.load(std::memory_order_acquire)) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::error("[ORG native] {}: written after creation and read in a second format ({}); the first one is used (logged once)", record->name,
						static_cast<int>(a_srvFormat));
				return made;
			}
		}
		// No graph may read it before its transfer is done.
		if (!g_device->creations.Wait(record->readyValue)) {
			logger::warn("[ORG native] {}: its transfer did not finish; not handed to the graph", record->name);
			return nullptr;
		}
		const auto& shape = record->shape;
		const bool cube = record->image.viewType == VK_IMAGE_VIEW_TYPE_CUBE || record->image.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
		const ::RenderGraph::TextureShape texture{ .dimension = shape.dimension,
			.width = shape.width,
			.height = shape.height,
			.depthOrArraySize = shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? shape.depth : shape.layers,
			.mips = shape.mips,
			.miscFlags = cube && shape.layers % 6 == 0 ? static_cast<UINT>(D3D11_RESOURCE_MISC_TEXTURECUBE) : 0u };
		const rhi::Format format = asked != rhi::Format::Unknown ? asked : shape.viewFormat;
		auto desc = ::RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, texture, { .image = format, .srv = format, .channels = 4 },
			::RenderGraph::ImageEntries::PerMip);
		desc.initialLayout = rhi::ResourceLayout::ShaderResource;
		const std::string id = made ? fmt::format("cs.native.texture.{}.format{}", record->serial, static_cast<int>(a_srvFormat)) : fmt::format("cs.native.texture.{}", record->serial);
		auto image = ::RenderGraph::ImportRawImage(g_device->Rhi(), record->image, id.c_str());
		if (!image) {
			logger::warn("[ORG native] {}: could not be imported as an exempt graph texture", record->name);
			return nullptr;
		}
		std::shared_ptr<org::ExternalTextureResource> resource;
		try {
			resource = org::ExternalTextureResource::CreateShared(std::move(image), desc, false);
			resource->SetName(id);
			// A promoted texture is tracked from the start.
			if (!record->promoted.load(std::memory_order_acquire))
				resource->SetGraphOwnership(org::Resource::GraphOwnership::ExternalImmutableShaderResource);
		} catch (const std::exception& e) {
			logger::warn("[ORG native] {}: could not be made an exempt graph texture: {}", record->name, e.what());
			return nullptr;
		}
		if (made) {
			record->exemptFormats.emplace_back(asked, resource);
			return resource;
		}
		record->exemptResource = std::move(resource);
		// Registered so a read-only import finds this resource.
		::RenderGraph::ImageRegistry::Register(reinterpret_cast<std::uint64_t>(record->image.image),
			{ record->exemptResource, nullptr, std::make_shared<const org::TextureDescription>(desc), "native", id, ::RenderGraph::ImageRegistry::Kind::Made });
		return record->exemptResource;
	}

	std::shared_ptr<org::ExternalTextureResource> PromotedTextureOf(const IUnknown* a_object)
	{
		const auto record = g_device ? ImageRecordOf(a_object) : nullptr;
		if (!record || record->ownership != NativeResource::Ownership::Exempt || !record->promoted.load(std::memory_order_acquire))
			return nullptr;
		// ImmutableTextureOf would wait. Until then the texture still rests untracked in shader-read, for readers on the graphics queue.
		if (!g_device->creations.Done(record->readyValue))
			return nullptr;
		return ImmutableTextureOf(a_object, DXGI_FORMAT_UNKNOWN);
	}

	bool IsTrackedTexture(const IUnknown* a_object)
	{
		const auto record = g_device ? ImageRecordOf(a_object) : nullptr;
		return record && record->ownership != NativeResource::Ownership::Exempt;
	}

	bool DescribeFacts(const void* a_object, ResourceFacts& a_out)
	{
		auto record = a_object ? Resolve(a_object) : nullptr;
		if (record && record->kind == NativeResource::Kind::Shell) {
			record = WindowOf(*record);  // shaders read the window
			a_out.streamed = true;
		}
		if (!record)
			return false;
		a_out.serial = record->serial;
		a_out.bindFlags = record->bindFlags;
		a_out.usage = static_cast<std::uint32_t>(record->d3dUsage);
		a_out.dimension = static_cast<std::uint32_t>(record->dimension);
		a_out.initialData = record->initialData;
		a_out.written = record->written.load(std::memory_order_relaxed);
		a_out.ownership = static_cast<std::uint8_t>(record->ownership.load());
		a_out.promoted = record->promoted.load(std::memory_order_relaxed);
		a_out.graphOwned = record->graphOwned != nullptr;
		if (record->kind == NativeResource::Kind::Image) {
			a_out.storedFormat = static_cast<std::uint32_t>(record->image.format);
			a_out.viewFormat = static_cast<std::uint32_t>(record->image.viewFormat);
			const auto& c = record->image.components;
			a_out.components = static_cast<std::uint32_t>(c.r) | static_cast<std::uint32_t>(c.g) << 8 | static_cast<std::uint32_t>(c.b) << 16 |
			                   static_cast<std::uint32_t>(c.a) << 24;
		}
		return true;
	}

	bool ContentsReady(const IUnknown* a_object)
	{
		const auto record = g_device ? Resolve(a_object) : nullptr;
		return !record || g_device->creations.Done(record->readyValue);
	}

	bool DescribeResource(const IUnknown* a_object, NativeResourceInfo& a_info)
	{
		// An engine target kept without memory.
		if (Tripwire::IsUnbacked(a_object)) {
			const auto name = Tripwire::Describe(a_object).name;
			::RenderGraph::Frame::Driver::NoteUnbackedUse(name,
				fmt::format("an import (DescribeResource) of \"{}\", an engine target the set keeps without memory (Engine/Targets/EngineTargetSet.cpp lists no user of it)",
					name));
			return false;
		}
		const auto record = Resolve(a_object);
		if (!record)
			return false;
		if (record->kind == NativeResource::Kind::Shell) {
			const auto window = record->Window();
			return window && DescribeResource(window.get(), a_info);
		}
		a_info = {};
		// Its reader may be on another queue. An exempt texture waits in ImmutableTextureOf.
		if (record->ownership != NativeResource::Ownership::Exempt && !g_device->creations.Wait(record->readyValue))
			return false;
		if (record->kind == NativeResource::Kind::Buffer) {
			if (record->geometry && !DescribeGeometry(*record))
				return false;
			record->graphShared.store(true, std::memory_order_release);  // CPU accesses wait for the graph's work from now on
			a_info.kind = NativeResourceKind::Buffer;
			a_info.buffer = { record->nativeBuffer, record->offset, record->size, record->address, record->usage };
			return true;
		}
		if (record->kind != NativeResource::Kind::Image)
			return false;
		a_info.kind = NativeResourceKind::Image;
		{
			// Only a tracked texture moves to another image. An exempt one's lock can be held during a wait (ImmutableTextureOf).
			std::unique_lock guard(record->graphLock, std::defer_lock);
			if (record->ownership == NativeResource::Ownership::Tracked)
				guard.lock();
			a_info.image = record->image;
		}
		// An SRV is described with its own mips and slices, and only the depth aspect of a depth image.
		if (Tripwire::KindOf(a_object) == Tripwire::Kind::ShaderResourceView) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			static_cast<ID3D11ShaderResourceView*>(const_cast<IUnknown*>(a_object))->GetDesc(&view);
			auto& range = a_info.image.subresourceRange;
			range.aspectMask = record->shape.copyAspect;
			// Cubes, 3D and 1D views cover the whole image.
			const bool array = view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			if (array || view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
				const auto slices = array ? view.Texture2DArray : D3D11_TEX2D_ARRAY_SRV{ view.Texture2D.MostDetailedMip, view.Texture2D.MipLevels, 0, 1 };
				range.baseMipLevel = slices.MostDetailedMip;
				range.levelCount = slices.MipLevels == UINT(-1) ? record->shape.mips - range.baseMipLevel : slices.MipLevels;
				range.baseArrayLayer = slices.FirstArraySlice;
				range.layerCount = slices.ArraySize;
				a_info.image.viewType = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
			}
		}
		return true;
	}

	std::string WhyNotDescribed(const IUnknown* a_object)
	{
		if (!a_object)
			return "there is no object";
		if (Tripwire::IsUnbacked(a_object))
			return "it is an engine target kept without memory";
		const auto record = Resolve(a_object);
		if (!record) {
			// The vtable's module says whose object it is.
			if (!Tripwire::IsHandle(a_object))
				return fmt::format("native did not make it (an object of {})", CodeCheck::ModuleName(*reinterpret_cast<const std::uintptr_t*>(a_object)));
			return fmt::format("its handle \"{}\" {}", Tripwire::Describe(a_object).name,
				Tripwire::OwnerOf(a_object) ? "has an owner that is not a live native resource" : "has no native resource behind it");
		}
		switch (record->kind) {
		case NativeResource::Kind::Shell:
			{
				const auto window = record->Window();
				return window ? "it is a streamed texture's shell, and of its window: " + WhyNotDescribed(window.get()) :
				                "it is a streamed texture's shell with no window set";
			}
		case NativeResource::Kind::Staging:
			return fmt::format("\"{}\" is a staging resource, which shaders cannot read", record->name);
		case NativeResource::Kind::Buffer:
			return fmt::format("\"{}\" is a buffer whose memory could not be described", record->name);
		default:
			return fmt::format("\"{}\" can be described now, so its state changed since", record->name);
		}
	}

	winrt::com_ptr<ID3D11Resource> WrapTexture(const rhi::Resource& a_image, const NativeTextureWrap& a_wrap, NativeResourceInfo& a_info,
		const char* a_name, const D3D11_SUBRESOURCE_DATA* a_data, WrapFlags a_flags)
	{
		if (!g_device)
			return nullptr;
		const bool deferred = a_flags == WrapFlags::DeferInitialize;
		// Deferred contents come from the graph.
		if (deferred && a_data) {
			static std::atomic<bool> logged = false;
			LogOnce(logged, a_name ? a_name : "Native::Wrapped", "a deferred wrap was given initial data, which it cannot upload");
			return nullptr;
		}
		const auto wrapped = DescribeWrapped(a_image, a_wrap, a_data, a_name, false);
		if (!wrapped)
			return nullptr;
		const auto& [request, record] = *wrapped;
		// Zeroed without data, as D3D11 does. A deferred wrap leaves it to the graph.
		if (!deferred && !g_device->Initialize(*record, a_image, request)) {
			static std::atomic<bool> loggedInitialize = false;
			LogOnce(loggedInitialize, request.name, "the image to wrap could not be moved into GENERAL or given its contents");
			return nullptr;
		}
		// The caller may use the image on any queue at once, unless it said that it asks first.
		if (!deferred && a_flags != WrapFlags::ReadyLater && !g_device->creations.Wait(record->readyValue))
			return nullptr;
		a_info = { .kind = NativeResourceKind::Image, .image = record->image };
		return WrapHandle(record, request);
	}

	bool CanWrapGraphTexture(DXGI_FORMAT a_format, UINT a_bindFlags, std::string& a_why)
	{
		if (!g_device) {
			a_why = "native is not active";
			return false;
		}
		const rhi::Format format = rhi::helpers::ToRHI(ResolveTypeless(a_format, a_bindFlags));
		rhi::FormatSupport support{};
		if (format == rhi::Format::Unknown || g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok) {
			a_why = fmt::format("BasicRHI has no format for {}", Util::FormatName(a_format));
			return false;
		}
		// Render graph views have no swizzle.
		if (support.srvSwizzle) {
			a_why = fmt::format("{} needs a channel swizzle, which render graph textures do not support here", Util::FormatName(a_format));
			return false;
		}
		return true;
	}

	winrt::com_ptr<ID3D11Resource> WrapGraphTexture(const std::shared_ptr<org::PixelBuffer>& a_texture, const NativeTextureWrap& a_wrap,
		NativeResourceInfo& a_info, const char* a_name, WrapFlags a_flags)
	{
		if (!g_device || !a_texture)
			return nullptr;
		// The texture may move. FollowRelocations points the record at the new image, which ORG leaves in Common.
		const bool deferred = a_flags == WrapFlags::DeferInitialize;
		const auto wrapped = DescribeWrapped(a_texture->GetAPIResource(), a_wrap, nullptr, a_name, true);
		if (!wrapped)
			return nullptr;
		const auto& [request, record] = *wrapped;
		static std::atomic<bool> loggedImport = false, loggedInitialize = false;
		// For work outside the ledgers, which name their own handle.
		record->resource = ::RenderGraph::ImportRawImage(g_device->Rhi(), record->image, request.name.c_str());
		if (!record->resource) {
			LogOnce(loggedImport, request.name, "the ORG texture's image could not be imported for the context");
			return nullptr;
		}
		record->graphOwned = a_texture;
		record->ownership = NativeResource::Ownership::Tracked;
		if (!deferred) {
			// Registered so the first contents go through the ledger. The caller registers it again with its slot.
			NoteOwnedImage(*record);
			if (!g_device->InitializeTracked(*record, request)) {
				LogOnce(loggedInitialize, request.name, "the ORG texture's first layout could not be written");
				return nullptr;
			}
		}
		a_info = { .kind = NativeResourceKind::Image, .image = record->image };
		return WrapHandle(record, request);
	}

	std::uint64_t FollowGraphTexture(const IUnknown* a_texture)
	{
		const auto record = g_device && a_texture ? Resolve(a_texture) : nullptr;
		if (!record || record->kind != NativeResource::Kind::Image || record->ownership != NativeResource::Ownership::Tracked || !record->graphOwned)
			return 0;
		(void)FollowMovedImage(*record);
		std::lock_guard guard(record->graphLock);
		return reinterpret_cast<std::uint64_t>(record->image.image);
	}

	winrt::com_ptr<ID3D11Buffer> WrapGeometry(std::shared_ptr<org::RangeItem> a_item, const D3D11_BUFFER_DESC& a_desc, const char* a_name)
	{
		if (!g_device || !a_item)
			return nullptr;
		const auto record = MakeWrapRecord(a_name, a_desc);
		record->geometry = a_item;
		return Tripwire::CreateBuffer(a_desc, { .name = record->name, .owner = record, .geometry = std::move(a_item) });
	}

	bool CreateStreamShell(const D3D11_TEXTURE2D_DESC& a_desc, ID3D11Texture2D** a_texture, ID3D11ShaderResourceView** a_view)
	{
		auto* const device = Tripwire::EngineDevice();
		if (!device || !a_texture || !a_view)
			return false;
		*a_texture = nullptr;
		*a_view = nullptr;
		auto record = std::make_shared<NativeResource>();
		record->kind = NativeResource::Kind::Shell;
		record->name = "Native::StreamShell";
		D3D11_TEXTURE2D_DESC desc = a_desc;
		if (!desc.MipLevels)
			desc.MipLevels = FullMipCount(desc.Width, desc.Height, 1);
		auto texture = Tripwire::CreateTexture2D(desc, { .name = record->name, .owner = record });
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		if (!texture || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, view.put())) || !view)
			return false;
		*a_texture = texture.detach();
		*a_view = view.detach();
		return true;
	}

	HRESULT StreamEnableView(ID3D11ShaderResourceView* a_shell, void (*a_gone)(std::uint64_t), std::uint64_t a_user)
	{
		const auto record = Resolve(a_shell);
		if (!record || record->kind != NativeResource::Kind::Shell)
			return E_FAIL;
		{
			std::lock_guard guard(record->windowLock);
			if (std::exchange(record->streamEnabled, true))
				return E_FAIL;  // already enabled
		}
		return Util::PrivateData<StreamGoneTag>::Make(a_gone, a_user)->Attach(a_shell, kStreamGoneGuid);
	}

	void StreamSetWindow(ID3D11ShaderResourceView* a_shell, ID3D11ShaderResourceView* a_window)
	{
		if (const auto record = Resolve(a_shell); record && record->kind == NativeResource::Kind::Shell) {
			std::lock_guard guard(record->windowLock);
			record->window.copy_from(a_window);
		}
	}

	bool DescribeForCommands(rhi::CommandList& a_list, const std::string& a_work, std::span<const rhi::Resource> a_images, void*& a_nativeList, std::vector<ExternalImageInfo>& a_infos,
		std::shared_ptr<const void>& a_views, std::string& a_why)
	{
		if (!RenderGraphRuntime::Get().Host()) {
			a_why = "no render graph host";
			return false;
		}
		auto views = std::make_shared<ImageViews>();
		const bool described = DescribeImages(a_list, a_images, a_nativeList, a_infos, *views, a_why);
		a_views = std::move(views);
		if (described && rhi::notes::For(a_list)) {
			std::vector<rhi::ResourceHandle> touched;
			for (const auto& image : a_images)
				touched.push_back(image.GetHandle());
			rhi::notes::Opaque(a_list, a_work.c_str(), { touched.data(), static_cast<std::uint32_t>(touched.size()) });
		}
		return described;
	}
}
