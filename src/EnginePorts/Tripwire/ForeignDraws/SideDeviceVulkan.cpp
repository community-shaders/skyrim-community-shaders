// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"

#include "DxvkLoader.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/D3D.h"

#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	namespace
	{
		/**
		 * @brief DXVK on the native Vulkan device: DXVK adopts native's VkDevice and graphics queue, under native's queue lock. No
		 * second device and no interop. DXVK keeps an image it describes in GENERAL from then on, so native imports ring textures
		 * and engine mirrors as they are.
		 */
		class VulkanBackend final : public Backend
		{
		public:
			PFN_dxvkGetInteropResourceInfo resourceInfo = nullptr;
			PFN_dxvkEnqueueQueueCallback enqueueQueueCallback = nullptr;

			std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) override
			{
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = a_width;
				desc.Height = a_height;
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
				auto ring = std::make_shared<RingTexture>();
				if (FAILED(device->CreateTexture2D(&desc, nullptr, ring->texture.put()))) {
					logger::warn("[ORG] foreign draws: DXVK could not make {} ({}x{})", a_name, a_width, a_height);
					return nullptr;
				}
				Util::SetResourceName(ring->texture.get(), a_name);
				DxvkOrgInteropResourceInfo info{};
				info.version = DXVK_ORG_INTEROP_VERSION;
				if (const HRESULT result = resourceInfo(device.get(), ring->texture.get(), &info); FAILED(result) || !info.image.image) {
					logger::warn("[ORG] foreign draws: DXVK did not describe {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				ring->image = ::RenderGraph::ImportDxvkImage(Native::Device()->Get(), info.image, a_name);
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
				auto mirror = std::make_shared<RingTexture>();
				if (const HRESULT result = device->CreateTexture2D(&desc, nullptr, mirror->texture.put()); FAILED(result)) {
					logger::warn("[ORG] foreign draws: DXVK could not make {} ({}x{}, format {}, {:#x})", a_name, desc.Width, desc.Height,
						static_cast<int>(desc.Format), static_cast<std::uint32_t>(result));
					return nullptr;
				}
				Util::SetResourceName(mirror->texture.get(), a_name);
				DxvkOrgInteropResourceInfo info{};
				info.version = DXVK_ORG_INTEROP_VERSION;
				if (const HRESULT result = resourceInfo(device.get(), mirror->texture.get(), &info); FAILED(result) || !info.image.image) {
					logger::warn("[ORG] foreign draws: DXVK did not describe {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				// The copy moves bytes as they are: DXVK must have picked the engine image's own format (a depth format it does not
				// support becomes another, as in native).
				if (static_cast<std::uint32_t>(info.image.format) != source.nativeFormat || info.image.extent.width != desc.Width ||
					info.image.extent.height != desc.Height) {
					logger::warn("[ORG] foreign draws: {}: DXVK's image (format {}, {}x{}) does not match the engine's (format {}, {}x{})", a_name,
						static_cast<int>(info.image.format), info.image.extent.width, info.image.extent.height, source.nativeFormat, desc.Width, desc.Height);
					return nullptr;
				}
				const auto rest = ::RenderGraph::HomeLayoutOf(info.image.layout);
				mirror->image = rest ? ::RenderGraph::ImportDxvkImage(Native::Device()->Get(), info.image, a_name) : rhi::ResourcePtr{};
				if (!mirror->image) {
					logger::warn("[ORG] foreign draws: {} could not be imported (layout {})", a_name, static_cast<int>(info.image.layout));
					return nullptr;
				}
				mirror->rest = *rest;
				// DXVK clears a new texture in its own stream, which would reach the queue with the plugin's lists, after native's first
				// copy into it. The callback flushes that stream now and runs once the clear is on the queue. DXVK skips a flush with
				// nothing recorded on the context, and does not count its own clear, so an event is recorded first.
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
	}

	std::unique_ptr<Backend> MakeVulkan()
	{
		const HMODULE module = DxvkLoader::LoadForForeignDraws();
		const auto create = module ? reinterpret_cast<PFN_dxvkCreateDeviceOnVkDevice>(::GetProcAddress(module, "dxvkCreateDeviceOnVkDevice")) : nullptr;
		const auto resourceInfo = module ? reinterpret_cast<PFN_dxvkGetInteropResourceInfo>(::GetProcAddress(module, "dxvkGetInteropResourceInfo")) : nullptr;
		const auto enqueue = module ? reinterpret_cast<PFN_dxvkEnqueueQueueCallback>(::GetProcAddress(module, "dxvkEnqueueQueueCallback")) : nullptr;
		if (!create || !resourceInfo || !enqueue) {
			logger::warn("[ORG] foreign draws: the DXVK build has no dxvkCreateDeviceOnVkDevice; other plugins' overlays are not shown in native mode");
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
			logger::warn("[ORG] foreign draws: DXVK could not make a D3D11 device on the native Vulkan device ({:#x}, see SkyrimSE_d3d11.log); other "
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
