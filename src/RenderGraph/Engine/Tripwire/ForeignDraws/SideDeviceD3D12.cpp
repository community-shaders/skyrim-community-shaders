// Built outside unity batches (cmake/RenderGraph.cmake): d3d11on12.h brings the Windows SDK's d3d12.h, which clashes with
// DirectX-Headers' copy that other render-graph files include.
#include "RenderGraph/Engine/Tripwire/ForeignDraws/SideDevice.h"

#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/D3D.h"

#if defined(CS_ORG_HAS_D3D12)
#	include <d3d11on12.h>
#	include <d3d12.h>
#endif

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
#if defined(CS_ORG_HAS_D3D12)
	namespace
	{
		/** @brief A ring texture native made, which the side device sees through a D3D11On12 wrapper. */
		struct D3D12RingTexture final : RingTexture
		{
			winrt::com_ptr<ID3D12Resource> resource;
		};

		/**
		 * @brief D3D11On12 on the native D3D12 device: plugins' D3D11 work runs on native's own device and graphics queue. No second
		 * device and no interop. Ring textures are native's, made with simultaneous access, so they stay in the common state for
		 * both APIs (the D3D12 counterpart of DXVK's GENERAL): D3D11On12 takes and gives them back in it, and native reads them in it.
		 * D3D11On12 submits to the queue whenever it flushes, from any thread; D3D12 queues allow that, and its work is only ever
		 * ordered before native's later submissions.
		 */
		class D3D12Backend final : public Backend
		{
		public:
			winrt::com_ptr<ID3D11On12Device> on12;
			winrt::com_ptr<ID3D12Device> d3d12;

			std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) override
			{
				D3D12_HEAP_PROPERTIES heap{};
				heap.Type = D3D12_HEAP_TYPE_DEFAULT;
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				desc.Width = a_width;
				desc.Height = a_height;
				desc.DepthOrArraySize = 1;
				desc.MipLevels = 1;
				desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
				desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
				auto ring = std::make_shared<D3D12RingTexture>();
				if (const HRESULT result = d3d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
						IID_PPV_ARGS(ring->resource.put()));
					FAILED(result)) {
					logger::warn("[ORG] foreign draws: D3D12 could not make {} ({}x{}, {:#x})", a_name, a_width, a_height, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				const std::wstring wideName(a_name, a_name + std::strlen(a_name));
				ring->resource->SetName(wideName.c_str());
				D3D11_RESOURCE_FLAGS flags{};
				flags.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
				if (const HRESULT result = on12->CreateWrappedResource(ring->resource.get(), &flags, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
						IID_PPV_ARGS(ring->texture.put()));
					FAILED(result)) {
					logger::warn("[ORG] foreign draws: D3D11On12 could not wrap {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				ring->image = ::RenderGraph::ImportD3D12Resource(Native::Device()->Get(), ring->resource.get(), a_name);
				if (!ring->image) {
					logger::warn("[ORG] foreign draws: {} could not be imported", a_name);
					return nullptr;
				}
				// A wrapped resource starts acquired; it is released until the side device writes it.
				ID3D11Resource* wrapped[] = { ring->texture.get() };
				on12->ReleaseWrappedResources(wrapped, 1);
				return ring;
			}

			void BeginUse(RingTexture& a_ring) override
			{
				ID3D11Resource* wrapped[] = { a_ring.texture.get() };
				on12->AcquireWrappedResources(wrapped, 1);
			}

			void EndUse(RingTexture& a_ring) override
			{
				ID3D11Resource* wrapped[] = { a_ring.texture.get() };
				on12->ReleaseWrappedResources(wrapped, 1);
			}
		};
	}

	std::unique_ptr<Backend> MakeD3D12()
	{
		IUnknown* device = nullptr;
		IUnknown* queue = nullptr;
		if (!Native::DescribeDeviceForD3D11On12(device, queue)) {
			logger::warn("[ORG] foreign draws: the native D3D12 device has no graphics queue to give D3D11On12; other plugins' overlays are not shown");
			return nullptr;
		}
		auto backend = std::make_unique<D3D12Backend>();
		static constexpr D3D_FEATURE_LEVEL kLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		D3D_FEATURE_LEVEL level{};
		IUnknown* queues[] = { queue };
		if (const HRESULT result = ::D3D11On12CreateDevice(device, D3D11_CREATE_DEVICE_BGRA_SUPPORT, kLevels, static_cast<UINT>(std::size(kLevels)), queues, 1, 0,
				backend->device.put(), backend->immediate.put(), &level);
			FAILED(result) || !backend->device || !backend->immediate) {
			logger::warn("[ORG] foreign draws: D3D11On12 could not make a D3D11 device on the native D3D12 device ({:#x}); other plugins' overlays are not shown",
				static_cast<std::uint32_t>(result));
			return nullptr;
		}
		if (FAILED(backend->device->QueryInterface(IID_PPV_ARGS(backend->on12.put()))) || FAILED(device->QueryInterface(IID_PPV_ARGS(backend->d3d12.put())))) {
			logger::warn("[ORG] foreign draws: the D3D11On12 device has no ID3D11On12Device; other plugins' overlays are not shown");
			return nullptr;
		}
		logger::info("[ORG] foreign draws: other plugins' D3D11 device is D3D11On12 on the native D3D12 device (feature level {:#x})", static_cast<std::uint32_t>(level));
		return backend;
	}
#else
	std::unique_ptr<Backend> MakeD3D12()
	{
		logger::warn("[ORG] foreign draws: this build has no D3D12; other plugins' overlays are not shown");
		return nullptr;
	}
#endif
}
