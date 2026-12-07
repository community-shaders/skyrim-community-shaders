// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Tripwire/ForeignDraws/SideDevice.h"

#include "DxvkLoader.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/D3D.h"

#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	namespace
	{
		/**
		 * @brief DXVK on the native Vulkan device: DXVK adopts native's VkDevice and graphics queue, under native's queue lock. No
		 * second device and no interop. DXVK keeps an image it describes in GENERAL from then on, so native imports ring textures
		 * as they are.
		 */
		class VulkanBackend final : public Backend
		{
		public:
			PFN_dxvkGetInteropResourceInfo resourceInfo = nullptr;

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
		};
	}

	std::unique_ptr<Backend> MakeVulkan()
	{
		const HMODULE module = DxvkLoader::LoadForForeignDraws();
		const auto create = module ? reinterpret_cast<PFN_dxvkCreateDeviceOnVkDevice>(::GetProcAddress(module, "dxvkCreateDeviceOnVkDevice")) : nullptr;
		const auto resourceInfo = module ? reinterpret_cast<PFN_dxvkGetInteropResourceInfo>(::GetProcAddress(module, "dxvkGetInteropResourceInfo")) : nullptr;
		if (!create || !resourceInfo) {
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
		logger::info("[ORG] foreign draws: other plugins' D3D11 device is DXVK on the native Vulkan device ({} device extensions)", deviceExtensions.size());
		return backend;
	}
}
