// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"

#include "EnginePorts/Tripwire/ForeignDraws/DxvkInterop.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideMemory.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	namespace
	{
		NativeImageInfo ToNative(const DxvkOrgInteropImageInfo& a_image)
		{
			return {
				.image = a_image.image,
				.type = a_image.type,
				.format = a_image.format,
				.flags = a_image.flags,
				.extent = a_image.extent,
				.mipLevels = a_image.mipLevels,
				.arrayLayers = a_image.arrayLayers,
				.samples = a_image.samples,
				.usage = a_image.usage,
				.layout = a_image.layout,
				.viewType = a_image.viewType,
				.viewFormat = a_image.viewFormat,
				.components = a_image.components,
				.subresourceRange = a_image.subresourceRange,
			};
		}

		/** @brief DXVK on native's VkDevice and graphics queue, under native's queue lock. It keeps an image it describes in GENERAL from then on. */
		class VulkanBackend final : public Backend
		{
		public:
			PFN_dxvkGetInteropResourceInfo resourceInfo = nullptr;
			PFN_dxvkEnqueueQueueCallback enqueueQueueCallback = nullptr;

			/** @brief A texture DXVK made, with a_info DXVK's description of its image. Null on failure (logged). */
			std::shared_ptr<RingTexture> MakeTexture(const char* a_name, const D3D11_TEXTURE2D_DESC& a_desc, DxvkOrgInteropResourceInfo& a_info)
			{
				auto made = std::make_shared<RingTexture>();
				if (const HRESULT result = device->CreateTexture2D(&a_desc, nullptr, made->texture.put()); FAILED(result)) {
					logger::warn("[ORG] foreign draws: DXVK could not make {} ({}x{}, format {}, {:#x})", a_name, a_desc.Width, a_desc.Height,
						static_cast<int>(a_desc.Format), static_cast<std::uint32_t>(result));
					return nullptr;
				}
				Util::SetResourceName(made->texture.get(), a_name);
				SideMemory::NoteOwn(kOwnTextures, made->texture.get());
				a_info.version = DXVK_ORG_INTEROP_VERSION;
				if (const HRESULT result = resourceInfo(device.get(), made->texture.get(), &a_info); FAILED(result) || !a_info.image.image) {
					logger::warn("[ORG] foreign draws: DXVK did not describe {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				return made;
			}

			std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) override
			{
				const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R8G8B8A8_UNORM, a_width, a_height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
				DxvkOrgInteropResourceInfo info{};
				const auto ring = MakeTexture(a_name, desc, info);
				if (!ring)
					return nullptr;
				ring->image = ::RenderGraph::ImportRawImage(Native::Device()->Get(), ToNative(info.image), a_name);
				if (!ring->image) {
					logger::warn("[ORG] foreign draws: {} could not be imported (layout {})", a_name, static_cast<int>(info.image.layout));
					return nullptr;
				}
				return ring;
			}

			std::shared_ptr<RingTexture> MakeMirror(const char* a_name, const D3D11_TEXTURE2D_DESC& a_desc, rhi::Resource a_source, bool a_sizeOfDesc) override
			{
				rhi::VulkanResourceInfo source{};
				if (!rhi::vulkan::get_resource_info(a_source, source) || !source.resource) {
					logger::warn("[ORG] foreign draws: {}: the engine texture has no Vulkan image to mirror", a_name);
					return nullptr;
				}
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = a_sizeOfDesc ? a_desc.Width : source.width;
				desc.Height = a_sizeOfDesc ? a_desc.Height : source.height;
				desc.MipLevels = source.mipLevels;
				desc.ArraySize = source.arrayLayers;
				desc.Format = a_desc.Format;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL    ? D3D11_BIND_DEPTH_STENCIL :
																  a_desc.BindFlags & D3D11_BIND_RENDER_TARGET ? D3D11_BIND_RENDER_TARGET :
																												0u);
				desc.MiscFlags = a_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE;
				DxvkOrgInteropResourceInfo info{};
				const auto mirror = MakeTexture(a_name, desc, info);
				if (!mirror)
					return nullptr;
				// The copy moves bytes as they are, and DXVK gives a depth format it does not support another one.
				if (static_cast<std::uint32_t>(info.image.format) != source.nativeFormat || info.image.extent.width != desc.Width ||
					info.image.extent.height != desc.Height) {
					logger::warn("[ORG] foreign draws: {}: DXVK's image (format {}, {}x{}) does not match the engine's (format {}, {}x{})", a_name,
						static_cast<int>(info.image.format), info.image.extent.width, info.image.extent.height, source.nativeFormat, desc.Width, desc.Height);
					return nullptr;
				}
				const auto rest = ::RenderGraph::HomeLayoutOf(info.image.layout);
				mirror->image = rest ? ::RenderGraph::ImportRawImage(Native::Device()->Get(), ToNative(info.image), a_name) : rhi::ResourcePtr{};
				if (!mirror->image) {
					logger::warn("[ORG] foreign draws: {} could not be imported (layout {})", a_name, static_cast<int>(info.image.layout));
					return nullptr;
				}
				mirror->rest = *rest;
				// DXVK clears a new texture in its own stream, which could reach the queue after native's first copy. The callback flushes the stream and
				// runs once the clear is on the queue. DXVK doesn't count its own clear as work, so an event is recorded first or the flush is skipped.
				winrt::com_ptr<ID3D11Query> event;
				constexpr D3D11_QUERY_DESC kEvent{ D3D11_QUERY_EVENT, 0 };
				if (const HRESULT result = device->CreateQuery(&kEvent, event.put()); FAILED(result)) {
					logger::warn("[ORG] foreign draws: DXVK could not make the event for {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				immediate->End(event.get());
				mirror->made.store(false, std::memory_order_relaxed);
				auto held = std::make_unique<std::shared_ptr<RingTexture>>(mirror);
				const auto onQueue = [](void* a_held, VkQueue) {
					const std::unique_ptr<std::shared_ptr<RingTexture>> texture(static_cast<std::shared_ptr<RingTexture>*>(a_held));
					(*texture)->made.store(true, std::memory_order_release);
					(*texture)->made.notify_all();
				};
				if (const HRESULT result = enqueueQueueCallback(device.get(), onQueue, held.get()); FAILED(result)) {
					logger::warn("[ORG] foreign draws: DXVK did not take the callback for {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				held.release();
				return mirror;
			}
		};

		/** @brief The DXVK object a Tripwire handle wraps, null for a native one. Any thread. */
		IUnknown* __stdcall ResolveForeignObject(IUnknown* a_object) { return UnwrapObject(a_object); }

		/** @brief dxvk_d3d11.dll from CS's own folder. The prefix keeps it apart from the d3d11.dll and dxgi.dll the process already has. Null on failure (logged). */
		HMODULE LoadDxvk()
		{
			const auto dir = Util::PathHelpers::GetRuntimeDir();
			if (dir.empty()) {
				logger::error("[DXVK] other plugins' device: the plugin directory is unknown, so DXVK is not loaded");
				return nullptr;
			}
			if (const auto logDir = logger::log_directory())
				::SetEnvironmentVariableW(L"DXVK_LOG_PATH", logDir->wstring().c_str());
			// path::string() throws on a letter the ANSI code page doesn't have.
			const auto dirText = Util::PathHelpers::ToUtf8(dir);
			// dxvk_d3d11.dll imports dxvk_dxgi.dll by base name.
			const auto load = [&](const char* a_name) {
				const HMODULE loaded = ::LoadLibraryExW((dir / a_name).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				if (!loaded)
					logger::error("[DXVK] other plugins' device: {} did not load from '{}' (error {})", a_name, dirText, ::GetLastError());
				return loaded;
			};
			const HMODULE module = load("dxvk_dxgi.dll") ? load("dxvk_d3d11.dll") : nullptr;
			if (!module)
				return nullptr;
			// A plugin that passes an engine handle to the device's contexts gets null in its place.
			if (const auto resolver = reinterpret_cast<void(__stdcall*)(IUnknown * (__stdcall*)(IUnknown*))>(::GetProcAddress(module, "dxvkSetForeignObjectResolver")))
				resolver(&ResolveForeignObject);
			else
				logger::error("[DXVK] dxvk_d3d11.dll in '{}' has no dxvkSetForeignObjectResolver, so it is not the one this version ships: a plugin that passes it an engine object can crash", dirText);
			logger::info("[DXVK] loaded from '{}' for other plugins' D3D11 device on the native Vulkan device", dirText);
			return module;
		}
	}

	std::unique_ptr<Backend> MakeVulkan()
	{
		const HMODULE module = LoadDxvk();
		const auto create = module ? reinterpret_cast<PFN_dxvkCreateDeviceOnVkDevice>(::GetProcAddress(module, "dxvkCreateDeviceOnVkDevice")) : nullptr;
		const auto resourceInfo = module ? reinterpret_cast<PFN_dxvkGetInteropResourceInfo>(::GetProcAddress(module, "dxvkGetInteropResourceInfo")) : nullptr;
		const auto enqueue = module ? reinterpret_cast<PFN_dxvkEnqueueQueueCallback>(::GetProcAddress(module, "dxvkEnqueueQueueCallback")) : nullptr;
		if (!create || !resourceInfo || !enqueue) {
			logger::warn("[ORG] foreign draws: the DXVK build has no dxvkCreateDeviceOnVkDevice; other plugins' overlays are not shown");
			return nullptr;
		}
		DxvkOrgImportDeviceInfo info{};
		std::vector<const char*> instanceExtensions, deviceExtensions;
		if (!Native::DescribeDeviceForDxvk(info, instanceExtensions, deviceExtensions)) {
			logger::warn("[ORG] foreign draws: the native Vulkan device cannot be described for DXVK; other plugins' overlays are not shown");
			return nullptr;
		}
		auto backend = std::make_unique<VulkanBackend>();
		if (const HRESULT result = create(&info, backend->device.put(), backend->immediate.put()); FAILED(result) || !backend->device || !backend->immediate) {
			logger::warn(
				"[ORG] foreign draws: DXVK could not make a D3D11 device on the native Vulkan device ({:#x}, see SkyrimSE_d3d11.log); other "
				"plugins' overlays are not shown",
				static_cast<std::uint32_t>(result));
			return nullptr;
		}
		backend->resourceInfo = resourceInfo;
		backend->enqueueQueueCallback = enqueue;
		logger::info("[ORG] foreign draws: other plugins' D3D11 device is DXVK on the native Vulkan device ({} device extensions)", deviceExtensions.size());
		return backend;
	}
}
