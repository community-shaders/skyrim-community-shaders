// Interop with graphs and ports: describing native resources for imports (DescribeResource, DescribeFacts), exempt textures
// as graph resources, native handles over a port's BasicRHI resources and over ORG textures, texture streaming shells, and
// native images for vendor SDK commands.

#include "Utils/D3D.h"
#include "RenderGraph/Native/NativeDeviceInternal.h"

#include "EnginePorts/CodeCheck.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/RangePool.h>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		using ::RenderGraph::DxgiFormats::FullMipCount;

		// ---- Wrapping a port's BasicRHI resources ----------------------------------------------------------------------------

		/** @brief A record that only describes an image or buffer the port keeps alive. */
		std::shared_ptr<NativeResource> MakeWrapRecord(const char* a_name)
		{
			auto record = std::make_shared<NativeResource>();
			record->name = a_name ? a_name : "Native::Wrapped";
			return record;
		}

		/** @brief Who asked for a static buffer's memory: the first module on the stack that is not Community Shaders'. Logged once each. */
		void NoteGeometryAsked(const NativeResource& a_record)
		{
			void* frames[32]{};
			const auto count = RtlCaptureStackBackTrace(1, static_cast<ULONG>(std::size(frames)), frames, nullptr);
			std::uintptr_t caller = 0;
			for (USHORT i = 0; i < count && !caller; ++i)
				if (const auto at = reinterpret_cast<std::uintptr_t>(frames[i]); !CodeCheck::InModule(at, CodeCheck::OwnModule()))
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

		/** @brief Fills a static buffer's description from its object's range, once. False when it cannot be described. */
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

		/** @brief The texture handle over a wrap record, in the request's dimension. The handle keeps the record. */
		winrt::com_ptr<ID3D11Resource> WrapHandle(const std::shared_ptr<NativeResource>& a_record, const TextureRequest& a_request, uint32_t a_depth, uint32_t a_layers)
		{
			Tripwire::Options options;
			options.name = a_request.name;
			options.owner = a_record;
			winrt::com_ptr<ID3D11Resource> result;
			switch (a_request.dimension) {
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				{
					const D3D11_TEXTURE3D_DESC desc{ a_request.width, a_request.height, a_depth, a_request.mips, a_request.format, D3D11_USAGE_DEFAULT,
						a_request.bindFlags, 0, a_request.miscFlags };
					result.copy_from(Tripwire::CreateTexture3D(desc, std::move(options)).get());
					break;
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				{
					const D3D11_TEXTURE1D_DESC desc{ a_request.width, a_request.mips, a_layers, a_request.format, D3D11_USAGE_DEFAULT, a_request.bindFlags, 0,
						a_request.miscFlags };
					result.copy_from(Tripwire::CreateTexture1D(desc, std::move(options)).get());
					break;
				}
			default:
				{
					const D3D11_TEXTURE2D_DESC desc{ a_request.width, a_request.height, a_request.mips, a_layers, a_request.format, { a_request.samples, 0 },
						D3D11_USAGE_DEFAULT, a_request.bindFlags, 0, a_request.miscFlags };
					result.copy_from(Tripwire::CreateTexture2D(desc, std::move(options)).get());
					break;
				}
			}
			return result;
		}

		/** @brief A wrap's request: the texture as D3D11 describes it, with no CPU access. */
		TextureRequest WrapRequestOf(const DxvkOrgInteropTextureWrap& a_wrap, const D3D11_SUBRESOURCE_DATA* a_data, const char* a_name)
		{
			return { ::RenderGraph::TextureShape::Of(a_wrap), a_data, a_name ? a_name : "Native::Wrapped" };
		}

		// Private-data slot for a shell SRV's gone tag.
		constexpr GUID kStreamGoneGuid = { 0x7d1e2c44, 0x9b3a, 0x4f61, { 0x8e, 0x25, 0x3c, 0x6a, 0x0b, 0x9d, 0x4f, 0x12 } };

		/** @brief Held as a shell SRV's private data. Releasing the view runs the streamer's gone callback. */
		class StreamGoneTag final : public IUnknown
		{
		public:
			StreamGoneTag(void(__stdcall* a_gone)(std::uint64_t), std::uint64_t a_user) :
				gone(a_gone), user(a_user) {}
			~StreamGoneTag()
			{
				if (gone)
					gone(user);
			}
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown)) {
					AddRef();
					*a_out = static_cast<IUnknown*>(this);
					return S_OK;
				}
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

		private:
			std::atomic<ULONG> refs{ 1 };
			void(__stdcall* gone)(std::uint64_t) = nullptr;
			std::uint64_t user = 0;
		};

		/** @brief Vulkan views for external commands, destroyed with their last owner once the GPU is past them. */
		struct ImageViews
		{
			VkDevice device = VK_NULL_HANDLE;
			PFN_vkDestroyImageView destroy = nullptr;
			std::vector<VkImageView> views;
			~ImageViews()
			{
				for (auto view : views)
					if (view && destroy)
						destroy(device, view, nullptr);
			}
		};

		/** @brief The native list and each image's handle, view and state for external commands. False with a_why when one is missing. */
		bool DescribeImages(rhi::CommandList& a_list, std::span<const rhi::Resource> a_handles, std::span<const std::uint64_t> a_states,
			std::span<const std::string> a_names, void*& a_nativeList, std::vector<ExternalImageInfo>& a_infos, ImageViews& a_views, std::string& a_why)
		{
			const bool d3d12 = OnD3D12();
			a_infos.assign(a_handles.size(), {});
			a_nativeList = nullptr;
			const auto nameOf = [&](std::size_t a_index) { return a_index < a_names.size() ? a_names[a_index] : fmt::format("image {}", a_index); };
#if defined(CS_ORG_HAS_D3D12)
			if (d3d12) {
				// Use rhi_interop.h's getters because that header's d3d12.h is not this file's.
				rhi::D3D12CmdListInfo list{};
				if (rhi::QueryNativeCmdList(a_list, rhi::RHI_IID_D3D12_STREAMLINE_CMD_LIST, &list, sizeof(list)) && list.cmdList)
					a_nativeList = list.cmdList;
				else if (rhi::QueryNativeCmdList(a_list, rhi::RHI_IID_D3D12_CMD_LIST, &list, sizeof(list)))
					a_nativeList = list.cmdList;
				for (std::size_t i = 0; i < a_infos.size(); ++i) {
					rhi::D3D12ResourceInfo native{};
					if (!rhi::QueryNativeResource(a_handles[i], rhi::RHI_IID_D3D12_RESOURCE, &native, sizeof(native)) || !native.resource) {
						a_why = fmt::format("'{}' has no D3D12 resource", nameOf(i));
						return false;
					}
					auto* resource = static_cast<ID3D12Resource*>(native.resource);
					const auto desc = resource->GetDesc();
					a_infos[i] = { resource, 0, a_states[i], static_cast<std::uint32_t>(desc.Format), static_cast<std::uint32_t>(desc.Width), desc.Height, desc.MipLevels,
						desc.DepthOrArraySize, 0 };
				}
			}
#endif
			if (!d3d12) {
				// Native mode's own device, or in guest mode the one over DXVK's VkDevice.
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
						a_why = fmt::format("image {} ('{}'): its graph resource has no Vulkan image (handle valid {})", i, nameOf(i), a_handles[i].IsValid());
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
						a_why = fmt::format("image {} ('{}', VkFormat {}): vkCreateImageView failed ({})", i, nameOf(i), static_cast<int>(format), static_cast<int>(made));
						return false;
					}
					a_views.views.push_back(view);
					a_infos[i] = { info.resource, reinterpret_cast<std::uint64_t>(view), a_states[i], info.nativeFormat, info.width, info.height, info.mipLevels,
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
		// Made on the first call, and found through the registry after it.
		std::shared_ptr<org::ExternalTextureResource> made;
		if (const auto entry = ::RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(record->image.image)))
			made = std::dynamic_pointer_cast<org::ExternalTextureResource>(entry->resource);
		if (made) {
			if (asked == rhi::Format::Unknown || made->GetDescription().srvFormat == asked)
				return made;
			// Its view reads the texels in another format. No ledger follows an exempt texture, so it can have a resource per format.
			for (const auto& [format, resource] : record->exemptFormats)
				if (format == asked)
					return resource;
			// A written one is followed by the ledger of its one resource.
			if (record->promoted.load(std::memory_order_acquire)) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::error("[ORG native] {}: written after creation and read in a second format ({}); the first one is used (logged once)", record->name,
						static_cast<int>(a_srvFormat));
				return made;
			}
		}
		// No graph may read it before its transfer is done.
		if (!g_device->immediate.Wait(record->readyValue)) {
			logger::warn("[ORG native] {}: its transfer did not finish; not handed to the graph", record->name);
			return nullptr;
		}
		const auto& shape = record->shape;
		const bool cube = record->image.viewType == VK_IMAGE_VIEW_TYPE_CUBE || record->image.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
		::RenderGraph::TextureShape texture;
		texture.dimension = shape.dimension;
		texture.width = shape.width;
		texture.height = shape.height;
		texture.depthOrArraySize = shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? shape.depth : shape.layers;
		texture.mips = shape.mips;
		texture.miscFlags = cube && shape.layers % 6 == 0 ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0u;
		::RenderGraph::TextureViews views;
		views.image = asked != rhi::Format::Unknown ? asked : shape.viewFormat;
		views.srv = views.image;
		views.channels = 4;
		auto desc = ::RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, texture, views, ::RenderGraph::ImageEntries::PerMip);
		desc.initialLayout = rhi::ResourceLayout::ShaderResource;
		const std::string id = made ? fmt::format("cs.native.texture.{}.format{}", record->serial, static_cast<int>(a_srvFormat)) : fmt::format("cs.native.texture.{}", record->serial);
		auto image = ::RenderGraph::ImportDxvkImage(g_device->Rhi(), record->image, id.c_str());
		if (!image) {
			logger::warn("[ORG native] {}: could not be imported as an exempt graph texture", record->name);
			return nullptr;
		}
		std::shared_ptr<org::ExternalTextureResource> resource;
		try {
			resource = org::ExternalTextureResource::CreateShared(std::move(image), desc, false);
			resource->SetName(id);
			// A texture already promoted is tracked from the start, with shader-read as its home.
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
		// Registered so a read-only import returns this resource instead of importing the image again.
		::RenderGraph::ImageRegistry::Register(reinterpret_cast<std::uint64_t>(record->image.image),
			{ record->exemptResource, nullptr, std::make_shared<const org::TextureDescription>(desc), "native", id, ::RenderGraph::ImageRegistry::Kind::Made });
		return record->exemptResource;
	}

	std::shared_ptr<org::ExternalTextureResource> PromotedTextureOf(const IUnknown* a_object)
	{
		const auto record = g_device ? ImageRecordOf(a_object) : nullptr;
		if (!record || record->ownership != NativeResource::Ownership::Exempt || !record->promoted.load(std::memory_order_acquire))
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
			// A shell has no storage. Shaders read its window, so the window is described.
			record = WindowOf(*record);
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
		a_out.ownership = static_cast<std::uint8_t>(record->ownership);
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

	bool DescribeResource(const IUnknown* a_object, DxvkOrgInteropResourceInfo& a_info)
	{
		// An engine target the set keeps without memory is a tripwire unbacked handle, as in guest mode. No graph may import one.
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
		// A shell is read through its window, as DXVK's binds read it.
		if (record->kind == NativeResource::Kind::Shell) {
			winrt::com_ptr<ID3D11ShaderResourceView> window;
			{
				std::lock_guard guard(record->windowLock);
				window = record->window;
			}
			return window && DescribeResource(window.get(), a_info);
		}
		a_info = {};
		a_info.version = DXVK_ORG_INTEROP_VERSION;
		if (record->kind == NativeResource::Kind::Buffer) {
			if (record->geometry && !DescribeGeometry(*record))
				return false;
			// From now on a CPU access waits for the graph's work.
			record->graphShared.store(true, std::memory_order_release);
			a_info.kind = DXVK_ORG_INTEROP_RESOURCE_BUFFER;
			a_info.buffer = { record->vkBuffer, record->offset, record->size, record->address, record->usage };
			return true;
		}
		if (record->kind != NativeResource::Kind::Image)
			return false;
		a_info.kind = DXVK_ORG_INTEROP_RESOURCE_IMAGE;
		a_info.image = record->image;
		// An SRV is described with its mips and slices, and only the depth aspect for a depth image, as DXVK does.
		if (Tripwire::KindOf(a_object) == Tripwire::Kind::ShaderResourceView) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			static_cast<ID3D11ShaderResourceView*>(const_cast<IUnknown*>(a_object))->GetDesc(&view);
			auto& range = a_info.image.subresourceRange;
			range.aspectMask = record->shape.copyAspect;
			switch (view.ViewDimension) {
			case D3D11_SRV_DIMENSION_TEXTURE2D:
				range.baseMipLevel = view.Texture2D.MostDetailedMip;
				range.levelCount = view.Texture2D.MipLevels == UINT(-1) ? record->shape.mips - range.baseMipLevel : view.Texture2D.MipLevels;
				range.baseArrayLayer = 0;
				range.layerCount = 1;
				a_info.image.viewType = VK_IMAGE_VIEW_TYPE_2D;
				break;
			case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
				range.baseMipLevel = view.Texture2DArray.MostDetailedMip;
				range.levelCount = view.Texture2DArray.MipLevels == UINT(-1) ? record->shape.mips - range.baseMipLevel : view.Texture2DArray.MipLevels;
				range.baseArrayLayer = view.Texture2DArray.FirstArraySlice;
				range.layerCount = view.Texture2DArray.ArraySize;
				a_info.image.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
				break;
			default:
				break;  // cubes, 3D and 1D views cover the whole image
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
			// Its vtable's module says whose object it is: another D3D11 device's, or a plugin's wrapper.
			if (!Tripwire::IsHandle(a_object))
				return fmt::format("native mode did not make it (an object of {})", CodeCheck::ModuleName(*reinterpret_cast<const std::uintptr_t*>(a_object)));
			return fmt::format("its handle \"{}\" {}", Tripwire::Describe(a_object).name,
				Tripwire::OwnerOf(a_object) ? "has an owner that is not a live native resource" : "has no native resource behind it");
		}
		switch (record->kind) {
		case NativeResource::Kind::Shell:
			{
				winrt::com_ptr<ID3D11ShaderResourceView> window;
				{
					std::lock_guard guard(record->windowLock);
					window = record->window;
				}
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

	winrt::com_ptr<ID3D11Resource> WrapTexture(const rhi::Resource& a_image, const DxvkOrgInteropTextureWrap& a_wrap, DxvkOrgInteropResourceInfo& a_info,
		const char* a_name, const D3D11_SUBRESOURCE_DATA* a_data, WrapFlags a_flags)
	{
		if (!g_device)
			return nullptr;
		const bool deferred = a_flags == WrapFlags::DeferInitialize;
		// Deferred contents come from the version's birth on the graph, so there is nothing to upload here.
		if (deferred && a_data) {
			static std::atomic<bool> logged = false;
			LogOnce(logged, a_name ? a_name : "Native::Wrapped", "a deferred wrap was given initial data, which it cannot upload");
			return nullptr;
		}
		const auto dimension = static_cast<D3D11_RESOURCE_DIMENSION>(a_wrap.dimension);
		const TextureRequest request = WrapRequestOf(a_wrap, a_data, a_name);
		const DXGI_FORMAT dxgiFormat = ResolveTypeless(request.format, request.bindFlags);
		const rhi::Format format = rhi::helpers::ToRHI(dxgiFormat);
		const uint32_t depth = dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? request.depthOrArraySize : 1;
		const uint32_t layers = dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? 1 : request.depthOrArraySize;
		auto record = MakeWrapRecord(a_name);
		NoteRequest(*record, request);
		static std::atomic<bool> loggedDescribe = false, loggedInitialize = false, loggedFormat = false;
		rhi::FormatSupport support{};
		if (g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok) {
			LogOnce(loggedFormat, request.name, "BasicRHI does not know the format of the image to wrap");
			return nullptr;
		}
		if (!NativeState::FillImage(*record, a_image, request, dxgiFormat, format, support, request.mips, layers, depth, VK_IMAGE_LAYOUT_GENERAL)) {
			LogOnce(loggedDescribe, request.name, "BasicRHI did not describe the image to wrap");
			return nullptr;
		}
		// Zeroed when there is no data, as DXVK's wrap does. A deferred wrap leaves both to the graph (WrapFlags::DeferInitialize).
		if (!deferred && !g_device->Initialize(*record, a_image, request, format, request.mips, layers, depth)) {
			LogOnce(loggedInitialize, request.name, "the image to wrap could not be moved into GENERAL or given its contents");
			return nullptr;
		}
		a_info = {};
		a_info.version = DXVK_ORG_INTEROP_VERSION;
		a_info.kind = DXVK_ORG_INTEROP_RESOURCE_IMAGE;
		a_info.image = record->image;
		return WrapHandle(record, request, depth, layers);
	}

	bool CanWrapGraphTexture(DXGI_FORMAT a_format, UINT a_bindFlags, std::string& a_why)
	{
		if (!g_device) {
			a_why = "native mode is not active";
			return false;
		}
		const rhi::Format format = rhi::helpers::ToRHI(ResolveTypeless(a_format, a_bindFlags));
		rhi::FormatSupport support{};
		if (format == rhi::Format::Unknown || g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok) {
			a_why = fmt::format("BasicRHI has no format for {}", Util::FormatName(a_format));
			return false;
		}
		// The record's views would need a swizzle the ORG texture's views do not have (as MakeGraphOwned keeps such textures host-made).
		if (support.srvSwizzle) {
			a_why = fmt::format("{} needs a channel swizzle, which render graph textures do not support here", Util::FormatName(a_format));
			return false;
		}
		return true;
	}

	winrt::com_ptr<ID3D11Resource> WrapGraphTexture(const std::shared_ptr<org::PixelBuffer>& a_texture, const DxvkOrgInteropTextureWrap& a_wrap,
		DxvkOrgInteropResourceInfo& a_info, const char* a_name, WrapFlags a_flags)
	{
		if (!g_device || !a_texture)
			return nullptr;
		// The texture may move (callers pin those that must not): ORG's mover leaves the new image in Common, as the
		// record's users take it, and FollowGraphTextures points the record at it. Frame placement places it again; that too is
		// followed every frame.
		const bool deferred = a_flags == WrapFlags::DeferInitialize;
		const auto dimension = static_cast<D3D11_RESOURCE_DIMENSION>(a_wrap.dimension);
		const TextureRequest request = WrapRequestOf(a_wrap, nullptr, a_name);
		const DXGI_FORMAT dxgiFormat = ResolveTypeless(request.format, request.bindFlags);
		const rhi::Format format = rhi::helpers::ToRHI(dxgiFormat);
		const uint32_t depth = dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? request.depthOrArraySize : 1;
		const uint32_t layers = dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? 1 : request.depthOrArraySize;
		static std::atomic<bool> loggedDescribe = false, loggedImport = false, loggedInitialize = false;
		auto record = MakeWrapRecord(a_name);
		NoteRequest(*record, request);
		rhi::FormatSupport support{};
		if (g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok) {
			static std::atomic<bool> loggedFormat = false;
			LogOnce(loggedFormat, request.name, "BasicRHI does not know the format of the ORG texture to wrap");
			return nullptr;
		}
		// The record describes the texture's image as a tracked texture's does: GENERAL, the layout ORG's ledger names Common.
		if (!NativeState::FillImage(*record, a_texture->GetAPIResource(), request, dxgiFormat, format, support, request.mips, layers, depth,
				VK_IMAGE_LAYOUT_GENERAL)) {
			LogOnce(loggedDescribe, request.name, "BasicRHI did not describe the ORG texture to wrap");
			return nullptr;
		}
		// The context's import of the image. Operations name the ledger's own handle; this one is for work outside the ledgers.
		record->resource = ::RenderGraph::ImportDxvkImage(g_device->Rhi(), record->image, request.name.c_str());
		if (!record->resource) {
			LogOnce(loggedImport, request.name, "the ORG texture's image could not be imported for the context");
			return nullptr;
		}
		// Tracked only once graphOwned holds its final value, as FollowRelocations reads them in that order.
		record->graphOwned = a_texture;
		record->ownership = NativeResource::Ownership::Tracked;
		if (!deferred) {
			// Registered as owned so the first contents go through the ledger. The caller registers it again with its slot.
			NoteOwnedImage(*record);
			if (!g_device->InitializeTracked(*record, request, format, request.mips, layers, depth)) {
				LogOnce(loggedInitialize, request.name, "the ORG texture's first layout could not be written");
				return nullptr;
			}
		}
		{
			auto& textures = GraphTextures();
			std::lock_guard guard(textures.lock);
			textures.records.push_back(record);
		}
		a_info = {};
		a_info.version = DXVK_ORG_INTEROP_VERSION;
		a_info.kind = DXVK_ORG_INTEROP_RESOURCE_IMAGE;
		a_info.image = record->image;
		return WrapHandle(record, request, depth, layers);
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

	winrt::com_ptr<ID3D11Buffer> WrapBuffer(const rhi::Resource& a_buffer, const D3D11_BUFFER_DESC& a_desc, const char* a_name)
	{
		if (!g_device)
			return nullptr;
		auto record = MakeWrapRecord(a_name);
		record->kind = NativeResource::Kind::Buffer;
		if (!NativeState::DescribeBuffer(*record, a_buffer)) {
			static std::atomic<bool> logged = false;
			LogOnce(logged, a_name ? a_name : "a buffer", "BasicRHI did not describe the buffer to wrap");
			return nullptr;
		}
		record->size = a_desc.ByteWidth;
		record->bufferDesc = a_desc;
		// Its owner fills it through ORG (an upload, or a ring chunk's mapping) where no census sees it, so it counts as made without data.
		record->bindFlags = a_desc.BindFlags;
		record->d3dUsage = a_desc.Usage;
		record->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
		Tripwire::Options options;
		options.name = record->name;
		options.owner = record;
		return Tripwire::CreateBuffer(a_desc, std::move(options));
	}

	winrt::com_ptr<ID3D11Buffer> WrapGeometry(std::shared_ptr<org::RangeItem> a_item, const D3D11_BUFFER_DESC& a_desc, const char* a_name)
	{
		if (!g_device || !a_item)
			return nullptr;
		auto record = MakeWrapRecord(a_name);
		record->kind = NativeResource::Kind::Buffer;
		record->size = a_desc.ByteWidth;
		record->bufferDesc = a_desc;
		record->bindFlags = a_desc.BindFlags;
		record->d3dUsage = a_desc.Usage;
		record->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
		record->geometry = a_item;
		Tripwire::Options options;
		options.name = record->name;
		options.owner = std::move(record);
		options.geometry = std::move(a_item);
		return Tripwire::CreateBuffer(a_desc, std::move(options));
	}

	bool CreateStreamShell(const D3D11_TEXTURE2D_DESC& a_desc, ID3D11Texture2D** a_texture, ID3D11ShaderResourceView** a_view)
	{
		if (!g_device || !g_device->deviceHandle || !a_texture || !a_view)
			return false;
		*a_texture = nullptr;
		*a_view = nullptr;
		auto record = std::make_shared<NativeResource>();
		record->kind = NativeResource::Kind::Shell;
		record->name = "Native::StreamShell";
		D3D11_TEXTURE2D_DESC desc = a_desc;
		if (!desc.MipLevels)
			desc.MipLevels = FullMipCount(desc.Width, desc.Height, 1);
		Tripwire::Options options;
		options.name = record->name;
		options.owner = std::move(record);
		auto texture = Tripwire::CreateTexture2D(desc, std::move(options));
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		if (!texture || FAILED(g_device->deviceHandle->CreateShaderResourceView(texture.get(), nullptr, view.put())) || !view)
			return false;
		*a_texture = texture.detach();
		*a_view = view.detach();
		return true;
	}

	HRESULT __stdcall StreamEnableView(ID3D11ShaderResourceView* a_shell, void(__stdcall*)(std::uint64_t), void(__stdcall* a_gone)(std::uint64_t),
		const D3D11_SUBRESOURCE_DATA*(__stdcall*)(std::uint64_t, BOOL), std::uint64_t a_user)
	{
		const auto record = Resolve(a_shell);
		if (!record || record->kind != NativeResource::Kind::Shell)
			return E_FAIL;
		{
			std::lock_guard guard(record->windowLock);
			if (std::exchange(record->streamEnabled, true))
				return E_FAIL;  // already a shell, and DXVK refuses a second enable
		}
		// The gone callback runs with the view's last reference, before anything could name it again.
		winrt::com_ptr<IUnknown> tag;
		tag.attach(new StreamGoneTag(a_gone, a_user));
		return a_shell->SetPrivateDataInterface(kStreamGoneGuid, tag.get());
	}

	void __stdcall StreamSetWindow(ID3D11ShaderResourceView* a_shell, ID3D11ShaderResourceView* a_window)
	{
		if (const auto record = Resolve(a_shell); record && record->kind == NativeResource::Kind::Shell) {
			std::lock_guard guard(record->windowLock);
			record->window.copy_from(a_window);
		}
	}

	ID3D11ShaderResourceView* __stdcall StreamGetWindow(ID3D11ShaderResourceView* a_shell)
	{
		const auto record = Resolve(a_shell);
		if (!record || record->kind != NativeResource::Kind::Shell)
			return nullptr;
		std::lock_guard guard(record->windowLock);
		ID3D11ShaderResourceView* window = nullptr;
		if (record->window)
			record->window.copy_to(&window);
		return window;
	}

	std::uint64_t __stdcall StreamGetBinds(ID3D11ShaderResourceView*)
	{
		// Engine draws never read shells in native mode, so none counts as a native bind.
		return 0;
	}

	bool DescribeForCommands(rhi::CommandList& a_list, const std::string& a_work, std::span<const rhi::Resource> a_images, void*& a_nativeList, std::vector<ExternalImageInfo>& a_infos,
		std::shared_ptr<const void>& a_views, std::string& a_why)
	{
		if (!RenderGraphRuntime::Get().Host()) {
			a_why = "no render graph host";
			return false;
		}
		const std::vector<std::uint64_t> states(a_images.size(), OnD3D12() ? 0u : static_cast<std::uint64_t>(VK_IMAGE_LAYOUT_GENERAL));
		auto views = std::make_shared<ImageViews>();
		const bool described = DescribeImages(a_list, a_images, states, {}, a_nativeList, a_infos, *views, a_why);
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
