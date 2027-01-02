// Built outside unity batches: d3d11on12.h brings the Windows SDK's d3d12.h, which clashes with DirectX-Headers' copy.
#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideMemory.h"

#include "RenderGraph/ImageImport.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/D3D.h"

#include <rhi_interop.h>

#if defined(CS_ORG_HAS_D3D12)
#	include <d3d11on12.h>
#	include <d3d12.h>
#endif

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
#if defined(CS_ORG_HAS_D3D12)
	namespace
	{
		struct D3D12RingTexture final : RingTexture
		{
			winrt::com_ptr<ID3D12Resource> resource;
		};

		/** @brief D3D11 views a depth as a shader resource only through its typeless format. Others as they are. */
		DXGI_FORMAT Typeless(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
				return DXGI_FORMAT_R24G8_TYPELESS;
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
				return DXGI_FORMAT_R32G8X24_TYPELESS;
			case DXGI_FORMAT_D32_FLOAT:
				return DXGI_FORMAT_R32_TYPELESS;
			case DXGI_FORMAT_D16_UNORM:
				return DXGI_FORMAT_R16_TYPELESS;
			default:
				return a_format;
			}
		}

		/**
		 * @brief D3D11On12 on native's own device and graphics queue. Ring textures have simultaneous access, so they stay in the common state. It may
		 * submit from any thread, which D3D12 queues allow.
		 */
		class D3D12Backend final : public Backend
		{
		public:
			winrt::com_ptr<ID3D11On12Device> on12;
			winrt::com_ptr<ID3D12Device> d3d12;

			/** @brief Makes a texture that rests in a_rest, wraps it for D3D11On12 and imports it. Null on failure (logged). */
			std::shared_ptr<RingTexture> MakeTexture(const char* a_name, const D3D12_RESOURCE_DESC& a_desc, const D3D11_RESOURCE_FLAGS& a_flags, D3D12_RESOURCE_STATES a_rest)
			{
				const D3D12_HEAP_PROPERTIES heap{ .Type = D3D12_HEAP_TYPE_DEFAULT };
				auto made = std::make_shared<D3D12RingTexture>();
				if (const HRESULT result = d3d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &a_desc, a_rest, nullptr, IID_PPV_ARGS(made->resource.put()));
					FAILED(result)) {
					logger::warn("[ORG] foreign draws: D3D12 could not make {} ({}x{}, format {}, {:#x})", a_name, a_desc.Width, a_desc.Height,
						static_cast<int>(a_desc.Format), static_cast<std::uint32_t>(result));
					return nullptr;
				}
				made->resource->SetName(std::wstring(a_name, a_name + std::strlen(a_name)).c_str());
				if (const HRESULT result = on12->CreateWrappedResource(made->resource.get(), &a_flags, a_rest, a_rest, IID_PPV_ARGS(made->texture.put())); FAILED(result)) {
					logger::warn("[ORG] foreign draws: D3D11On12 could not wrap {} ({:#x})", a_name, static_cast<std::uint32_t>(result));
					return nullptr;
				}
				SideMemory::NoteOwn(kOwnTextures, made->texture.get());
				made->image = ::RenderGraph::ImportD3D12Resource(Native::Device()->Get(), made->resource.get(), a_name);
				if (!made->image) {
					logger::warn("[ORG] foreign draws: {} could not be imported", a_name);
					return nullptr;
				}
				// A wrapped resource starts acquired. It is released until the side device uses it.
				EndUse(*made);
				return made;
			}

			std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) override
			{
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				desc.Width = a_width;
				desc.Height = a_height;
				desc.DepthOrArraySize = 1;
				desc.MipLevels = 1;
				desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
				const D3D11_RESOURCE_FLAGS flags{ .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE };
				return MakeTexture(a_name, desc, flags, D3D12_RESOURCE_STATE_COMMON);
			}

			/** Has the engine texture's own description, so the copy is between like resources. Depth cannot have simultaneous access. */
			std::shared_ptr<RingTexture> MakeMirror(const char* a_name, const D3D11_TEXTURE2D_DESC& a_desc, rhi::Resource a_source, bool a_sizeOfDesc) override
			{
				rhi::D3D12ResourceInfo info{};
				auto* source = rhi::QueryNativeResource(a_source, rhi::RHI_IID_D3D12_RESOURCE, &info, sizeof(info)) ? static_cast<ID3D12Resource*>(info.resource) :
				                                                                                                      nullptr;
				if (!source) {
					logger::warn("[ORG] foreign draws: {}: the engine texture has no D3D12 resource to mirror", a_name);
					return nullptr;
				}
				D3D12_RESOURCE_DESC desc = source->GetDesc();
				if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1) {
					logger::warn("[ORG] foreign draws: {}: only single-sampled 2D engine textures are mirrored", a_name);
					return nullptr;
				}
				const bool depth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
				desc.Format = Typeless(desc.Format);
				desc.Alignment = 0;
				if (a_sizeOfDesc) {
					desc.Width = a_desc.Width;
					desc.Height = a_desc.Height;
				}
				desc.Flags &= depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
				D3D11_RESOURCE_FLAGS flags{};
				flags.BindFlags = D3D11_BIND_SHADER_RESOURCE | (depth ? D3D11_BIND_DEPTH_STENCIL : 0u) |
				                  (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ? D3D11_BIND_RENDER_TARGET : 0u);
				flags.MiscFlags = a_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE;
				auto mirror = MakeTexture(a_name, desc, flags, D3D12_RESOURCE_STATE_COPY_DEST);
				if (mirror)
					mirror->rest = rhi::ResourceLayout::CopyDest;
				return mirror;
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

			/**
			 * @brief Copies a few bytes first, so there is always work. Once the process has a resource in a GPU upload heap, D3D11On12 frees discarded maps only when it submits
			 * commands. A hidden ImGui menu maps its buffers every frame and draws nothing, so memory would run out.
			 */
			void Submit() override
			{
				immediate->CopyResource(workTo.get(), workFrom.get());
				immediate->Flush();
			}

			winrt::com_ptr<ID3D11Buffer> workFrom;
			winrt::com_ptr<ID3D11Buffer> workTo;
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
		// D3D11On12 queues the copy of a new resource's first contents without the context's lock. A worker thread of its own would record that copy
		// while another thread flushes the context, both into one D3D12 command list. Without the worker, whoever uses the context records it.
		constexpr UINT kFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
		if (const HRESULT result = ::D3D11On12CreateDevice(device, kFlags, kLevels, static_cast<UINT>(std::size(kLevels)), queues, 1, 0,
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
		const D3D11_BUFFER_DESC work{ .ByteWidth = 16, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER };
		if (FAILED(backend->device->CreateBuffer(&work, nullptr, backend->workFrom.put())) || FAILED(backend->device->CreateBuffer(&work, nullptr, backend->workTo.put()))) {
			logger::warn("[ORG] foreign draws: the D3D11On12 device could not make a small buffer; other plugins' overlays are not shown");
			return nullptr;
		}
		Util::SetResourceName(backend->workFrom.get(), "ForeignDraws::WorkFrom");
		Util::SetResourceName(backend->workTo.get(), "ForeignDraws::WorkTo");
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
